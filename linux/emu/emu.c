#include "emu.h"

#include "cpu_internal.h"

#include <mach/mach_time.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum : uint64_t {
    COUNTER_FREQUENCY = 24000000ULL,
    PSTATE_NZCV = 0xF0000000ULL,
    PSTATE_SS = 1ULL << 21,
    TCR_EPD1 = 1ULL << 23,
    WFE_POLL_MIN_NS = 1000,
    WFE_POLL_MAX_NS = 20000,
    WFE_BLOCK_NS = 200000,
};

static_assert(sizeof(((ish_kernel_thread *)0)->v) == sizeof(((vcpu_t *)0)->v));

static pthread_once_t timebase_once = PTHREAD_ONCE_INIT;
static uint64_t timebase_num = 1;
static uint64_t timebase_den = 1;

static uint64_t gcd_u64(uint64_t a, uint64_t b) {
    while (b != 0) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

static void init_timebase(void) {
    mach_timebase_info_data_t info;
    mach_timebase_info(&info);
    uint64_t num = (uint64_t)info.numer * COUNTER_FREQUENCY;
    uint64_t den = (uint64_t)info.denom * 1000000000ULL;
    uint64_t g = gcd_u64(num, den);
    timebase_num = num / g;
    timebase_den = den / g;
}

uint64_t emu_timer_ticks(void) {
    uint64_t raw = mach_absolute_time();
    if (timebase_num == 1 && timebase_den == 1) {
        return raw;
    }
    return (uint64_t)(((__uint128_t)raw * timebase_num) / timebase_den);
}

bool emu_timer_native(void) {
    pthread_once(&timebase_once, init_timebase);
    return timebase_num == 1 && timebase_den == 1 && *(const volatile uint8_t *)COMMPAGE_USER_TIMEBASE != 0;
}

static void emu_unpark(struct emu *vm, uint32_t id) {
    emu_park_t *park = &vm->park[id];
    atomic_fetch_add_explicit(&park->seq, 1, memory_order_seq_cst);
    pthread_mutex_lock(&park->lock);
    pthread_cond_signal(&park->cond);
    pthread_mutex_unlock(&park->lock);
}

static void emu_park(struct emu *vm, uint32_t id, uint32_t seq, uint64_t timeout_ns) {
    emu_park_t *park = &vm->park[id];
    struct timespec timeout = {
        .tv_sec = (time_t)(timeout_ns / 1000000000ULL),
        .tv_nsec = (long)(timeout_ns % 1000000000ULL),
    };
    pthread_mutex_lock(&park->lock);
    if (atomic_load_explicit(&park->seq, memory_order_acquire) == seq) {
        pthread_cond_timedwait_relative_np(&park->cond, &park->lock, &timeout);
    }
    pthread_mutex_unlock(&park->lock);
}

struct emu *emu_create(const struct emu_config *config) {
    pthread_once(&timebase_once, init_timebase);
    struct emu *emu = aligned_alloc(alignof(struct emu), sizeof(struct emu));
    uint64_t ticks_per_us = COUNTER_FREQUENCY / 1000000ULL;
    *emu = (struct emu){
        .ram = config->ram,
        .ram_pa = config->ram_pa,
        .ram_size = config->ram_size,
        .tcr_el1 = config->tcr_el1 | TCR_EPD1,
        .mair_el1 = config->mair_el1,
        .cpu_count = config->cpu_count,
        .running = true,
        .timer_base = emu_timer_ticks(),
        .wfe_poll_min = (uint32_t)(ticks_per_us * WFE_POLL_MIN_NS / 1000ULL),
        .wfe_poll_max = (uint32_t)(ticks_per_us * WFE_POLL_MAX_NS / 1000ULL),
    };
    for (uint32_t i = 0; i < emu->cpu_count; i++) {
        pthread_mutex_init(&emu->park[i].lock, NULL);
        pthread_cond_init(&emu->park[i].cond, NULL);
        vcpu_t *cpu;
        posix_memalign((void **)&cpu, 64, sizeof(vcpu_t));
        emu->cpus[i] = cpu;
        vcpu_init(cpu, emu, i);
        emu_reset(cpu);
    }
    return emu;
}

uint64_t emu_host_reserve(void) {
    return cpu_host_profile()->host_reserve + cpu_jit_footprint();
}

void emu_destroy(struct emu *emu) {
    atomic_store_explicit(&emu->running, false, memory_order_release);
    for (uint32_t i = 0; i < emu->cpu_count; i++) {
        vcpu_destroy(emu->cpus[i]);
        free(emu->cpus[i]);
        pthread_cond_destroy(&emu->park[i].cond);
        pthread_mutex_destroy(&emu->park[i].lock);
    }
    cpu_pool_destroy(emu);
    free(emu);
}

struct emu_cpu *emu_cpu(struct emu *emu, uint32_t id) {
    return emu->cpus[id];
}

uint64_t emu_counter(struct emu *emu) {
    if (__builtin_expect(atomic_load_explicit(&emu->counter_frozen, memory_order_acquire), 0)) {
        return atomic_load_explicit(&emu->frozen_counter, memory_order_relaxed);
    }
    return emu_timer_ticks() - atomic_load_explicit(&emu->timer_base, memory_order_acquire);
}

uint64_t emu_counter_frequency(void) {
    return COUNTER_FREQUENCY;
}

void emu_freeze_counter(struct emu *emu) {
    if (atomic_load_explicit(&emu->counter_frozen, memory_order_acquire)) {
        return;
    }
    uint64_t value = emu_counter(emu);
    atomic_store_explicit(&emu->frozen_counter, value, memory_order_relaxed);
    atomic_store_explicit(&emu->counter_frozen, true, memory_order_release);
}

void emu_thaw_counter(struct emu *emu) {
    if (!atomic_load_explicit(&emu->counter_frozen, memory_order_acquire)) {
        return;
    }
    uint64_t value = atomic_load_explicit(&emu->frozen_counter, memory_order_relaxed);
    uint64_t base = emu_timer_ticks() - value;
    atomic_store_explicit(&emu->timer_base, base, memory_order_release);
    for (uint32_t i = 0; i < emu->cpu_count; i++) {
        emu->cpus[i]->counter_base = base;
    }
    atomic_store_explicit(&emu->counter_frozen, false, memory_order_release);
}

void emu_set_suspended(struct emu *emu, bool suspended) {
    atomic_store_explicit(&emu->suspended, suspended, memory_order_seq_cst);
    if (!suspended) {
        return;
    }
    emu_host_sev();
    for (uint32_t i = 0; i < emu->cpu_count; i++) {
        if (atomic_load_explicit(&emu->cpus[i]->halted_wfi, memory_order_seq_cst)) {
            emu_unpark(emu, i);
        }
    }
}

void emu_reclaim(struct emu *emu, bool aggressive) {
    cpu_pool_reclaim(emu->cpu_pool, aggressive);
}

void emu_discard(struct emu *emu, const struct emu_range *ranges, uint32_t count) {
    cpu_pool_retire_ranges(emu->cpu_pool, ranges, count);
}

void emu_raise(struct emu_cpu *cpu, uint8_t lines) {
    atomic_fetch_or_explicit(&cpu->irq_pending, lines, memory_order_seq_cst);
    emu_host_sev();
    if (atomic_load_explicit(&cpu->halted_wfi, memory_order_seq_cst)) {
        emu_unpark(cpu->vm, cpu->cpu_id);
    }
}

void emu_lower(struct emu_cpu *cpu, uint8_t lines) {
    atomic_fetch_and_explicit(&cpu->irq_pending, ~(uint32_t)lines, memory_order_seq_cst);
}

uint32_t emu_run(struct emu_cpu *cpu, ish_kernel_regs *regs, ish_kernel_trap *trap) {
    memcpy(cpu->x, regs->x, sizeof(regs->x));
    cpu->sp = regs->sp;
    cpu->pc = regs->pc;
    cpu->nzcv = (uint32_t)(regs->pstate & PSTATE_NZCV);
    cpu->excl_valid = false;
    cpu->excl_hva = 0;
    cpu->exit.kind = VCPU_EXIT_NONE;

    while (cpu->exit.kind == VCPU_EXIT_NONE) {
        if ((regs->pstate & PSTATE_SS) != 0) {
            vcpu_step(cpu);
        } else {
            vcpu_run(cpu);
        }
    }

    memcpy(regs->x, cpu->x, sizeof(regs->x));
    regs->sp = cpu->sp;
    regs->pc = cpu->pc;
    regs->pstate = (regs->pstate & ~PSTATE_NZCV) | (cpu->nzcv & PSTATE_NZCV);
    if (cpu->exit.kind == VCPU_EXIT_IRQ) {
        return ISH_KERNEL_INTERRUPT;
    }
    if (cpu->exit.esr >> 26 == 0x32U) {
        regs->pstate &= ~PSTATE_SS;
    }
    *trap = (ish_kernel_trap){.esr = cpu->exit.esr, .far = cpu->exit.far};
    return ISH_KERNEL_TRAP;
}

void emu_load_thread(struct emu_cpu *cpu, const ish_kernel_thread *thread) {
    memcpy(cpu->v, thread->v, sizeof(cpu->v));
    cpu->fpsr = thread->fpsr & CPU_FPSR_MASK;
    cpu->fpcr = thread->fpcr & CPU_FPCR_MASK;
    cpu->tpidr_el0 = thread->tpidr_el0;
    cpu->tpidrro_el0 = thread->tpidrro_el0;
}

void emu_save_thread(struct emu_cpu *cpu, ish_kernel_thread *thread) {
    memcpy(thread->v, cpu->v, sizeof(cpu->v));
    thread->fpsr = cpu->fpsr;
    thread->fpcr = cpu->fpcr;
    thread->tpidr_el0 = cpu->tpidr_el0;
    thread->tpidrro_el0 = cpu->tpidrro_el0;
}

void emu_set_ttbr0(struct emu_cpu *cpu, uint64_t ttbr0) {
    cpu->ttbr0_el1 = ttbr0;
    mmu_update_asid_salt(cpu);
}

void emu_flush_tlb_all(struct emu_cpu *cpu) {
    mmu_tlbi(cpu, (emu_tlbi_t){.all_asids = true});
}

void emu_flush_tlb_asid(struct emu_cpu *cpu, uint64_t asid) {
    mmu_tlbi(cpu, (emu_tlbi_t){.asid = (uint16_t)asid});
}

void emu_flush_tlb_range(struct emu_cpu *cpu, uint64_t asid, uint64_t start, uint64_t size) {
    if (size == 0) {
        return;
    }
    uint64_t first = start >> EMU_PAGE_SHIFT;
    uint64_t last = (start + size - 1U) >> EMU_PAGE_SHIFT;
    mmu_tlbi(cpu, (emu_tlbi_t){.va = start, .pages = last - first + 1U, .asid = (uint16_t)asid});
}

void emu_flush_icache(struct emu_cpu *cpu, uint64_t pa, uint64_t size) {
    if (size == 0 || !mmu_gpa_to_hva(cpu->vm, pa, size)) {
        return;
    }
    cpu_pool_t *pool = cpu_pool(cpu);
    uint64_t epoch = 0;
    for (uint64_t page = pa & ~(uint64_t)EMU_PAGE_MASK; page < pa + size; page += EMU_PAGE_SIZE) {
        uint64_t retired = cpu_pool_retire_pa(pool, page);
        if (retired > epoch) {
            epoch = retired;
        }
    }
    if (epoch != 0) {
        cpu_qs_wait(pool, cpu, epoch);
    }
}

void emu_idle(struct emu_cpu *cpu) {
    cpu_pool_trim(cpu_pool(cpu), cpu);
}

static inline void host_monitor_arm(const void *p) {
    uint32_t tmp;
    __asm__ __volatile__("ldaxrb %w0, [%1]" : "=r"(tmp) : "r"(p) : "memory");
}

static uint32_t poll_budget_next(uint32_t budget, uint64_t blocked, uint32_t min, uint32_t max) {
    if (blocked <= max) {
        return budget * 2U < max ? budget * 2U : max;
    }
    return budget / 2U > min ? budget / 2U : min;
}

static bool wfe_excl_changed(const vcpu_t *cpu) {
    if (!cpu->excl_valid || cpu->excl_hva == 0) {
        return false;
    }
    const void *p = (const void *)cpu->excl_hva;
    switch (cpu->excl_size) {
    case 1: return __atomic_load_n((const uint8_t *)p, __ATOMIC_ACQUIRE) != (uint8_t)cpu->excl_val;
    case 2: return __atomic_load_n((const uint16_t *)p, __ATOMIC_ACQUIRE) != (uint16_t)cpu->excl_val;
    case 4: return __atomic_load_n((const uint32_t *)p, __ATOMIC_ACQUIRE) != (uint32_t)cpu->excl_val;
    case 8: return __atomic_load_n((const uint64_t *)p, __ATOMIC_ACQUIRE) != (uint64_t)cpu->excl_val;
    case 16:
        return __atomic_load_n((const uint64_t *)p, __ATOMIC_ACQUIRE) != (uint64_t)cpu->excl_val ||
               __atomic_load_n((const uint64_t *)p + 1, __ATOMIC_ACQUIRE) != (uint64_t)(cpu->excl_val >> 64);
    default: return false;
    }
}

static bool vcpu_wake_pending(vcpu_t *cpu) {
    struct emu *vm = cpu->vm;
    return atomic_load_explicit(&cpu->irq_pending, memory_order_acquire) != 0 ||
           atomic_load_explicit(&cpu->stop_requested, memory_order_acquire) ||
           atomic_load_explicit(&vm->suspended, memory_order_acquire) ||
           !atomic_load_explicit(&vm->running, memory_order_acquire);
}

static bool poll_wfe(vcpu_t *cpu, const void *watch, uint32_t budget) {
    uint64_t poll_start = emu_timer_ticks();
    for (;;) {
        host_monitor_arm(watch);
        bool ev = atomic_load_explicit(&cpu->event_reg, memory_order_acquire);
        if (ev || wfe_excl_changed(cpu)) {
            __asm__ __volatile__("clrex" ::: "memory");
            if (ev) {
                atomic_store_explicit(&cpu->event_reg, false, memory_order_release);
            }
            cpu->excl_valid = false;
            cpu->excl_hva = 0;
            return true;
        }
        if (vcpu_wake_pending(cpu)) {
            __asm__ __volatile__("clrex" ::: "memory");
            return true;
        }
        if (emu_timer_ticks() - poll_start >= budget) {
            __asm__ __volatile__("clrex" ::: "memory");
            return false;
        }
        // XNU arm64 enables SCTLR_EL1.nTWE and ~1us CNTKCTL_EL1.EVNTEN WFE event stream for EL0.
        __asm__ __volatile__("wfe" ::: "memory");
    }
}

void emu_wfe(vcpu_t *cpu) {
    struct emu *vm = cpu->vm;
    if (vm->cpu_count <= 1) {
        return;
    }

    bool excl = cpu->excl_valid && cpu->excl_hva != 0;
    const void *watch = excl ? (const void *)cpu->excl_hva : (const void *)&cpu->irq_pending;
    uint32_t budget = cpu->wfe_poll_ticks < vm->wfe_poll_min ? vm->wfe_poll_min : cpu->wfe_poll_ticks;
    if (poll_wfe(cpu, watch, budget)) {
        return;
    }

    uint32_t id = cpu->cpu_id;
    uintptr_t watch_line = excl ? (cpu->excl_hva & ~(uintptr_t)63U) : 0;
    atomic_store_explicit(&cpu->wfe_watch_hva, watch_line, memory_order_release);
    atomic_fetch_add_explicit(&vm->wfe_waiters, 1, memory_order_seq_cst);

    if (wfe_excl_changed(cpu) ||
        atomic_exchange_explicit(&cpu->event_reg, false, memory_order_acq_rel)) {
        atomic_fetch_sub_explicit(&vm->wfe_waiters, 1, memory_order_acq_rel);
        atomic_store_explicit(&cpu->wfe_watch_hva, 0, memory_order_release);
        cpu->excl_valid = false;
        cpu->excl_hva = 0;
        return;
    }

    atomic_store_explicit(&cpu->halted_wfi, true, memory_order_seq_cst);
    atomic_thread_fence(memory_order_seq_cst);

    uint64_t block_start = emu_timer_ticks();
    uint32_t seq = atomic_load_explicit(&vm->park[id].seq, memory_order_acquire);
    if (!atomic_exchange_explicit(&cpu->event_reg, false, memory_order_acq_rel) &&
        !wfe_excl_changed(cpu) && !vcpu_wake_pending(cpu)) {
        emu_park(vm, id, seq, WFE_BLOCK_NS);
        atomic_store_explicit(&cpu->event_reg, false, memory_order_release);
    }
    cpu->wfe_poll_ticks = poll_budget_next(budget, emu_timer_ticks() - block_start, vm->wfe_poll_min,
                                           vm->wfe_poll_max);

    atomic_fetch_sub_explicit(&vm->wfe_waiters, 1, memory_order_acq_rel);
    atomic_store_explicit(&cpu->wfe_watch_hva, 0, memory_order_release);
    atomic_store_explicit(&cpu->halted_wfi, false, memory_order_seq_cst);
}

void emu_sev(struct emu *vm) {
    for (uint32_t i = 0; i < vm->cpu_count; i++) {
        atomic_store_explicit(&vm->cpus[i]->event_reg, true, memory_order_release);
    }
    emu_host_sev();
    if (atomic_load_explicit(&vm->wfe_waiters, memory_order_acquire) == 0) {
        return;
    }
    for (uint32_t i = 0; i < vm->cpu_count; i++) {
        emu_unpark(vm, i);
    }
}

void emu_wfe_notify_write(struct emu *vm, uintptr_t hva) {
    uintptr_t line = hva & ~(uintptr_t)63U;
    for (uint32_t i = 0; i < vm->cpu_count; i++) {
        vcpu_t *c = vm->cpus[i];
        if (atomic_load_explicit(&c->wfe_watch_hva, memory_order_acquire) == line) {
            atomic_store_explicit(&c->event_reg, true, memory_order_release);
            emu_unpark(vm, i);
        }
    }
}
