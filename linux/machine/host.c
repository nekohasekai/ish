#include "internal.h"

static struct machine_cpu *cpu_of(ish_kernel_cpu *handle) {
    return (struct machine_cpu *)handle;
}

static bool wake_pending(struct machine_cpu *cpu) {
    return atomic_load_explicit(&cpu->irq, memory_order_acquire) ||
           atomic_load_explicit(&cpu->machine->suspended, memory_order_acquire) ||
           atomic_load_explicit(&cpu->machine->stopping, memory_order_acquire);
}

bool machine_cpu_checkpoint(struct machine_cpu *cpu) {
    struct machine *m = cpu->machine;
    while (atomic_load_explicit(&m->suspended, memory_order_seq_cst) &&
           !atomic_load_explicit(&m->stopping, memory_order_acquire)) {
        uint32_t epoch = atomic_load_explicit(&m->suspend_epoch, memory_order_acquire);
        if (atomic_exchange_explicit(&cpu->suspended_epoch, epoch, memory_order_seq_cst) != epoch) {
            semaphore_signal(m->suspend_ack);
        }
        while (atomic_load_explicit(&m->suspend_epoch, memory_order_acquire) == epoch &&
               atomic_load_explicit(&m->suspended, memory_order_seq_cst) &&
               !atomic_load_explicit(&m->stopping, memory_order_acquire)) {
            semaphore_wait(cpu->resume_sem);
        }
    }
    return !atomic_load_explicit(&m->stopping, memory_order_acquire);
}

static void unpark(struct machine_cpu *cpu) {
    atomic_fetch_add(&cpu->park_seq, 1);
    pthread_mutex_lock(&cpu->park_lock);
    pthread_cond_signal(&cpu->park_cond);
    pthread_mutex_unlock(&cpu->park_lock);
}

static void park(struct machine_cpu *cpu, uint32_t seq) {
    pthread_mutex_lock(&cpu->park_lock);
    if (atomic_load_explicit(&cpu->park_seq, memory_order_acquire) == seq) {
        pthread_cond_wait(&cpu->park_cond, &cpu->park_lock);
    }
    pthread_mutex_unlock(&cpu->park_lock);
}

void machine_cpu_wake(struct machine_cpu *cpu) {
    __asm__ __volatile__("dsb ish\n\tsev" ::: "memory");
    if (atomic_load(&cpu->parked)) {
        unpark(cpu);
    }
}

void machine_cpu_set_irq(struct machine *m, uint32_t id, bool level) {
    struct machine_cpu *cpu = &m->cpus[id];
    if (atomic_load_explicit(&cpu->irq, memory_order_relaxed) == level) {
        return;
    }
    atomic_store(&cpu->irq, level);
    if (!level) {
        emu_lower(cpu->emu, EMU_LINE_IRQ);
        return;
    }
    emu_raise(cpu->emu, EMU_LINE_IRQ);
    m->config.kernel->interrupt(m->kernel, id);
    machine_cpu_wake(cpu);
}

static uint32_t poll_budget_next(uint32_t budget, uint64_t blocked, uint32_t min, uint32_t max) {
    if (blocked <= max) {
        return budget * 2U < max ? budget * 2U : max;
    }
    return budget / 2U > min ? budget / 2U : min;
}

static bool poll_wake(struct machine_cpu *cpu, uint32_t budget) {
    struct emu *emu = cpu->machine->emu;
    uint64_t start = emu_counter(emu);
    for (;;) {
        uint32_t tmp;
        __asm__ __volatile__("ldaxrb %w0, [%1]" : "=r"(tmp) : "r"(&cpu->irq) : "memory");
        bool woken = wake_pending(cpu);
        if (woken || emu_counter(emu) - start >= budget) {
            __asm__ __volatile__("clrex" ::: "memory");
            return woken;
        }
        // XNU arm64 enables SCTLR_EL1.nTWE and a ~1us CNTKCTL_EL1.EVNTEN WFE event stream for EL0.
        __asm__ __volatile__("wfe" ::: "memory");
    }
}

static void wait_for_interrupt(struct machine_cpu *cpu) {
    struct machine *m = cpu->machine;
    uint32_t budget = cpu->wfi_poll_ticks < m->wfi_poll_min ? m->wfi_poll_min : cpu->wfi_poll_ticks;
    if (poll_wake(cpu, budget)) {
        return;
    }

    atomic_store(&cpu->parked, true);
    uint64_t block_start = emu_counter(m->emu);
    for (;;) {
        uint32_t seq = atomic_load_explicit(&cpu->park_seq, memory_order_acquire);
        if (wake_pending(cpu)) {
            break;
        }
        park(cpu, seq);
    }
    cpu->wfi_poll_ticks = poll_budget_next(budget, emu_counter(m->emu) - block_start, m->wfi_poll_min, m->wfi_poll_max);
    atomic_store(&cpu->parked, false);
}

static uint32_t host_poll(ish_kernel_cpu *handle) {
    struct machine_cpu *cpu = cpu_of(handle);
    if (!machine_cpu_checkpoint(cpu)) {
        return ISH_KERNEL_STOP;
    }
    return atomic_load_explicit(&cpu->irq, memory_order_acquire) ? ISH_KERNEL_INTERRUPT : 0;
}

static uint32_t host_run(ish_kernel_cpu *handle, ish_kernel_regs *regs, ish_kernel_trap *trap) {
    struct machine_cpu *cpu = cpu_of(handle);
    for (;;) {
        if (!machine_cpu_checkpoint(cpu)) {
            return ISH_KERNEL_STOP;
        }
        uint32_t events = emu_run(cpu->emu, regs, trap);
        if (events != ISH_KERNEL_INTERRUPT || atomic_load_explicit(&cpu->irq, memory_order_acquire)) {
            return events;
        }
    }
}

static uint32_t host_wait(ish_kernel_cpu *handle) {
    struct machine_cpu *cpu = cpu_of(handle);
    emu_idle(cpu->emu);
    for (;;) {
        uint32_t events = host_poll(handle);
        if (events != 0) {
            return events;
        }
        wait_for_interrupt(cpu);
    }
}

static void host_load_thread(ish_kernel_cpu *handle, const ish_kernel_thread *thread) {
    emu_load_thread(cpu_of(handle)->emu, thread);
}

static void host_save_thread(ish_kernel_cpu *handle, ish_kernel_thread *thread) {
    emu_save_thread(cpu_of(handle)->emu, thread);
}

static void host_set_ttbr0(ish_kernel_cpu *handle, uint64_t ttbr0) {
    emu_set_ttbr0(cpu_of(handle)->emu, ttbr0);
}

static void host_flush_tlb_all(ish_kernel_cpu *handle) {
    emu_flush_tlb_all(cpu_of(handle)->emu);
}

static void host_flush_tlb_asid(ish_kernel_cpu *handle, uint64_t asid) {
    emu_flush_tlb_asid(cpu_of(handle)->emu, asid);
}

static void host_flush_tlb_range(ish_kernel_cpu *handle, uint64_t asid, uint64_t start, uint64_t size) {
    emu_flush_tlb_range(cpu_of(handle)->emu, asid, start, size);
}

static void host_flush_icache(ish_kernel_cpu *handle, uint64_t pa, uint64_t size) {
    emu_flush_icache(cpu_of(handle)->emu, pa, size);
}

static struct virtio_dev *virtio_at(struct machine *m, uint64_t pa) {
    uint64_t slot = (pa - MACHINE_VIRTIO_BASE) / MACHINE_VIRTIO_STRIDE;
    return pa >= MACHINE_VIRTIO_BASE && slot < VIRTIO_SLOT_COUNT ? m->virtio[slot] : NULL;
}

static uint64_t host_read_mmio(ish_kernel_cpu *handle, uint64_t pa, uint32_t size) {
    struct machine_cpu *cpu = cpu_of(handle);
    struct machine *m = cpu->machine;
    if (pa >= MACHINE_GICD_BASE && pa < MACHINE_GICD_BASE + MACHINE_GICD_SIZE) {
        return gic_dist_read(m, cpu->id, (uint32_t)(pa - MACHINE_GICD_BASE), size);
    }
    if (pa >= MACHINE_GICC_BASE && pa < MACHINE_GICC_BASE + MACHINE_GICC_SIZE) {
        return gic_cpu_read(m, cpu->id, (uint32_t)(pa - MACHINE_GICC_BASE));
    }
    struct virtio_dev *dev = virtio_at(m, pa);
    if (dev) {
        return virtio_mmio_read(dev, (uint32_t)((pa - MACHINE_VIRTIO_BASE) % MACHINE_VIRTIO_STRIDE), size);
    }
    return 0;
}

static void host_write_mmio(ish_kernel_cpu *handle, uint64_t pa, uint32_t size, uint64_t value) {
    struct machine_cpu *cpu = cpu_of(handle);
    struct machine *m = cpu->machine;
    if (pa >= MACHINE_GICD_BASE && pa < MACHINE_GICD_BASE + MACHINE_GICD_SIZE) {
        gic_dist_write(m, cpu->id, (uint32_t)(pa - MACHINE_GICD_BASE), size, value);
        return;
    }
    if (pa >= MACHINE_GICC_BASE && pa < MACHINE_GICC_BASE + MACHINE_GICC_SIZE) {
        gic_cpu_write(m, cpu->id, (uint32_t)(pa - MACHINE_GICC_BASE), value);
        return;
    }
    struct virtio_dev *dev = virtio_at(m, pa);
    if (dev) {
        virtio_mmio_write(dev, (uint32_t)((pa - MACHINE_VIRTIO_BASE) % MACHINE_VIRTIO_STRIDE), value);
    }
}

static uint64_t host_read_counter(ish_kernel_cpu *handle) {
    return emu_counter(cpu_of(handle)->machine->emu);
}

static void host_set_timer(ish_kernel_cpu *handle, uint64_t deadline) {
    struct machine_cpu *cpu = cpu_of(handle);
    timer_set(cpu->machine, cpu->id, deadline);
}

static uint64_t host_read_id_register(ish_kernel_cpu *, uint32_t encoding) {
    return emu_read_id_register(encoding);
}

static int32_t host_start_cpu(ish_kernel_cpu *handle, uint32_t cpu_id) {
    return machine_start_cpu(cpu_of(handle)->machine, cpu_id);
}

static void host_power_off(ish_kernel_cpu *handle) {
    machine_stop(cpu_of(handle)->machine, false);
}

static void host_reboot(ish_kernel_cpu *handle) {
    machine_stop(cpu_of(handle)->machine, true);
}

const ish_kernel_host machine_host = {
    .run = host_run,
    .poll = host_poll,
    .wait = host_wait,
    .load_thread = host_load_thread,
    .save_thread = host_save_thread,
    .set_ttbr0 = host_set_ttbr0,
    .flush_tlb_all = host_flush_tlb_all,
    .flush_tlb_asid = host_flush_tlb_asid,
    .flush_tlb_range = host_flush_tlb_range,
    .flush_icache = host_flush_icache,
    .read_mmio = host_read_mmio,
    .write_mmio = host_write_mmio,
    .read_counter = host_read_counter,
    .set_timer = host_set_timer,
    .read_id_register = host_read_id_register,
    .start_cpu = host_start_cpu,
    .power_off = host_power_off,
    .reboot = host_reboot,
};
