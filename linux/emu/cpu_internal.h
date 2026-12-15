#ifndef LINUX_EMU_CPU_INTERNAL_H
#define LINUX_EMU_CPU_INTERNAL_H

#include "emu.h"
#include "cpu.h"
#include "mmu.h"
#include "cpu_fast_layout.h"

#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define CPU_ALWAYS_INLINE static inline __attribute__((always_inline))
#define CPU_COLD_MISS __attribute__((cold, noinline, preserve_most))

#define CPU_NEXT(cpu, next_ir, tlb_r, tlb_w)                                   \
    do {                                                                       \
        const ir_insn_t *_cpu_next = (next_ir);                                \
        if (_cpu_next->fast_offset != 0U) {                                    \
            (cpu)->fast_next = _cpu_next;                                      \
            return;                                                            \
        }                                                                      \
        [[clang::musttail]] return _cpu_next->handler((cpu), _cpu_next,        \
                                                      (tlb_r), (tlb_w));       \
    } while (0)

enum {
    IR_PAGE_INSNS = 1024,
    EXEC_CACHE_ENTRIES = 16384,
    EXEC_CACHE_MASK = EXEC_CACHE_ENTRIES - 1,
    RAS_SIZE = 16,
    RAS_MASK = RAS_SIZE - 1,
    BACKEDGE_BUDGET_INIT = 1024,
    JIT_HEAT = 32,
    JIT_REHEAT = 255,
};

enum : uint8_t {
    IR_FLAG_NONE = 0,
    IR_FLAG_INPAGE = 1U << 0,
    IR_FLAG_WIDE = 1U << 1,
    IR_FLAG_SIMD = 1U << 2,
    IR_FLAG_SETFLAGS = 1U << 3,
    IR_FLAG_SUB = 1U << 4,
    IR_FLAG_INV = 1U << 5,
    IR_FLAG_POST = 1U << 6,
    IR_FLAG_PRE = 1U << 7,
};

enum : uint32_t {
    CPU_FPSR_QC = 1U << 27,
};

enum : uint32_t {
    POOL_SLOTS_MAX = 6144,
    POOL_BUCKETS = 4096,
    POOL_SLOT_SHIFT = 16,
    POOL_SLOT_BYTES = 1U << POOL_SLOT_SHIFT,
    POOL_EVICT_BATCH = 64,
    POOL_NONE = UINT32_MAX,
};

typedef struct ir_sibling {
    struct ir_page *pg;
    uint64_t gen;
} ir_sibling_t;

typedef struct ir_page {
    _Atomic uint32_t gen;
    _Atomic uint8_t ref;
    uint32_t mode;
    uint32_t next;
    uint64_t pa_page;
    uintptr_t hva_page;
    uint64_t hash;
    uint32_t pfn_gen;
    uint32_t code_gen;
    alignas(16) ir_sibling_t sib[4];
    alignas(64) ir_insn_t insns[IR_PAGE_INSNS + 1];
    uint32_t words[IR_PAGE_INSNS];
} ir_page_t;

static_assert(sizeof(ir_page_t) <= POOL_SLOT_BYTES);

typedef struct exec_cache_entry {
    uint64_t tag;
    ir_page_t *pg;
    uint64_t exec_epoch;
    uint32_t pg_gen;
    uint32_t pad;
} exec_cache_entry_t;

static_assert(sizeof(exec_cache_entry_t) == 32);

struct vcpu_mmu_ctx {
    softtlb_entry_t tlb[SOFTTLB_BANK_COUNT][SOFTTLB_ENTRIES];
    exec_cache_entry_t exec_cache[EXEC_CACHE_ENTRIES];
};

typedef struct ras_entry {
    uint64_t pc;
    const ir_insn_t *ir;
    uint64_t tag;
    uint32_t gen;
    uint32_t host;
} ras_entry_t;

static_assert(sizeof(ras_entry_t) == 32);

typedef enum cpu_jit_block_state : uint8_t {
    JIT_BLOCK_FREE,
    JIT_BLOCK_PENDING,
    JIT_BLOCK_LIVE,
    JIT_BLOCK_DEAD,
} cpu_jit_block_state_t;

typedef struct cpu_jit_block {
    uint64_t pa_page;
    uint64_t hash;
    uint64_t epoch;
    uint32_t mode;
    uint32_t pfn_gen;
    uint32_t code_gen;
    uint32_t offset;
    uint32_t orig;
    uint32_t next;
    uint32_t seg_next;
    uint32_t pend_next;
    uint16_t index;
    uint16_t seg;
    cpu_jit_block_state_t state;
} cpu_jit_block_t;

typedef struct cpu_jit_patch {
    uint64_t pa_page;
    uint32_t mode;
    uint32_t pfn_gen;
    uint32_t code_gen;
    uint32_t site;
    uint32_t next;
    uint32_t seg_next;
    uint32_t in_prev;
    uint32_t in_next;
    uint16_t index;
    uint16_t seg;
    uint16_t tseg;
    bool hashed;
    bool linked;
} cpu_jit_patch_t;

typedef enum cpu_jit_segment_state : uint8_t {
    JIT_SEG_FREE,
    JIT_SEG_OPEN,
    JIT_SEG_FULL,
    JIT_SEG_RETIRED,
} cpu_jit_segment_state_t;

typedef struct cpu_jit_segment {
    uint64_t seq;
    uint64_t retire;
    uint32_t blocks;
    uint32_t patches;
    uint32_t incoming;
    uint32_t count;
    uint32_t gen;
    uint32_t holders;
    cpu_jit_segment_state_t state;
} cpu_jit_segment_t;

enum : uint32_t {
    JIT_BLOCK_BYTES = 512,
    JIT_BUCKET_BYTES = 8192,
    JIT_SEGMENT_BYTES = 1U << 20,
    JIT_CHUNK_BYTES = 128U << 10,
    JIT_RETIRE_AHEAD = 2,
    JIT_BLOCK_RESERVE = 4096,
};

CPU_ALWAYS_INLINE uint32_t cpu_pa_bucket(uint64_t pa_page, uint32_t buckets) {
    return (uint32_t)(((pa_page >> EMU_PAGE_SHIFT) * 0x9E3779B97F4A7C15ULL) >> 40) & (buckets - 1U);
}

typedef struct cpu_jit_arena {
    uint8_t *rx;
    uint8_t *rw;
    uint32_t size;
    uint32_t base_offset;
} cpu_jit_arena_t;

typedef struct cpu_jit_pool {
    os_unfair_lock toggle;
    os_unfair_lock lock;
    _Atomic bool active;
    alignas(128) _Atomic uint64_t pend_epoch;
    cpu_jit_arena_t arena;
    uint32_t segments;
    uint32_t block_count;
    uint32_t buckets;
    uint32_t open;
    uint32_t carve;
    uint32_t gen;
    uint64_t seq;
    cpu_jit_segment_t *seg;
    cpu_jit_block_t *blocks;
    uint32_t block_free;
    uint32_t block_avail;
    uint32_t pend_head;
    uint32_t pend_tail;
    cpu_jit_patch_t *patches;
    uint32_t patch_free;
    uint32_t *heads;
    uint32_t *patch_heads;
    alignas(128) _Atomic uint64_t retired;
} cpu_jit_pool_t;

typedef struct cpu_qs {
    alignas(128) _Atomic uint64_t qs;
    _Atomic bool parked;
} cpu_qs_t;

typedef struct cpu_pool {
    alignas(128) _Atomic uint64_t epoch;
    alignas(128) os_unfair_lock lock;
    uint32_t slots;
    uint32_t free_head;
    uint32_t clock;
    uint32_t retire_head;
    uint32_t retire_tail;
    alignas(128) _Atomic uint32_t code_gen;
    uint8_t *base;
    uint8_t *map;
    size_t map_bytes;
    struct emu *vm;
    _Atomic uint32_t *pfn_gen;
    uint64_t pfn_count;
    uint32_t slot_gen[POOL_SLOTS_MAX];
    uint32_t slot_link[POOL_SLOTS_MAX];
    uint64_t slot_retire[POOL_SLOTS_MAX];
    bool slot_live[POOL_SLOTS_MAX];
    bool slot_reusable[POOL_SLOTS_MAX];
    uint32_t heads[POOL_BUCKETS];
    cpu_qs_t qs[EMU_MAX_CPUS];
    cpu_jit_pool_t jit;
} cpu_pool_t;

typedef struct emu_park {
    alignas(64) _Atomic uint32_t seq;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} emu_park_t;

struct emu {
    uint8_t *ram;
    uint64_t ram_pa;
    uint64_t ram_size;
    uint64_t tcr_el1;
    uint64_t mair_el1;

    uint32_t cpu_count;
    vcpu_t *cpus[EMU_MAX_CPUS];

    alignas(128) _Atomic uint32_t wfe_waiters;
    alignas(128) _Atomic bool running;
    _Atomic bool suspended;
    _Atomic uint64_t timer_base;
    _Atomic bool counter_frozen;
    _Atomic uint64_t frozen_counter;

    cpu_pool_t *cpu_pool;
    uint32_t wfe_poll_min;
    uint32_t wfe_poll_max;
    emu_park_t park[EMU_MAX_CPUS];
};

typedef struct cpu_host_profile {
    uint32_t pool_slots;
    uint32_t jit_region_max;
    uint64_t host_reserve;
} cpu_host_profile_t;

const cpu_host_profile_t *cpu_host_profile(void);
size_t cpu_jit_footprint(void);

extern _Atomic uint32_t cpu_jit_generation;

void cpu_fast_run(vcpu_t *cpu);
uintptr_t cpu_fast_base(void);
void cpu_jit_reserve(void);
bool cpu_jit_arena_acquire(cpu_jit_arena_t *out);
void cpu_jit_arena_release(void);
void cpu_jit_arena_write(const cpu_jit_arena_t *arena, uint32_t offset, const uint32_t *code, uint32_t words);
void cpu_jit_arena_patch(const cpu_jit_arena_t *arena, uint32_t offset, uint32_t word);

typedef struct cpu_icache {
    ir_page_t *cur_page;
    uint64_t cur_exec_epoch;
    uint64_t cur_va;
    uint64_t cur_gen;
    uint32_t ras_sp;
    uint32_t host_fpcr;
    uint32_t host_fpsr;
    uint32_t jit_generation;
    alignas(64) ras_entry_t ras[RAS_SIZE];
    cpu_pool_t *pool;
    void *jit_work;
    ir_page_t *step_page;
    uint64_t qs_ticks;
    uint64_t ras_retired;
} cpu_icache_t;

CPU_ALWAYS_INLINE cpu_pool_t *cpu_pool(const vcpu_t *cpu) {
    return ((const cpu_icache_t *)cpu->icache)->pool;
}

CPU_ALWAYS_INLINE bool cpu_jit_stale(const vcpu_t *cpu) {
    return atomic_load_explicit(&cpu_jit_generation, memory_order_relaxed) !=
           ((const cpu_icache_t *)cpu->icache)->jit_generation;
}

CPU_ALWAYS_INLINE bool cpu_page_live(const vcpu_t *cpu) {
    const cpu_icache_t *ic = (const cpu_icache_t *)cpu->icache;
    return ic->cur_page != NULL &&
           atomic_load_explicit(&ic->cur_page->gen, memory_order_seq_cst) == (uint32_t)ic->cur_gen;
}

CPU_ALWAYS_INLINE uint64_t cpu_ir_pc(const vcpu_t *cpu, const ir_insn_t *ir) {
    const cpu_icache_t *ic = (const cpu_icache_t *)cpu->icache;
    return ic->cur_va + (uint64_t)(ir - ic->cur_page->insns) * 4ULL;
}

CPU_ALWAYS_INLINE void cpu_ras_rekey(vcpu_t *cpu) {
    cpu->ras_epoch = (uint32_t)cpu->ras_epoch | (cpu->tlb_asid_salt & MMU_SALT_ASID);
}

void cpu_pool_attach(vcpu_t *cpu);
bool cpu_qs_announce(vcpu_t *cpu);
void cpu_qs_park(vcpu_t *cpu);
bool cpu_qs_unpark(vcpu_t *cpu);
uint64_t cpu_qs_retire_epoch(cpu_pool_t *pool);
uint64_t cpu_qs_quiescent(cpu_pool_t *pool, const vcpu_t *self);
void cpu_jit_publish(cpu_pool_t *pool);
void cpu_qs_wait(cpu_pool_t *pool, vcpu_t *self, uint64_t target);
ir_page_t *cpu_pool_find(cpu_pool_t *pool, uint64_t pa_page, uint32_t mode, uint32_t *gen_out);
ir_page_t *cpu_pool_alloc(cpu_pool_t *pool, vcpu_t *self);
void cpu_pool_trim(cpu_pool_t *pool, const vcpu_t *self);
void cpu_pool_publish(cpu_pool_t *pool, ir_page_t *pg);
_Atomic uint32_t *cpu_pool_pfn_gen(cpu_pool_t *pool, uint64_t pa_page);
uint64_t cpu_pool_retire_pa(cpu_pool_t *pool, uint64_t pa_page);
uint64_t cpu_pool_retire_all(cpu_pool_t *pool);
void cpu_pool_retire_ranges(cpu_pool_t *pool, const struct emu_range *ranges, size_t count);
void cpu_pool_reclaim(cpu_pool_t *pool, bool aggressive);
void cpu_pool_destroy(struct emu *vm);
ir_page_t *cpu_pool_live(cpu_pool_t *pool, uint64_t pa_page, uint32_t mode);

CPU_ALWAYS_INLINE uint64_t cpu_get_x(const vcpu_t *cpu, uint32_t reg) {
    return cpu->x[reg];
}

CPU_ALWAYS_INLINE void cpu_set_x(vcpu_t *cpu, uint32_t reg, uint64_t val) {
    if (reg < 31U) {
        cpu->x[reg] = val;
    }
}

CPU_ALWAYS_INLINE uint64_t cpu_get_xsp(const vcpu_t *cpu, uint32_t reg) {
    return reg < 31U ? cpu->x[reg] : cpu->sp;
}

CPU_ALWAYS_INLINE void cpu_set_xsp(vcpu_t *cpu, uint32_t reg, uint64_t val) {
    if (reg < 31U) {
        cpu->x[reg] = val;
    } else {
        cpu->sp = val;
    }
}

CPU_ALWAYS_INLINE int64_t cpu_sext(uint64_t val, uint32_t bits) {
    uint32_t sh = (64U - bits) & 63U;
    return (int64_t)(val << sh) >> sh;
}

CPU_ALWAYS_INLINE bool cpu_cond_holds(uint32_t nzcv, uint32_t cond) {
    bool res;
    switch (cond >> 1) {
    case 0: res = (nzcv & (1U << 30)) != 0; break;
    case 1: res = (nzcv & (1U << 29)) != 0; break;
    case 2: res = (nzcv & (1U << 31)) != 0; break;
    case 3: res = (nzcv & (1U << 28)) != 0; break;
    case 4: res = (nzcv & (3U << 29)) == (1U << 29); break;
    case 5: res = (((nzcv >> 3) ^ nzcv) & (1U << 28)) == 0; break;
    case 6: res = ((((nzcv >> 3) ^ nzcv) & (1U << 28)) == 0) && ((nzcv & (1U << 30)) == 0); break;
    default: return true;
    }
    return (cond & 1U) ? !res : res;
}

CPU_ALWAYS_INLINE uint64_t cpu_lane_get_u(const uint8_t *v, uint32_t idx, uint32_t ebytes) {
    const uint8_t *p = v + idx * ebytes;
    switch (ebytes) {
    case 1U: return *p;
    case 2U: { uint16_t x; memcpy(&x, p, 2); return x; }
    case 4U: { uint32_t x; memcpy(&x, p, 4); return x; }
    default: { uint64_t x; memcpy(&x, p, 8); return x; }
    }
}

CPU_ALWAYS_INLINE int64_t cpu_lane_get_s(const uint8_t *v, uint32_t idx, uint32_t ebytes) {
    const uint8_t *p = v + idx * ebytes;
    switch (ebytes) {
    case 1U: return (int8_t)*p;
    case 2U: { int16_t x; memcpy(&x, p, 2); return x; }
    case 4U: { int32_t x; memcpy(&x, p, 4); return x; }
    default: { int64_t x; memcpy(&x, p, 8); return x; }
    }
}

CPU_ALWAYS_INLINE void cpu_lane_set(uint8_t *v, uint32_t idx, uint32_t ebytes, uint64_t val) {
    uint8_t *p = v + idx * ebytes;
    switch (ebytes) {
    case 1U: *p = (uint8_t)val; break;
    case 2U: { uint16_t x = (uint16_t)val; memcpy(p, &x, 2); break; }
    case 4U: { uint32_t x = (uint32_t)val; memcpy(p, &x, 4); break; }
    default: memcpy(p, &val, 8); break;
    }
}

CPU_ALWAYS_INLINE uint64_t cpu_lane_replicate(uint64_t val, uint32_t ebytes) {
    switch (ebytes) {
    case 1U: return (uint8_t)val * 0x0101010101010101ULL;
    case 2U: return (uint16_t)val * 0x0001000100010001ULL;
    case 4U: return (uint32_t)val * 0x0000000100000001ULL;
    default: return val;
    }
}

CPU_ALWAYS_INLINE void cpu_hw_write_fpcr(uint32_t v) {
    __asm__ volatile("msr fpcr, %0" : : "r"((uint64_t)v));
}

CPU_ALWAYS_INLINE uint32_t cpu_hw_read_fpsr(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, fpsr" : "=r"(v));
    return (uint32_t)v;
}

CPU_ALWAYS_INLINE void cpu_hw_write_fpsr(uint32_t v) {
    __asm__ volatile("msr fpsr, %0" : : "r"((uint64_t)v));
}

CPU_COLD_MISS void cpu_fp_enter_guest_slow(vcpu_t *cpu);
CPU_COLD_MISS void cpu_fp_leave_guest_slow(vcpu_t *cpu);

CPU_ALWAYS_INLINE void cpu_fp_ensure_guest(vcpu_t *cpu) {
    if (__builtin_expect(!cpu->fp_host_active, 0)) {
        cpu_fp_enter_guest_slow(cpu);
    }
}

CPU_ALWAYS_INLINE void cpu_fp_leave_guest(vcpu_t *cpu) {
    if (__builtin_expect(cpu->fp_host_active, 0)) {
        cpu_fp_leave_guest_slow(cpu);
    }
}

typedef struct cpu_read_res {
    uint64_t val;
    bool ok;
} cpu_read_res_t;

CPU_COLD_MISS cpu_read_res_t cpu_read_8_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va);
CPU_COLD_MISS cpu_read_res_t cpu_read_16_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va);
CPU_COLD_MISS cpu_read_res_t cpu_read_32_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va);
CPU_COLD_MISS cpu_read_res_t cpu_read_64_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va);
CPU_COLD_MISS bool cpu_write_8_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va, uint8_t val);
CPU_COLD_MISS bool cpu_write_16_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va, uint16_t val);
CPU_COLD_MISS bool cpu_write_32_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va, uint32_t val);
CPU_COLD_MISS bool cpu_write_64_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va, uint64_t val);

CPU_ALWAYS_INLINE bool cpu_read_8(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                  const softtlb_entry_t *tlb_r, uint64_t va, uint8_t *out) {
    uintptr_t hva;
    if (__builtin_expect(mmu_tlb_lookup_aligned(tlb_r, cpu->tlb_asid_salt, va, &hva), 1)) {
        *out = __atomic_load_n((const uint8_t *)hva, __ATOMIC_RELAXED);
        return true;
    }
    cpu_read_res_t r = cpu_read_8_miss(cpu, ir, pc_off, va);
    *out = (uint8_t)r.val;
    return r.ok;
}

CPU_ALWAYS_INLINE bool cpu_read_16(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                   const softtlb_entry_t *tlb_r, uint64_t va, uint16_t *out) {
    uintptr_t hva;
    if (__builtin_expect((va & 1ULL) == 0, 1)) {
        if (__builtin_expect(mmu_tlb_lookup_aligned(tlb_r, cpu->tlb_asid_salt, va, &hva), 1)) {
            *out = __atomic_load_n((const uint16_t *)hva, __ATOMIC_RELAXED);
            return true;
        }
    } else if (mmu_tlb_lookup(tlb_r, cpu->tlb_asid_salt, va, 2, &hva)) {
        memcpy(out, (const void *)hva, 2);
        return true;
    }
    cpu_read_res_t r = cpu_read_16_miss(cpu, ir, pc_off, va);
    *out = (uint16_t)r.val;
    return r.ok;
}

CPU_ALWAYS_INLINE bool cpu_read_32(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                   const softtlb_entry_t *tlb_r, uint64_t va, uint32_t *out) {
    uintptr_t hva;
    if (__builtin_expect((va & 3ULL) == 0, 1)) {
        if (__builtin_expect(mmu_tlb_lookup_aligned(tlb_r, cpu->tlb_asid_salt, va, &hva), 1)) {
            *out = __atomic_load_n((const uint32_t *)hva, __ATOMIC_RELAXED);
            return true;
        }
    } else if (mmu_tlb_lookup(tlb_r, cpu->tlb_asid_salt, va, 4, &hva)) {
        memcpy(out, (const void *)hva, 4);
        return true;
    }
    cpu_read_res_t r = cpu_read_32_miss(cpu, ir, pc_off, va);
    *out = (uint32_t)r.val;
    return r.ok;
}

CPU_ALWAYS_INLINE bool cpu_read_64(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                   const softtlb_entry_t *tlb_r, uint64_t va, uint64_t *out) {
    uintptr_t hva;
    if (__builtin_expect((va & 7ULL) == 0, 1)) {
        if (__builtin_expect(mmu_tlb_lookup_aligned(tlb_r, cpu->tlb_asid_salt, va, &hva), 1)) {
            *out = __atomic_load_n((const uint64_t *)hva, __ATOMIC_RELAXED);
            return true;
        }
    } else if (mmu_tlb_lookup(tlb_r, cpu->tlb_asid_salt, va, 8, &hva)) {
        memcpy(out, (const void *)hva, 8);
        return true;
    }
    cpu_read_res_t r = cpu_read_64_miss(cpu, ir, pc_off, va);
    *out = r.val;
    return r.ok;
}

CPU_ALWAYS_INLINE bool cpu_write_8(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                   const softtlb_entry_t *tlb_w, uint64_t va, uint8_t val) {
    uintptr_t hva;
    if (__builtin_expect(mmu_tlb_lookup_aligned(tlb_w, cpu->tlb_asid_salt, va, &hva), 1)) {
        __atomic_store_n((uint8_t *)hva, val, __ATOMIC_RELAXED);
        return true;
    }
    return cpu_write_8_miss(cpu, ir, pc_off, va, val);
}

CPU_ALWAYS_INLINE bool cpu_write_16(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                    const softtlb_entry_t *tlb_w, uint64_t va, uint16_t val) {
    uintptr_t hva;
    if (__builtin_expect((va & 1ULL) == 0, 1)) {
        if (__builtin_expect(mmu_tlb_lookup_aligned(tlb_w, cpu->tlb_asid_salt, va, &hva), 1)) {
            __atomic_store_n((uint16_t *)hva, val, __ATOMIC_RELAXED);
            return true;
        }
    } else if (mmu_tlb_lookup(tlb_w, cpu->tlb_asid_salt, va, 2, &hva)) {
        memcpy((void *)hva, &val, 2);
        return true;
    }
    return cpu_write_16_miss(cpu, ir, pc_off, va, val);
}

CPU_ALWAYS_INLINE bool cpu_write_32(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                    const softtlb_entry_t *tlb_w, uint64_t va, uint32_t val) {
    uintptr_t hva;
    if (__builtin_expect((va & 3ULL) == 0, 1)) {
        if (__builtin_expect(mmu_tlb_lookup_aligned(tlb_w, cpu->tlb_asid_salt, va, &hva), 1)) {
            __atomic_store_n((uint32_t *)hva, val, __ATOMIC_RELAXED);
            return true;
        }
    } else if (mmu_tlb_lookup(tlb_w, cpu->tlb_asid_salt, va, 4, &hva)) {
        memcpy((void *)hva, &val, 4);
        return true;
    }
    return cpu_write_32_miss(cpu, ir, pc_off, va, val);
}

CPU_ALWAYS_INLINE bool cpu_write_64(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                    const softtlb_entry_t *tlb_w, uint64_t va, uint64_t val) {
    uintptr_t hva;
    if (__builtin_expect((va & 7ULL) == 0, 1)) {
        if (__builtin_expect(mmu_tlb_lookup_aligned(tlb_w, cpu->tlb_asid_salt, va, &hva), 1)) {
            __atomic_store_n((uint64_t *)hva, val, __ATOMIC_RELAXED);
            return true;
        }
    } else if (mmu_tlb_lookup(tlb_w, cpu->tlb_asid_salt, va, 8, &hva)) {
        memcpy((void *)hva, &val, 8);
        return true;
    }
    return cpu_write_64_miss(cpu, ir, pc_off, va, val);
}

void vcpu_init(vcpu_t *cpu, struct emu *vm, uint32_t cpu_id);
void vcpu_destroy(vcpu_t *cpu);
void vcpu_run(vcpu_t *cpu);
void vcpu_step(vcpu_t *cpu);
void vcpu_raise_exception(vcpu_t *cpu, uint32_t esr, uint64_t far, uint64_t elr);
void vcpu_flush_icache_all(vcpu_t *cpu);
void vcpu_flush_icache_va(vcpu_t *cpu, uint64_t va);

void vcpu_raise_abort(vcpu_t *cpu, uint64_t va, const mmu_translation_t *tr, bool is_write, uint64_t elr,
                      bool fetch);

CPU_ALWAYS_INLINE bool cpu_check_sp_align(vcpu_t *cpu, uint32_t rn, uint64_t elr) {
    if (__builtin_expect(rn == 31U && (cpu->sp & 15ULL) != 0, 0)) {
        vcpu_raise_exception(cpu, (0x26U << 26) | (1U << 25), 0, elr);
        return false;
    }
    return true;
}

enum : uint16_t {
    SUBOP_CRC32B,
    SUBOP_CRC32H,
    SUBOP_CRC32W,
    SUBOP_CRC32X,
    SUBOP_CRC32CB,
    SUBOP_CRC32CH,
    SUBOP_CRC32CW,
    SUBOP_CRC32CX,
    SUBOP_FP_DP1,
    SUBOP_FP_DP2,
    SUBOP_FP_DP3,
    SUBOP_FP_CMP,
    SUBOP_FP_CCMP,
    SUBOP_FP_SEL,
    SUBOP_FP_IMM,
    SUBOP_FP_2INT,
    SUBOP_FP_2FIX,
    SUBOP_SIMD_IMM,
    SUBOP_SIMD_INS,
    SUBOP_SIMD_ONE,
    SUBOP_SIMD_EXT,
    SUBOP_SIMD_PERM,
    SUBOP_SIMD_TBL,
    SUBOP_SIMD_SAME,
    SUBOP_SIMD_SAME_FP16,
    SUBOP_SIMD_SAME2,
    SUBOP_SIMD_MISC,
    SUBOP_SIMD_MISC_FP16,
    SUBOP_SIMD_SHF,
    SUBOP_SIMD_DIFF,
    SUBOP_SIMD_ELEM,
    SUBOP_SIMD_ALL,
    SUBOP_SISD_SAME,
    SUBOP_SISD_SAME_FP16,
    SUBOP_SISD_SAME2,
    SUBOP_SISD_MISC,
    SUBOP_SISD_MISC_FP16,
    SUBOP_SISD_SHF,
    SUBOP_SISD_DIFF,
    SUBOP_SISD_ELEM,
    SUBOP_SISD_PAIR,
};

#define CPU_HOST_FEATURES(X)                                                                   \
    X(AES) X(BF16) X(CSSC) X(DotProd) X(FCMA) X(FHM) X(FlagM) X(FlagM2) X(FP16) X(FRINTTS) X(I8MM) \
    X(JSCVT) X(LRCPC) X(LSE) X(LSE2) X(RDM) X(SHA1) X(SHA256) X(SHA3) X(SHA512)

enum : uint32_t {
#define CPU_HOST_FEATURE_INDEX(name) CPU_HOST_INDEX_##name,
    CPU_HOST_FEATURES(CPU_HOST_FEATURE_INDEX)
#undef CPU_HOST_FEATURE_INDEX
    CPU_HOST_INDEX_CRC32,
};

enum : uint32_t {
#define CPU_HOST_FEATURE_BIT(name) CPU_HOST_FEAT_##name = 1U << CPU_HOST_INDEX_##name,
    CPU_HOST_FEATURES(CPU_HOST_FEATURE_BIT)
#undef CPU_HOST_FEATURE_BIT
    CPU_HOST_FEAT_CRC32 = 1U << CPU_HOST_INDEX_CRC32,
};

uint32_t cpu_host_features(void);
bool vcpu_check_interrupts(vcpu_t *cpu);

uint64_t emu_timer_ticks(void);
bool emu_timer_native(void);
void emu_wfe(vcpu_t *cpu);
void emu_sev(struct emu *vm);
void emu_wfe_notify_write(struct emu *vm, uintptr_t hva);

static inline void emu_host_sev(void) {
    __asm__ __volatile__("dsb ish\n\tsev" ::: "memory");
}

void cpu_op_ldst_unpriv(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_ldst_ord(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_ldapstl_unscaled(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_ldst_exclr(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_ldst_exclp(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_lse_cas(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_lse_casp(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_lse_memop(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_mops_cpy(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_mops_set(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_simd_ldst_multi(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_simd_ldst_single(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);

void cpu_op_crc32(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_fp_scalar(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_simd_dp(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);

void cpu_op_sysreg_mrs(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_sysreg_msr(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_pstate_msr(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_sys_insn(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_svc(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_brk(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_wfi(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_wfe(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_sev(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_sevl(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_barrier(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);
void cpu_op_clrex(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);

#endif
