#include "runtime.h"

#include "../../linux_errno.h"
#include "asm_host.h"
#include "kernel.h"

#include <mach/mach.h>
#include <os/lock.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#define SIGNAL_PREEMPT SIGEMT
typedef _STRUCT_ARM_THREAD_STATE64 signal_state_t;
#define SIGNAL_STATE(context) (&((ucontext_t *)(context))->uc_mcontext->__ss)
#define SIGNAL_PC(state) ((const uint8_t *)arm_thread_state64_get_pc(*(state)))
#define SIGNAL_X(state, index) ((state)->__x[index])
#define SIGNAL_JUMP(state, function) arm_thread_state64_set_pc_fptr(*(state), function)

enum : uint64_t {
    VMALLOC_SIZE = 512ULL << 20,
    TCR_T0SZ_47BIT = 17,
    TCR_WALK_CACHEABLE = 1ULL << 8 | 1ULL << 10 | 3ULL << 12,
    TCR_TG0_16K = 2ULL << 14,
    TCR_IPS_40BIT = 2ULL << 32,
    TCR_ASID_16BIT = 1ULL << 36,
    TCR_TBI0 = 1ULL << 37,
    MAIR_NORMAL = 0xff,
};

enum {
    SIGNAL_STACK_SIZE = 64 << 10,

    ATTENTION_POLL = 1U << 0,
    ATTENTION_STOP = 1U << 1,
    ATTENTION_IRQ = 1U << 2,

    LINE_COUNT = 64,
    GIC_SPI_BASE = 32,
    GIC_SPECIAL_BASE = 1020,
    GICD_CTLR = 0x000,
    GICD_ISENABLER = 0x100,
    GICD_ICENABLER = 0x180,
    GICD_ITARGETSR = 0x800,
    GICD_SGIR = 0xf00,
    GICC_CTLR = 0x00,
    GICC_PMR = 0x04,
    GICC_IAR = 0x0c,
    GICC_EOIR = 0x10,
};

typedef struct runtime_cpu {
    _Atomic uint32_t attention;
    ish_kernel_cpu *handle;
    uint32_t id;
    void (*entry)(void *argument);
    void *argument;
    void *stack;
    pthread_t thread;
    bool running;
} runtime_cpu_t;

typedef struct runtime {
    const ish_kernel_machine *machine;
    const ish_kernel_host *host;
    struct ish_boot_params params;
    struct ish_irq_state irq;
    os_unfair_lock line_lock;
    uint64_t unmasked_lines;
    uint64_t active_lines;
    os_unfair_lock cpu_lock;
    runtime_cpu_t cpus[ISH_HOST_MAX_CPUS];
} runtime_t;

// stack.S
static_assert(offsetof(thread_context_t, host_stack) == 0);
static_assert(offsetof(thread_context_t, cpu) == 8);
static_assert(offsetof(runtime_cpu_t, attention) == 0);

_Thread_local thread_context_t ish_thread;

static runtime_t *runtime;

// Interrupts

static uint32_t *cpu_pending(uint32_t cpu) {
    return &runtime->irq.cpu[cpu].pending;
}

static void write_distributor(uint32_t offset, uint32_t size, uint32_t value) {
    runtime->host->write_mmio(ish_thread.cpu->handle, runtime->machine->gic_distributor_pa + offset, size, value);
}

static void write_cpu_interface(uint32_t offset, uint32_t value) {
    runtime->host->write_mmio(ish_thread.cpu->handle, runtime->machine->gic_cpu_interface_pa + offset, 4, value);
}

static void update_line(uint32_t line) {
    bool enabled = ((runtime->unmasked_lines & ~runtime->active_lines) >> line & 1U) != 0;
    uint32_t interrupt = GIC_SPI_BASE + line;
    write_distributor((enabled ? GICD_ISENABLER : GICD_ICENABLER) + interrupt / 32U * 4U, 4, 1U << interrupt % 32U);
}

static void collect_interrupts(void) {
    runtime_cpu_t *cpu = ish_thread.cpu;
    for (;;) {
        uint32_t acknowledged = (uint32_t)runtime->host->read_mmio(
            cpu->handle, runtime->machine->gic_cpu_interface_pa + GICC_IAR, 4);
        uint32_t interrupt = acknowledged & 0x3ffU;
        if (interrupt >= GIC_SPECIAL_BASE) {
            return;
        }
        if (interrupt == runtime->machine->timer_interrupt) {
            runtime->host->set_timer(cpu->handle, UINT64_MAX);
            __atomic_fetch_or(cpu_pending(cpu->id), ISH_IRQ_TIMER, __ATOMIC_SEQ_CST);
        } else if (interrupt >= GIC_SPI_BASE && interrupt < GIC_SPI_BASE + LINE_COUNT) {
            uint32_t line = interrupt - GIC_SPI_BASE;
            os_unfair_lock_lock(&runtime->line_lock);
            runtime->active_lines |= 1ULL << line;
            update_line(line);
            os_unfair_lock_unlock(&runtime->line_lock);
            __atomic_fetch_or(&runtime->irq.cpu[cpu->id].lines, 1ULL << line, __ATOMIC_SEQ_CST);
            __atomic_fetch_or(cpu_pending(cpu->id), ISH_IRQ_DEVICE, __ATOMIC_SEQ_CST);
        }
        write_cpu_interface(GICC_EOIR, acknowledged);
    }
}

void runtime_irq_poll(void) {
    runtime_cpu_t *cpu = ish_thread.cpu;
    __atomic_fetch_and(cpu_pending(cpu->id), ~ISH_IRQ_POLL, __ATOMIC_SEQ_CST);
    uint32_t events = runtime->host->poll(cpu->handle);
    if ((events & ISH_KERNEL_STOP) != 0) {
        atomic_fetch_or(&cpu->attention, ATTENTION_STOP);
    } else if ((events & ISH_KERNEL_INTERRUPT) != 0) {
        collect_interrupts();
    }
}

static void handle_events(uint32_t events) {
    if ((events & ISH_KERNEL_STOP) != 0) {
        atomic_fetch_or(&ish_thread.cpu->attention, ATTENTION_STOP);
    } else if ((events & ISH_KERNEL_INTERRUPT) != 0) {
        runtime_irq_poll();
    }
}

static bool has_pending(void) {
    runtime_cpu_t *cpu = ish_thread.cpu;
    uint32_t *pending = cpu_pending(cpu->id);
    if ((__atomic_load_n(pending, __ATOMIC_SEQ_CST) & ISH_IRQ_POLL) != 0) {
        runtime_irq_poll();
    }
    return __atomic_load_n(pending, __ATOMIC_SEQ_CST) != 0 || atomic_load(&cpu->attention) != 0;
}

void runtime_irq_unmask(uint32_t line, uint32_t unmask) {
    os_unfair_lock_lock(&runtime->line_lock);
    if (unmask != 0) {
        runtime->unmasked_lines |= 1ULL << line;
    } else {
        runtime->unmasked_lines &= ~(1ULL << line);
    }
    update_line(line);
    os_unfair_lock_unlock(&runtime->line_lock);
}

void runtime_irq_eoi(uint32_t line) {
    os_unfair_lock_lock(&runtime->line_lock);
    runtime->active_lines &= ~(1ULL << line);
    update_line(line);
    os_unfair_lock_unlock(&runtime->line_lock);
}

void runtime_irq_set_target(uint32_t line, uint32_t cpu) {
    write_distributor(GICD_ITARGETSR + GIC_SPI_BASE + line, 1, 1U << cpu);
}

// CPUs

int32_t runtime_cpu_start(uint32_t id, void (*entry)(void *argument), void *stack, void *argument) {
    runtime_cpu_t *cpu = &runtime->cpus[id];
    cpu->entry = entry;
    cpu->stack = stack;
    cpu->argument = argument;
    return runtime->host->start_cpu(ish_thread.cpu->handle, id);
}

void runtime_cpu_kick(uint32_t cpu) {
    write_distributor(GICD_SGIR, 4, 1U << (16U + cpu));
}

void runtime_cpu_wait(void) {
    if (!has_pending()) {
        handle_events(runtime->host->wait(ish_thread.cpu->handle));
    }
}

_Noreturn void runtime_cpu_exit(void) {
    stack_leave(ish_thread.host_stack);
}

uint32_t runtime_el0_run(ish_kernel_regs *regs, ish_kernel_trap *trap) {
    if (has_pending()) {
        return ISH_KERNEL_INTERRUPT;
    }
    uint32_t events = runtime->host->run(ish_thread.cpu->handle, regs, trap);
    handle_events(events);
    return events;
}

void runtime_el0_load(const ish_kernel_thread *thread) {
    runtime->host->load_thread(ish_thread.cpu->handle, thread);
}

void runtime_el0_save(ish_kernel_thread *thread) {
    runtime->host->save_thread(ish_thread.cpu->handle, thread);
}

uint64_t runtime_id_register(uint32_t encoding) {
    return runtime->host->read_id_register(ish_thread.cpu->handle, encoding);
}

void runtime_halt(void) {
    runtime->host->power_off(ish_thread.cpu->handle);
    atomic_fetch_or(&ish_thread.cpu->attention, ATTENTION_STOP);
}

void runtime_restart(void) {
    runtime->host->reboot(ish_thread.cpu->handle);
    atomic_fetch_or(&ish_thread.cpu->attention, ATTENTION_STOP);
}

// Memory

int32_t runtime_map(void *address, uint64_t ram_offset, uint64_t length, uint32_t flags) {
    vm_address_t target = (vm_address_t)address;
    vm_prot_t current, maximum;
    kern_return_t result = vm_remap(mach_task_self(), &target, length, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                    mach_task_self(), (vm_address_t)runtime->machine->ram + ram_offset, false,
                                    &current, &maximum, VM_INHERIT_NONE);
    if (result == KERN_SUCCESS && (flags & ISH_MAP_WRITE) == 0) {
        result = vm_protect(mach_task_self(), target, length, false, VM_PROT_READ);
    }
    return result == KERN_SUCCESS ? 0 : -LINUX_ENOMEM;
}

int32_t runtime_unmap(void *address, uint64_t length) {
    return mmap(address, length, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED
               ? -LINUX_ENOMEM
               : 0;
}

void runtime_set_ttbr0(uint64_t table, uint32_t asid) {
    runtime->host->set_ttbr0(ish_thread.cpu->handle, table | (uint64_t)asid << 48);
}

void runtime_tlb_flush_all(void) {
    runtime->host->flush_tlb_all(ish_thread.cpu->handle);
}

void runtime_tlb_flush_asid(uint32_t asid) {
    runtime->host->flush_tlb_asid(ish_thread.cpu->handle, asid);
}

void runtime_tlb_flush_range(uint32_t asid, uint64_t start, uint64_t length) {
    runtime->host->flush_tlb_range(ish_thread.cpu->handle, asid, start, length);
}

void runtime_icache_flush(uint64_t address, uint64_t length) {
    runtime->host->flush_icache(ish_thread.cpu->handle, address, length);
}

// Devices

uint64_t runtime_counter(void) {
    return runtime->host->read_counter(ish_thread.cpu->handle);
}

uint64_t runtime_realtime_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

void runtime_random(void *buffer, uint64_t length) {
    arc4random_buf(buffer, length);
}

void runtime_timer_set(uint64_t deadline) {
    runtime->host->set_timer(ish_thread.cpu->handle, deadline);
}

uint64_t runtime_mmio_read(uint64_t address, uint32_t size) {
    return runtime->host->read_mmio(ish_thread.cpu->handle, address, size);
}

void runtime_mmio_write(uint64_t address, uint32_t size, uint64_t value) {
    runtime->host->write_mmio(ish_thread.cpu->handle, address, size, value);
}

// Plugin interface

static bool poll_attention(runtime_cpu_t *cpu) {
    while ((atomic_fetch_and(&cpu->attention, ~(uint32_t)ATTENTION_POLL) & ATTENTION_POLL) != 0) {
        uint32_t events = runtime->host->poll(cpu->handle);
        if ((events & ISH_KERNEL_STOP) != 0) {
            atomic_fetch_or(&cpu->attention, ATTENTION_STOP);
        } else if ((events & ISH_KERNEL_INTERRUPT) != 0) {
            __atomic_fetch_or(cpu_pending(cpu->id), ISH_IRQ_POLL, __ATOMIC_SEQ_CST);
        }
    }
    return (atomic_load(&cpu->attention) & ATTENTION_STOP) != 0;
}

uint32_t runtime_attend(void) {
    runtime_cpu_t *cpu = ish_thread.cpu;
    if (poll_attention(cpu)) {
        return ATTEND_STOP;
    }
    atomic_fetch_and(&cpu->attention, ~(uint32_t)ATTENTION_IRQ);
    struct ish_cpu_irq *irq = &runtime->irq.cpu[cpu->id];
    if (__atomic_load_n(&irq->enabled, __ATOMIC_ACQUIRE) != 0 &&
        __atomic_load_n(&irq->pending, __ATOMIC_ACQUIRE) != 0) {
        return ATTEND_IRQ;
    }
    return ATTEND_NONE;
}

static void handle_preempt(int number, siginfo_t *info, void *context) {
    (void)number;
    (void)info;
    const thread_context_t *thread = &ish_thread;
    runtime_cpu_t *cpu = thread->cpu;
    if (cpu == NULL) {
        return;
    }
    signal_state_t *state = SIGNAL_STATE(context);
    const uint8_t *pc = SIGNAL_PC(state);
    bool in_kernel_text = pc >= (const uint8_t *)ish_kernel_text_start && pc < (const uint8_t *)ish_kernel_text_end;
    bool in_trampoline = pc >= ish_trampoline_start && pc < ish_trampoline_end;
    if ((in_kernel_text || in_trampoline) && poll_attention(cpu)) {
        SIGNAL_X(state, 0) = (uint64_t)thread->host_stack;
        SIGNAL_JUMP(state, stack_leave);
        return;
    }
    bool can_async_irq = in_kernel_text ||
                         (pc >= ish_host_return_start && pc < ish_host_return_end);
    if (!can_async_irq) {
        return;
    }
    atomic_fetch_and(&cpu->attention, ~(uint32_t)ATTENTION_IRQ);
    struct ish_cpu_irq *irq = &runtime->irq.cpu[cpu->id];
    if (__atomic_load_n(&irq->enabled, __ATOMIC_ACQUIRE) == 0 ||
        __atomic_load_n(&irq->pending, __ATOMIC_ACQUIRE) == 0) {
        return;
    }
    __atomic_store_n(&irq->enabled, 0, __ATOMIC_RELAXED);
    if (pc != (const uint8_t *)ish_kernel_async_irq_ret) {
        SIGNAL_X(state, 27) = (uint64_t)pc;
    }
    SIGNAL_JUMP(state, ish_kernel_async_irq);
}

static void *kernel_create(const ish_kernel_machine *machine) {
    void *vmalloc = mmap(NULL, VMALLOC_SIZE, PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (vmalloc == MAP_FAILED) {
        return NULL;
    }
    struct sigaction action = {.sa_sigaction = handle_preempt, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART};
    sigemptyset(&action.sa_mask);
    sigaction(SIGNAL_PREEMPT, &action, NULL);
    runtime_t *instance = calloc(1, sizeof(*instance));
    instance->machine = machine;
    instance->host = machine->host;
    instance->params = (struct ish_boot_params){
        .ram = machine->ram,
        .ram_base = machine->ram_pa,
        .ram_size = machine->ram_size,
        .vmalloc = vmalloc,
        .vmalloc_size = VMALLOC_SIZE,
        .irq = &instance->irq,
        .fdt = machine->fdt_pa,
        .counter_frequency = machine->counter_frequency,
        .cpu_count = machine->cpu_count,
    };
    for (uint32_t i = 0; i < ISH_HOST_MAX_CPUS; i++) {
        instance->cpus[i].id = i;
    }
    instance->cpus[0].entry = (void (*)(void *))ish_kernel_start;
    instance->cpus[0].argument = &instance->params;
    instance->line_lock = OS_UNFAIR_LOCK_INIT;
    instance->cpu_lock = OS_UNFAIR_LOCK_INIT;
    runtime = instance;
    return instance;
}

static void kernel_run(void *kernel, ish_kernel_cpu *handle, uint32_t cpu_id) {
    runtime_t *instance = kernel;
    runtime_cpu_t *cpu = &instance->cpus[cpu_id];
    sigset_t signals, previous_mask;
    sigemptyset(&signals);
    sigaddset(&signals, SIGNAL_PREEMPT);
    pthread_sigmask(SIG_BLOCK, &signals, &previous_mask);

    stack_t signal_stack = {.ss_sp = malloc(SIGNAL_STACK_SIZE), .ss_size = SIGNAL_STACK_SIZE};
    sigaltstack(&signal_stack, NULL);

    cpu->handle = handle;
    ish_thread.cpu = cpu;
    if (cpu_id == 0) {
        write_distributor(GICD_CTLR, 4, 1);
    }
    write_distributor(GICD_ISENABLER, 4, 1U << instance->machine->timer_interrupt);
    write_cpu_interface(GICC_PMR, 0xff);
    write_cpu_interface(GICC_CTLR, 1);

    os_unfair_lock_lock(&instance->cpu_lock);
    cpu->thread = pthread_self();
    cpu->running = true;
    os_unfair_lock_unlock(&instance->cpu_lock);
    pthread_sigmask(SIG_UNBLOCK, &signals, NULL);

    stack_enter(cpu->entry, cpu->argument, cpu->stack, &ish_thread.host_stack);

    pthread_sigmask(SIG_BLOCK, &signals, NULL);
    os_unfair_lock_lock(&instance->cpu_lock);
    cpu->running = false;
    atomic_fetch_and(&cpu->attention, ~(uint32_t)ATTENTION_IRQ);
    os_unfair_lock_unlock(&instance->cpu_lock);
    ish_thread.cpu = NULL;

    // Darwin's sigaltstack rejects a stack_t smaller than MINSIGSTKSZ even with SS_DISABLE.
    signal_stack.ss_flags = SS_DISABLE;
    sigaltstack(&signal_stack, NULL);
    free(signal_stack.ss_sp);
    pthread_sigmask(SIG_SETMASK, &previous_mask, NULL);
}

static bool is_traced(void) {
    int name[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc info = {0};
    size_t size = sizeof(info);
    return sysctl(name, 4, &info, &size, NULL, 0) == 0 && (info.kp_proc.p_flag & P_TRACED) != 0;
}

static void kernel_interrupt(void *kernel, uint32_t cpu_id) {
    runtime_t *instance = kernel;
    struct ish_cpu_irq *irq = &instance->irq.cpu[cpu_id];
    __atomic_fetch_or(&irq->pending, ISH_IRQ_POLL, __ATOMIC_SEQ_CST);
    runtime_cpu_t *cpu = &instance->cpus[cpu_id];
    if (__atomic_load_n(&irq->enabled, __ATOMIC_SEQ_CST) != 0 && (atomic_load(&cpu->attention) & ATTENTION_IRQ) == 0 &&
        !is_traced()) {
        os_unfair_lock_lock(&instance->cpu_lock);
        if (cpu->running && (atomic_fetch_or(&cpu->attention, ATTENTION_IRQ) & ATTENTION_IRQ) == 0) {
            pthread_kill(cpu->thread, SIGNAL_PREEMPT);
        }
        os_unfair_lock_unlock(&instance->cpu_lock);
    }
}

static void kernel_preempt(void *kernel) {
    runtime_t *instance = kernel;
    os_unfair_lock_lock(&instance->cpu_lock);
    for (uint32_t i = 0; i < instance->machine->cpu_count; i++) {
        runtime_cpu_t *cpu = &instance->cpus[i];
        atomic_fetch_or(&cpu->attention, ATTENTION_POLL);
        if (cpu->running) {
            pthread_kill(cpu->thread, SIGNAL_PREEMPT);
        }
    }
    os_unfair_lock_unlock(&instance->cpu_lock);
}

const ish_kernel linux_kernel = {
    .tcr_el1 = TCR_T0SZ_47BIT | TCR_WALK_CACHEABLE | TCR_TG0_16K | TCR_IPS_40BIT | TCR_ASID_16BIT | TCR_TBI0,
    .mair_el1 = MAIR_NORMAL,
    .create = kernel_create,
    .run = kernel_run,
    .interrupt = kernel_interrupt,
    .preempt = kernel_preempt,
};
