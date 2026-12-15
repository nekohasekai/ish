#include "internal.h"

#include "../linux_errno.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/vm_page_size.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/qos.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum : uint64_t {
    WFI_POLL_MIN_NS = 2000,
    WFI_POLL_MAX_NS = 50000,
};

enum {
    DISCARD_BATCH = 256,
};

uint32_t machine_default_cpu_count(void) {
    int count = 1;
    size_t length = sizeof(count);
    sysctlbyname("hw.activecpu", &count, &length, NULL, 0);
    return count < MACHINE_MAX_CPUS ? (uint32_t)count : MACHINE_MAX_CPUS;
}

uint64_t machine_default_ram_size(void) {
    const uint64_t step = 16ULL << 20;
    const uint64_t min_size = 256ULL << 20;
    uint64_t memsize = 0;
    size_t length = sizeof(memsize);
    sysctlbyname("hw.memsize", &memsize, &length, NULL, 0);
    task_vm_info_data_t info = {0};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
    uint64_t target = memsize / 2;
    // limit_bytes_remaining is 0 where the process has no memory limit, as on macOS.
    if (info.limit_bytes_remaining > 0) {
        uint64_t limit = info.phys_footprint + info.limit_bytes_remaining;
        uint64_t reserve = emu_host_reserve();
        target = limit > reserve ? limit - reserve : 0;
    }
    target &= ~(step - 1);
    return target < min_size ? min_size : target;
}

struct machine *machine_create(const struct machine_config *config) {
    struct machine *m;
    int err = posix_memalign((void **)&m, alignof(struct machine), sizeof(*m));
    if (err != 0) {
        if (config->disk >= 0) {
            close(config->disk);
        }
        errno = err;
        return NULL;
    }
    memset(m, 0, sizeof(*m));
    m->config = *config;
    pthread_mutex_init(&m->state_lock, NULL);
    pthread_mutex_init(&m->suspend_lock, NULL);
    gic_init(m);
    timer_init(m);

    uint64_t ticks_per_us = emu_counter_frequency() / 1000000ULL;
    m->wfi_poll_min = (uint32_t)(ticks_per_us * WFI_POLL_MIN_NS / 1000ULL);
    m->wfi_poll_max = (uint32_t)(ticks_per_us * WFI_POLL_MAX_NS / 1000ULL);

    if (semaphore_create(mach_task_self(), &m->suspend_ack, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) {
        err = ENOMEM;
        goto fail;
    }
    for (uint32_t i = 0; i < config->cpu_count; i++) {
        if (semaphore_create(mach_task_self(), &m->cpus[i].resume_sem, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) {
            err = ENOMEM;
            goto fail;
        }
    }

    if (config->disk >= 0) {
        err = -virtio_blk_init(&m->blk, m, config->disk);
        if (err != 0) {
            goto fail;
        }
    }
    virtio_balloon_init(&m->balloon, m);
    virtio_rng_init(&m->rng, m);

    m->ram = mmap(NULL, config->ram_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m->ram == MAP_FAILED) {
        err = errno;
        m->ram = NULL;
        goto fail;
    }
    err = -fdt_build(m);
    if (err != 0) {
        goto fail;
    }

    m->emu = emu_create(&(struct emu_config){
        .ram = m->ram,
        .ram_pa = MACHINE_RAM_BASE,
        .ram_size = config->ram_size,
        .cpu_count = config->cpu_count,
        .tcr_el1 = config->kernel->tcr_el1,
        .mair_el1 = config->kernel->mair_el1,
    });
    for (uint32_t i = 0; i < config->cpu_count; i++) {
        struct machine_cpu *cpu = &m->cpus[i];
        cpu->machine = m;
        cpu->emu = emu_cpu(m->emu, i);
        cpu->id = i;
        pthread_mutex_init(&cpu->park_lock, NULL);
        pthread_cond_init(&cpu->park_cond, NULL);
    }

    m->kernel_machine = (ish_kernel_machine){
        .host = &machine_host,
        .ram = m->ram,
        .ram_pa = MACHINE_RAM_BASE,
        .ram_size = config->ram_size,
        .fdt_pa = MACHINE_RAM_BASE,
        .counter_frequency = emu_counter_frequency(),
        .gic_distributor_pa = MACHINE_GICD_BASE,
        .gic_cpu_interface_pa = MACHINE_GICC_BASE,
        .timer_interrupt = GIC_PPI_TIMER,
        .cpu_count = config->cpu_count,
    };
    m->kernel = config->kernel->create(&m->kernel_machine);
    if (!m->kernel) {
        err = ENOEXEC;
        goto fail;
    }
    return m;

fail:
    if (m->emu) {
        emu_destroy(m->emu);
    }
    if (m->ram) {
        munmap(m->ram, config->ram_size);
    }
    if (config->disk >= 0) {
        close(config->disk);
    }
    for (uint32_t i = 0; i < config->cpu_count; i++) {
        if (m->cpus[i].resume_sem != SEMAPHORE_NULL) {
            semaphore_destroy(mach_task_self(), m->cpus[i].resume_sem);
        }
    }
    if (m->suspend_ack != SEMAPHORE_NULL) {
        semaphore_destroy(mach_task_self(), m->suspend_ack);
    }
    free(m);
    errno = err;
    return NULL;
}

static void *cpu_main(void *arg) {
    struct machine_cpu *cpu = arg;
    struct machine *m = cpu->machine;
    emu_reset(cpu->emu);
    if (machine_cpu_checkpoint(cpu)) {
        m->config.kernel->run(m->kernel, (ish_kernel_cpu *)cpu, cpu->id);
    }

    pthread_mutex_lock(&m->state_lock);
    atomic_store_explicit(&cpu->online, false, memory_order_release);
    bool last = --m->online_count == 0;
    if (last) {
        atomic_store_explicit(&m->stopping, true, memory_order_release);
    }
    pthread_mutex_unlock(&m->state_lock);
    semaphore_signal(m->suspend_ack);
    if (last) {
        machine_flush_disks(m);
        m->config.stopped(m->reboot);
    }
    return NULL;
}

int32_t machine_start_cpu(struct machine *m, uint32_t id) {
    struct machine_cpu *cpu = &m->cpus[id];
    pthread_mutex_lock(&m->state_lock);
    if (atomic_load_explicit(&cpu->online, memory_order_acquire)) {
        pthread_mutex_unlock(&m->state_lock);
        return -LINUX_EBUSY;
    }
    atomic_store_explicit(&cpu->suspended_epoch, 0, memory_order_relaxed);
    atomic_store_explicit(&cpu->online, true, memory_order_release);
    m->online_count++;
    pthread_mutex_unlock(&m->state_lock);
    timer_set(m, id, UINT64_MAX);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_t thread;
    int rc = pthread_create(&thread, &attr, cpu_main, cpu);
    pthread_attr_destroy(&attr);
    if (rc == 0) {
        return 0;
    }
    pthread_mutex_lock(&m->state_lock);
    atomic_store_explicit(&cpu->online, false, memory_order_release);
    m->online_count--;
    pthread_mutex_unlock(&m->state_lock);
    semaphore_signal(m->suspend_ack);
    return -LINUX_EAGAIN;
}

int machine_start(struct machine *m) {
    int rc = timer_start(m);
    if (rc == 0 && m->config.disk >= 0) {
        rc = virtio_blk_start(&m->blk);
    }
    if (rc != 0) {
        return rc;
    }
    return machine_start_cpu(m, 0) == 0 ? 0 : -EAGAIN;
}

void machine_stop(struct machine *m, bool reboot) {
    pthread_mutex_lock(&m->state_lock);
    bool first = !atomic_load(&m->stopping);
    if (first) {
        m->reboot = reboot;
        atomic_store(&m->stopping, true);
    }
    pthread_mutex_unlock(&m->state_lock);
    if (!first) {
        return;
    }
    for (uint32_t i = 0; i < m->config.cpu_count; i++) {
        emu_raise(m->cpus[i].emu, EMU_LINE_STOP);
        machine_cpu_wake(&m->cpus[i]);
        semaphore_signal(m->cpus[i].resume_sem);
    }
    semaphore_signal(m->suspend_ack);
    m->config.kernel->preempt(m->kernel);
}

static void resume_cpus(struct machine *m) {
    for (uint32_t i = 0; i < m->config.cpu_count; i++) {
        emu_lower(m->cpus[i].emu, EMU_LINE_SUSPEND);
    }
    emu_set_suspended(m->emu, false);
    atomic_store_explicit(&m->suspended, false, memory_order_seq_cst);
    for (uint32_t i = 0; i < m->config.cpu_count; i++) {
        if (atomic_exchange_explicit(&m->cpus[i].suspended_epoch, 0, memory_order_acq_rel) != 0) {
            semaphore_signal(m->cpus[i].resume_sem);
        }
    }
}

void machine_suspend(struct machine *m) {
    pthread_mutex_lock(&m->suspend_lock);
    if (atomic_load_explicit(&m->stopping, memory_order_acquire) ||
        atomic_load_explicit(&m->suspended, memory_order_acquire)) {
        pthread_mutex_unlock(&m->suspend_lock);
        return;
    }

    uint32_t epoch = atomic_fetch_add_explicit(&m->suspend_epoch, 1, memory_order_acq_rel) + 1U;
    atomic_store_explicit(&m->suspended, true, memory_order_seq_cst);
    emu_set_suspended(m->emu, true);
    timer_suspend(m);

    for (uint32_t i = 0; i < m->config.cpu_count; i++) {
        emu_raise(m->cpus[i].emu, EMU_LINE_SUSPEND);
        machine_cpu_wake(&m->cpus[i]);
    }
    m->config.kernel->preempt(m->kernel);

    for (;;) {
        bool all_parked = true;
        for (uint32_t i = 0; i < m->config.cpu_count; i++) {
            struct machine_cpu *cpu = &m->cpus[i];
            if (atomic_load_explicit(&cpu->online, memory_order_acquire) &&
                atomic_load_explicit(&cpu->suspended_epoch, memory_order_acquire) != epoch) {
                all_parked = false;
                break;
            }
        }
        if (all_parked || atomic_load_explicit(&m->stopping, memory_order_acquire)) {
            break;
        }
        semaphore_wait(m->suspend_ack);
    }

    if (atomic_load_explicit(&m->stopping, memory_order_acquire)) {
        resume_cpus(m);
        pthread_mutex_unlock(&m->suspend_lock);
        return;
    }

    emu_freeze_counter(m->emu);
    machine_flush_disks(m);
    pthread_mutex_unlock(&m->suspend_lock);
}

void machine_resume(struct machine *m) {
    pthread_mutex_lock(&m->suspend_lock);
    if (atomic_load_explicit(&m->suspended, memory_order_acquire)) {
        emu_thaw_counter(m->emu);
        resume_cpus(m);
        timer_resume(m);
    }
    pthread_mutex_unlock(&m->suspend_lock);
}

void machine_set_host_interrupt(struct machine *m, bool level) {
    gic_set_spi(m, SPI_HOST, level);
}

void machine_set_host_net_interrupt(struct machine *m, bool level) {
    gic_set_spi(m, SPI_HOST_NET, level);
}

void machine_flush_disks(struct machine *m) {
    if (m->config.disk >= 0) {
        virtio_blk_flush(&m->blk);
    }
}

void machine_reclaim(struct machine *m, bool aggressive) {
    emu_reclaim(m->emu, aggressive);
}

static int range_compare(const void *a, const void *b) {
    const struct emu_range *ra = a;
    const struct emu_range *rb = b;
    return (ra->start > rb->start) - (ra->start < rb->start);
}

void machine_discard_ranges(struct machine *m, struct emu_range *ranges, size_t count) {
    qsort(ranges, count, sizeof(*ranges), range_compare);
    size_t merged = 0;
    for (size_t i = 0; i < count; i++) {
        if (merged > 0 && ranges[i].start <= ranges[merged - 1].end) {
            if (ranges[i].end > ranges[merged - 1].end) {
                ranges[merged - 1].end = ranges[i].end;
            }
        } else {
            ranges[merged++] = ranges[i];
        }
    }

    const uint64_t mask = vm_kernel_page_size - 1;
    uint32_t aligned = 0;
    for (size_t i = 0; i < merged; i++) {
        uint64_t start = (ranges[i].start + mask) & ~mask;
        uint64_t end = ranges[i].end & ~mask;
        if (end > start) {
            mmap(m->ram + (start - MACHINE_RAM_BASE), end - start, PROT_READ | PROT_WRITE,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
            ranges[aligned++] = (struct emu_range){.start = start, .end = end};
        }
    }
    if (aligned != 0) {
        emu_discard(m->emu, ranges, aligned);
    }
}

void machine_discard_ram(struct machine *m, const struct emu_range *ranges, size_t count) {
    struct emu_range batch[DISCARD_BATCH];
    for (size_t offset = 0; offset < count; offset += DISCARD_BATCH) {
        size_t n = count - offset < DISCARD_BATCH ? count - offset : DISCARD_BATCH;
        memcpy(batch, ranges + offset, n * sizeof(*batch));
        machine_discard_ranges(m, batch, n);
    }
}
