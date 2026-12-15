#include "cpu_internal.h"
#include "a64_decode.inc"
#include "a64_sysreg_gen.inc"

#include <stdlib.h>

#define CPU_NOINLINE __attribute__((noinline))

enum : uint32_t {
    CPU_HOST_NATIVE = CPU_HOST_FEAT_AES | CPU_HOST_FEAT_BF16 | CPU_HOST_FEAT_FRINTTS | CPU_HOST_FEAT_I8MM |
                      CPU_HOST_FEAT_SHA1 | CPU_HOST_FEAT_SHA256 | CPU_HOST_FEAT_SHA3 | CPU_HOST_FEAT_SHA512,
};

CPU_ALWAYS_INLINE uint64_t cpu_page_va(const vcpu_t *cpu) {
    return ((const cpu_icache_t *)cpu->icache)->cur_va;
}

CPU_ALWAYS_INLINE void cpu_set_x_fast(vcpu_t *cpu, uint32_t reg, uint64_t val) {
    cpu->x[reg] = val;
}

CPU_ALWAYS_INLINE uint64_t cpu_adds64(uint64_t a, uint64_t b, uint32_t *nzcv_out) {
    uint64_t res, nzcv;
    __asm__("adds %0, %2, %3\n\tmrs %1, nzcv"
            : "=&r"(res), "=r"(nzcv)
            : "r"(a), "r"(b)
            : "cc");
    *nzcv_out = (uint32_t)nzcv;
    return res;
}

CPU_ALWAYS_INLINE uint64_t cpu_subs64(uint64_t a, uint64_t b, uint32_t *nzcv_out) {
    uint64_t res, nzcv;
    __asm__("subs %0, %2, %3\n\tmrs %1, nzcv"
            : "=&r"(res), "=r"(nzcv)
            : "r"(a), "r"(b)
            : "cc");
    *nzcv_out = (uint32_t)nzcv;
    return res;
}

CPU_ALWAYS_INLINE uint64_t cpu_adds32(uint32_t a, uint32_t b, uint32_t *nzcv_out) {
    uint32_t res;
    uint64_t nzcv;
    __asm__("adds %w0, %w2, %w3\n\tmrs %1, nzcv"
            : "=&r"(res), "=r"(nzcv)
            : "r"(a), "r"(b)
            : "cc");
    *nzcv_out = (uint32_t)nzcv;
    return (uint64_t)res;
}

CPU_ALWAYS_INLINE uint64_t cpu_subs32(uint32_t a, uint32_t b, uint32_t *nzcv_out) {
    uint32_t res;
    uint64_t nzcv;
    __asm__("subs %w0, %w2, %w3\n\tmrs %1, nzcv"
            : "=&r"(res), "=r"(nzcv)
            : "r"(a), "r"(b)
            : "cc");
    *nzcv_out = (uint32_t)nzcv;
    return (uint64_t)res;
}

CPU_ALWAYS_INLINE uint64_t cpu_adc64(uint64_t a, uint64_t b, uint32_t nzcv_in) {
    uint64_t res;
    __asm__("msr nzcv, %3\n\tadc %0, %1, %2"
            : "=&r"(res)
            : "r"(a), "r"(b), "r"((uint64_t)nzcv_in)
            : "cc");
    return res;
}

CPU_ALWAYS_INLINE uint64_t cpu_adcs64(uint64_t a, uint64_t b, uint32_t nzcv_in, uint32_t *nzcv_out) {
    uint64_t res, nzcv;
    __asm__("msr nzcv, %4\n\tadcs %0, %2, %3\n\tmrs %1, nzcv"
            : "=&r"(res), "=r"(nzcv)
            : "r"(a), "r"(b), "r"((uint64_t)nzcv_in)
            : "cc");
    *nzcv_out = (uint32_t)nzcv;
    return res;
}

CPU_ALWAYS_INLINE uint64_t cpu_sbc64(uint64_t a, uint64_t b, uint32_t nzcv_in) {
    uint64_t res;
    __asm__("msr nzcv, %3\n\tsbc %0, %1, %2"
            : "=&r"(res)
            : "r"(a), "r"(b), "r"((uint64_t)nzcv_in)
            : "cc");
    return res;
}

CPU_ALWAYS_INLINE uint64_t cpu_sbcs64(uint64_t a, uint64_t b, uint32_t nzcv_in, uint32_t *nzcv_out) {
    uint64_t res, nzcv;
    __asm__("msr nzcv, %4\n\tsbcs %0, %2, %3\n\tmrs %1, nzcv"
            : "=&r"(res), "=r"(nzcv)
            : "r"(a), "r"(b), "r"((uint64_t)nzcv_in)
            : "cc");
    *nzcv_out = (uint32_t)nzcv;
    return res;
}

CPU_ALWAYS_INLINE uint64_t cpu_adc32(uint32_t a, uint32_t b, uint32_t nzcv_in) {
    uint32_t res;
    __asm__("msr nzcv, %3\n\tadc %w0, %w1, %w2"
            : "=&r"(res)
            : "r"(a), "r"(b), "r"((uint64_t)nzcv_in)
            : "cc");
    return (uint64_t)res;
}

CPU_ALWAYS_INLINE uint64_t cpu_adcs32(uint32_t a, uint32_t b, uint32_t nzcv_in, uint32_t *nzcv_out) {
    uint32_t res;
    uint64_t nzcv;
    __asm__("msr nzcv, %4\n\tadcs %w0, %w2, %w3\n\tmrs %1, nzcv"
            : "=&r"(res), "=r"(nzcv)
            : "r"(a), "r"(b), "r"((uint64_t)nzcv_in)
            : "cc");
    *nzcv_out = (uint32_t)nzcv;
    return (uint64_t)res;
}

CPU_ALWAYS_INLINE uint64_t cpu_sbc32(uint32_t a, uint32_t b, uint32_t nzcv_in) {
    uint32_t res;
    __asm__("msr nzcv, %3\n\tsbc %w0, %w1, %w2"
            : "=&r"(res)
            : "r"(a), "r"(b), "r"((uint64_t)nzcv_in)
            : "cc");
    return (uint64_t)res;
}

CPU_ALWAYS_INLINE uint64_t cpu_sbcs32(uint32_t a, uint32_t b, uint32_t nzcv_in, uint32_t *nzcv_out) {
    uint32_t res;
    uint64_t nzcv;
    __asm__("msr nzcv, %4\n\tsbcs %w0, %w2, %w3\n\tmrs %1, nzcv"
            : "=&r"(res), "=r"(nzcv)
            : "r"(a), "r"(b), "r"((uint64_t)nzcv_in)
            : "cc");
    *nzcv_out = (uint32_t)nzcv;
    return (uint64_t)res;
}

CPU_ALWAYS_INLINE uint64_t cpu_ands64(uint64_t a, uint64_t b, uint32_t *nzcv_out) {
    uint64_t res, nzcv;
    __asm__("ands %0, %2, %3\n\tmrs %1, nzcv"
            : "=&r"(res), "=r"(nzcv)
            : "r"(a), "r"(b)
            : "cc");
    *nzcv_out = (uint32_t)nzcv;
    return res;
}

CPU_ALWAYS_INLINE uint64_t cpu_ands32(uint32_t a, uint32_t b, uint32_t *nzcv_out) {
    uint32_t res;
    uint64_t nzcv;
    __asm__("ands %w0, %w2, %w3\n\tmrs %1, nzcv"
            : "=&r"(res), "=r"(nzcv)
            : "r"(a), "r"(b)
            : "cc");
    *nzcv_out = (uint32_t)nzcv;
    return (uint64_t)res;
}

CPU_ALWAYS_INLINE uint32_t cpu_hw_read_fpcr(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, fpcr" : "=r"(v));
    return (uint32_t)v;
}

CPU_COLD_MISS void cpu_fp_enter_guest_slow(vcpu_t *cpu) {
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    ic->host_fpcr = cpu_hw_read_fpcr();
    ic->host_fpsr = cpu_hw_read_fpsr();
    cpu_hw_write_fpcr(cpu->fpcr & CPU_FPCR_MASK);
    cpu_hw_write_fpsr(cpu->fpsr & CPU_FPSR_MASK);
    cpu->fp_host_active = true;
}

CPU_COLD_MISS void cpu_fp_leave_guest_slow(vcpu_t *cpu) {
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    cpu->fpsr = (cpu->fpsr | cpu_hw_read_fpsr()) & CPU_FPSR_MASK;
    cpu_hw_write_fpcr(ic->host_fpcr);
    cpu_hw_write_fpsr(ic->host_fpsr);
    cpu->fp_host_active = false;
}

CPU_COLD_MISS cpu_read_res_t cpu_read_8_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va) {
    uint8_t v = 0;
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    bool ok = mmu_read_slow_n(cpu, va, 1, &v);
    return (cpu_read_res_t){v, ok};
}

CPU_COLD_MISS cpu_read_res_t cpu_read_16_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va) {
    uint16_t v = 0;
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    bool ok = mmu_read_slow_n(cpu, va, 2, &v);
    return (cpu_read_res_t){v, ok};
}

CPU_COLD_MISS cpu_read_res_t cpu_read_32_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va) {
    uint32_t v = 0;
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    bool ok = mmu_read_slow_n(cpu, va, 4, &v);
    return (cpu_read_res_t){v, ok};
}

CPU_COLD_MISS cpu_read_res_t cpu_read_64_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va) {
    uint64_t v = 0;
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    bool ok = mmu_read_slow_n(cpu, va, 8, &v);
    return (cpu_read_res_t){v, ok};
}

static CPU_COLD_MISS bool cpu_read_pair_64_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                         uint64_t va, uint64_t *out1, uint64_t *out2) {
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    return mmu_read_pair_64_slow(cpu, va, out1, out2);
}

static CPU_COLD_MISS bool cpu_read_128_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va, __uint128_t *out) {
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    return mmu_read_slow_n(cpu, va, 16, out);
}

CPU_COLD_MISS bool cpu_write_8_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va, uint8_t val) {
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    return mmu_write_slow_n(cpu, va, 1, &val);
}

CPU_COLD_MISS bool cpu_write_16_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va, uint16_t val) {
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    return mmu_write_slow_n(cpu, va, 2, &val);
}

CPU_COLD_MISS bool cpu_write_32_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va, uint32_t val) {
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    return mmu_write_slow_n(cpu, va, 4, &val);
}

CPU_COLD_MISS bool cpu_write_64_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va, uint64_t val) {
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    return mmu_write_slow_n(cpu, va, 8, &val);
}

static CPU_COLD_MISS bool cpu_write_pair_64_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                          uint64_t va, uint64_t val1, uint64_t val2) {
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    return mmu_write_pair_64_slow(cpu, va, val1, val2);
}

static CPU_COLD_MISS bool cpu_write_128_miss(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off, uint64_t va, __uint128_t val) {
    cpu->pc = cpu_ir_pc(cpu, ir) + pc_off;
    return mmu_write_slow_n(cpu, va, 16, &val);
}

CPU_ALWAYS_INLINE bool cpu_read_pair_64(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                        const softtlb_entry_t *tlb_r, uint64_t va,
                                        uint64_t *out1, uint64_t *out2) {
    uintptr_t hva;
    if (__builtin_expect((va & 7ULL) == 0 && (va & EMU_PAGE_MASK) <= (EMU_PAGE_SIZE - 16U), 1)) {
        if (__builtin_expect(mmu_tlb_lookup_aligned(tlb_r, cpu->tlb_asid_salt, va, &hva), 1)) {
            __asm__ volatile("ldp %0, %1, [%2]" : "=r"(*out1), "=r"(*out2) : "r"(hva) : "memory");
            return true;
        }
    }
    return cpu_read_pair_64_miss(cpu, ir, pc_off, va, out1, out2);
}

CPU_ALWAYS_INLINE bool cpu_read_128(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                    const softtlb_entry_t *tlb_r, uint64_t va, __uint128_t *out) {
    uintptr_t hva;
    if (__builtin_expect(mmu_tlb_lookup(tlb_r, cpu->tlb_asid_salt, va, 16, &hva), 1)) {
        memcpy(out, (const void *)hva, 16);
        return true;
    }
    return cpu_read_128_miss(cpu, ir, pc_off, va, out);
}

CPU_ALWAYS_INLINE bool cpu_write_pair_64(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                         const softtlb_entry_t *tlb_w, uint64_t va,
                                         uint64_t val1, uint64_t val2) {
    uintptr_t hva;
    if (__builtin_expect((va & 7ULL) == 0 && (va & EMU_PAGE_MASK) <= (EMU_PAGE_SIZE - 16U), 1)) {
        if (__builtin_expect(mmu_tlb_lookup_aligned(tlb_w, cpu->tlb_asid_salt, va, &hva), 1)) {
            __asm__ volatile("stp %0, %1, [%2]" : : "r"(val1), "r"(val2), "r"(hva) : "memory");
            return true;
        }
    }
    return cpu_write_pair_64_miss(cpu, ir, pc_off, va, val1, val2);
}

CPU_ALWAYS_INLINE bool cpu_write_128(vcpu_t *cpu, const ir_insn_t *ir, uint32_t pc_off,
                                     const softtlb_entry_t *tlb_w, uint64_t va, __uint128_t val) {
    uintptr_t hva;
    if (__builtin_expect(mmu_tlb_lookup(tlb_w, cpu->tlb_asid_salt, va, 16, &hva), 1)) {
        memcpy((void *)hva, &val, 16);
        return true;
    }
    return cpu_write_128_miss(cpu, ir, pc_off, va, val);
}

CPU_COLD_MISS static bool cpu_backedge_miss_pc(vcpu_t *cpu, uint64_t target_pc) {
    cpu->backedge_budget = BACKEDGE_BUDGET_INIT;
    if (!cpu_qs_announce(cpu) || vcpu_check_interrupts(cpu)) {
        cpu->pc = target_pc;
        return true;
    }
    return false;
}

CPU_ALWAYS_INLINE exec_cache_entry_t *exec_cache_slot(const vcpu_t *cpu, uint64_t pc, uint64_t *tag) {
    if (__builtin_expect((pc >> 48) != 0, 0)) {
        return NULL;
    }
    uint64_t salt = cpu->tlb_asid_salt;
    *tag = (pc & 0x0000fffffffff000ULL) | (salt & MMU_SALT_USER_TAG);
    return &((exec_cache_entry_t *)cpu->exec_cache)[((pc >> EMU_PAGE_SHIFT) ^ (uint32_t)salt) & EXEC_CACHE_MASK];
}

CPU_ALWAYS_INLINE ir_page_t *exec_cache_hit(const vcpu_t *cpu, const exec_cache_entry_t *e, uint64_t tag,
                                            uint32_t *gen) {
    if (__builtin_expect(e->tag == tag && e->exec_epoch == cpu->exec_epoch && e->pg != NULL &&
                         atomic_load_explicit(&e->pg->gen, memory_order_relaxed) == e->pg_gen, 1)) {
        ir_page_t *pg = e->pg;
        if (atomic_load_explicit(&pg->ref, memory_order_relaxed) == 0) {
            atomic_store_explicit(&pg->ref, 1, memory_order_relaxed);
        }
        *gen = e->pg_gen;
        return pg;
    }
    return NULL;
}

CPU_ALWAYS_INLINE const ir_insn_t *cpu_resolve_jump_pc_nobudget(vcpu_t *cpu, uint64_t target) {
    if (__builtin_expect((target & 3ULL) != 0, 0)) {
        cpu->pc = target;
        return NULL;
    }
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    uint64_t va_page = target & ~(uint64_t)EMU_PAGE_MASK;
    ir_page_t *pg = ic->cur_page;
    if (__builtin_expect(ic->cur_va == va_page && ic->cur_exec_epoch == cpu->exec_epoch &&
                         atomic_load_explicit(&pg->gen, memory_order_relaxed) == (uint32_t)ic->cur_gen, 0)) {
        return &pg->insns[(target & EMU_PAGE_MASK) >> 2];
    }
    uint64_t tag = 0;
    uint32_t gen = 0;
    const exec_cache_entry_t *e = exec_cache_slot(cpu, target, &tag);
    ir_page_t *npg = e != NULL ? exec_cache_hit(cpu, e, tag, &gen) : NULL;
    if (__builtin_expect(npg != NULL, 1)) {
        ic->cur_page = npg;
        ic->cur_gen = gen;
        ic->cur_va = va_page;
        ic->cur_exec_epoch = cpu->exec_epoch;
        return &npg->insns[(target & EMU_PAGE_MASK) >> 2];
    }
    cpu->pc = target;
    return NULL;
}

#define CPU_JUMP_PC_NOBUDGET(cpu, target, tlb_r, tlb_w)                        \
    do {                                                                       \
        const ir_insn_t *_cpu_jnext =                                          \
            cpu_resolve_jump_pc_nobudget((cpu), (target));                     \
        if (__builtin_expect(_cpu_jnext != NULL, 1)) {                         \
            CPU_NEXT((cpu), _cpu_jnext, (tlb_r), (tlb_w));                     \
        }                                                                      \
        return;                                                                \
    } while (0)

#define CPU_JUMP_PC(cpu, target, tlb_r, tlb_w)                                 \
    do {                                                                       \
        uint64_t _cpu_jtarget = (target);                                      \
        if (__builtin_expect(--(cpu)->backedge_budget <= 0, 0) &&              \
            cpu_backedge_miss_pc((cpu), _cpu_jtarget)) {                       \
            return;                                                            \
        }                                                                      \
        CPU_JUMP_PC_NOBUDGET((cpu), _cpu_jtarget, (tlb_r), (tlb_w));           \
    } while (0)

#define CPU_BRANCH(cpu, br, tlb_r, tlb_w)                                      \
    do {                                                                       \
        if ((br)->flags & IR_FLAG_INPAGE) {                                    \
            const ir_insn_t *_cpu_btarget = (br)->target_ir;                   \
            if (_cpu_btarget <= (br) &&                                        \
                __builtin_expect(--(cpu)->backedge_budget <= 0, 0) &&          \
                cpu_backedge_miss_pc((cpu), cpu_ir_pc((cpu), _cpu_btarget))) { \
                return;                                                        \
            }                                                                  \
            CPU_NEXT((cpu), _cpu_btarget, (tlb_r), (tlb_w));                   \
        }                                                                      \
        CPU_JUMP_PC((cpu), cpu_page_va(cpu) + (uint64_t)(br)->simm,            \
                    (tlb_r), (tlb_w));                                         \
    } while (0)

static inline uint8_t map_rd_zr(uint32_t rd) {
    return (uint8_t)(rd == 31U ? 32U : rd);
}

static bool vcpu_decode_bitmask(uint32_t n, uint32_t imms, uint32_t immr, bool is_64,
                                bool immediate, uint64_t *wmask_out, uint64_t *tmask_out) {
    uint32_t combined = (n << 6) | ((~imms) & 0x3FU);
    if (combined == 0U) {
        return false;
    }
    uint32_t len = 31U - (uint32_t)__builtin_clz(combined);
    if (len < 1U || (!is_64 && len >= 6U)) {
        return false;
    }
    uint32_t levels = (1U << len) - 1U;
    uint32_t s = imms & levels;
    uint32_t r = immr & levels;
    if (immediate && s == levels) {
        return false;
    }
    uint32_t esize = 1U << len;
    uint32_t diff = (s - r) & levels;
    uint64_t welem = (s == 63U) ? UINT64_MAX : ((1ULL << (s + 1U)) - 1ULL);
    uint64_t telem = (diff == 63U) ? UINT64_MAX : ((1ULL << (diff + 1U)) - 1ULL);
    uint64_t emask = (esize == 64U) ? UINT64_MAX : ((1ULL << esize) - 1ULL);
    if (r != 0U) {
        welem = ((welem >> r) | (welem << (esize - r))) & emask;
    }
    uint64_t wmask = welem;
    uint64_t tmask = telem;
    for (uint32_t sh = esize; sh < (is_64 ? 64U : 32U); sh <<= 1) {
        wmask |= wmask << sh;
        tmask |= tmask << sh;
    }
    if (!is_64) {
        wmask &= 0xFFFFFFFFULL;
        tmask &= 0xFFFFFFFFULL;
    }
    *wmask_out = wmask;
    if (tmask_out) *tmask_out = tmask;
    return true;
}

void vcpu_raise_exception(vcpu_t *cpu, uint32_t esr, uint64_t far, uint64_t elr) {
    cpu->exit = (vcpu_exit_t){.far = far, .esr = esr, .kind = VCPU_EXIT_SYNC};
    cpu->pc = elr;
}

static void invalidate_ctx(vcpu_mmu_ctx_t *ctx) {
    for (uint32_t b = 0; b < SOFTTLB_BANK_COUNT; ++b) {
        for (uint32_t i = 0; i < SOFTTLB_ENTRIES; ++i) {
            ctx->tlb[b][i].tag = SOFTTLB_TAG_INVALID;
            ctx->tlb[b][i].addend = 0;
        }
    }
    memset(ctx->exec_cache, 0, sizeof(ctx->exec_cache));
}

void vcpu_flush_icache_all(vcpu_t *cpu) {
    uint64_t epoch = cpu_pool_retire_all(cpu_pool(cpu));
    if (epoch > cpu->ivau_epoch) {
        cpu->ivau_epoch = epoch;
    }
    cpu->barrier_pending = true;
    cpu->exec_epoch++;
    cpu->ras_epoch++;
}

void vcpu_flush_icache_va(vcpu_t *cpu, uint64_t va) {
    uint64_t pa;
    if (!mmu_resolve_va_pa(cpu, va & ~(uint64_t)EMU_PAGE_MASK, &pa)) {
        return;
    }
    uint64_t epoch = cpu_pool_retire_pa(cpu_pool(cpu), pa & ~(uint64_t)EMU_PAGE_MASK);
    if (epoch > cpu->ivau_epoch) {
        cpu->ivau_epoch = epoch;
    }
    cpu->barrier_pending = true;
}

void vcpu_init(vcpu_t *cpu, struct emu *vm, uint32_t cpu_id) {
    memset(cpu, 0, sizeof(*cpu));
    cpu->vm = vm;
    cpu->cpu_id = cpu_id;
    cpu_icache_t *ic = calloc(1, sizeof(cpu_icache_t));
    cpu->icache = ic;
    posix_memalign((void **)&cpu->mmu_ctx, 64, sizeof(vcpu_mmu_ctx_t));
    cpu_pool_attach(cpu);
}

void vcpu_destroy(vcpu_t *cpu) {
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    free(ic->jit_work);
    free(ic->step_page);
    free(ic);
    free(cpu->mmu_ctx);
}

void emu_reset(struct emu_cpu *cpu) {
    struct emu *vm = cpu->vm;
    uint32_t cpu_id = cpu->cpu_id;
    void *icache = cpu->icache;
    vcpu_mmu_ctx_t *ctx = cpu->mmu_ctx;

    memset(cpu, 0, offsetof(vcpu_t, irq_pending));
    memset((uint8_t *)cpu + offsetof(vcpu_t, stop_requested), 0, sizeof(*cpu) - offsetof(vcpu_t, stop_requested));
    cpu->vm = vm;
    cpu->cpu_id = cpu_id;
    cpu->icache = icache;
    cpu->mmu_ctx = ctx;
    cpu->tlb = ctx->tlb;
    cpu->exec_cache = ctx->exec_cache;

    cpu->backedge_budget = BACKEDGE_BUDGET_INIT;
    cpu->exec_epoch = 1ULL;
    cpu->ras_epoch = 1ULL;
    cpu->tcr_el1 = vm->tcr_el1;
    cpu->mair_el1 = vm->mair_el1;
    cpu->counter_base = atomic_load_explicit(&vm->timer_base, memory_order_relaxed);

    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    ic->cur_page = NULL;
    ic->cur_exec_epoch = 0;
    ic->ras_sp = 0U;
    memset(ic->ras, 0, sizeof(ic->ras));

    invalidate_ctx(ctx);
    mmu_update_asid_salt(cpu);
}

static CPU_NOINLINE void op_page_end(vcpu_t *cpu, const ir_insn_t *ir,
                                     softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t next_pc = cpu_ir_pc(cpu, ir);
    CPU_JUMP_PC(cpu, next_pc, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_undef(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *, softtlb_entry_t *) {
    vcpu_raise_exception(cpu, 1U << 25, 0, cpu_ir_pc(cpu, ir));
}

static CPU_NOINLINE void op_nop(vcpu_t *cpu, const ir_insn_t *ir,
                                softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_add_imm64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_xsp(cpu, ir->rd, cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_add_imm32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint32_t res = (uint32_t)cpu_get_xsp(cpu, ir->rn) + (uint32_t)ir->target_or_imm;
    cpu_set_xsp(cpu, ir->rd, (uint64_t)res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_sub_imm64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_xsp(cpu, ir->rd, cpu_get_xsp(cpu, ir->rn) - ir->target_or_imm);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_sub_imm32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint32_t res = (uint32_t)cpu_get_xsp(cpu, ir->rn) - (uint32_t)ir->target_or_imm;
    cpu_set_xsp(cpu, ir->rd, (uint64_t)res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_adds_imm64(vcpu_t *cpu, const ir_insn_t *ir,
                                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t res = cpu_adds64(cpu_get_xsp(cpu, ir->rn), ir->target_or_imm, &cpu->nzcv);
    cpu_set_x_fast(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_adds_imm32(vcpu_t *cpu, const ir_insn_t *ir,
                                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t res = cpu_adds32((uint32_t)cpu_get_xsp(cpu, ir->rn), (uint32_t)ir->target_or_imm, &cpu->nzcv);
    cpu_set_x_fast(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_subs_imm64(vcpu_t *cpu, const ir_insn_t *ir,
                                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t res = cpu_subs64(cpu_get_xsp(cpu, ir->rn), ir->target_or_imm, &cpu->nzcv);
    cpu_set_x_fast(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_subs_imm32(vcpu_t *cpu, const ir_insn_t *ir,
                                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t res = cpu_subs32((uint32_t)cpu_get_xsp(cpu, ir->rn), (uint32_t)ir->target_or_imm, &cpu->nzcv);
    cpu_set_x_fast(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static inline uint64_t apply_shift(uint64_t val, uint32_t type, uint32_t amt, bool wide) {
    if (amt == 0U) {
        return wide ? val : (uint64_t)(uint32_t)val;
    }
    if (wide) {
        switch (type) {
        case 0U: return val << amt;
        case 1U: return val >> amt;
        case 2U: return (uint64_t)((int64_t)val >> amt);
        default: return (val >> amt) | (val << (64U - amt));
        }
    }
    uint32_t v = (uint32_t)val;
    switch (type) {
    case 0U: return (uint64_t)(v << amt);
    case 1U: return (uint64_t)(v >> amt);
    case 2U: return (uint64_t)(uint32_t)((int32_t)v >> amt);
    default: return (uint64_t)((v >> amt) | (v << (32U - amt)));
    }
}

static inline uint64_t apply_extend(uint64_t val, uint32_t opt, uint32_t sh) {
    uint64_t ext;
    switch (opt) {
    case 0U: ext = (uint8_t)val; break;
    case 1U: ext = (uint16_t)val; break;
    case 2U: ext = (uint32_t)val; break;
    case 3U: ext = val; break;
    case 4U: ext = (uint64_t)(int64_t)(int8_t)val; break;
    case 5U: ext = (uint64_t)(int64_t)(int16_t)val; break;
    case 6U: ext = (uint64_t)(int64_t)(int32_t)val; break;
    default: ext = val; break;
    }
    return ext << sh;
}

static CPU_NOINLINE void op_addsub_shift(vcpu_t *cpu, const ir_insn_t *ir,
                                         softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    bool sub = (ir->flags & IR_FLAG_SUB) != 0;
    bool setf = (ir->flags & IR_FLAG_SETFLAGS) != 0;
    uint32_t sh_type = (ir->op >> 8) & 3U;
    uint32_t sh_amt = ir->op & 0x3FU;
    uint64_t a = cpu_get_x(cpu, ir->rn);
    uint64_t b = apply_shift(cpu_get_x(cpu, ir->rm), sh_type, sh_amt, wide);
    uint64_t res;
    if (wide) {
        if (setf) res = sub ? cpu_subs64(a, b, &cpu->nzcv) : cpu_adds64(a, b, &cpu->nzcv);
        else res = sub ? (a - b) : (a + b);
    } else {
        if (setf) res = sub ? cpu_subs32((uint32_t)a, (uint32_t)b, &cpu->nzcv)
                            : cpu_adds32((uint32_t)a, (uint32_t)b, &cpu->nzcv);
        else res = (uint64_t)(sub ? ((uint32_t)a - (uint32_t)b) : ((uint32_t)a + (uint32_t)b));
    }
    cpu_set_x(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_add_reg64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, cpu_get_x(cpu, ir->rn) + cpu_get_x(cpu, ir->rm));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_add_reg32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)((uint32_t)cpu_get_x(cpu, ir->rn) + (uint32_t)cpu_get_x(cpu, ir->rm)));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_sub_reg64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, cpu_get_x(cpu, ir->rn) - cpu_get_x(cpu, ir->rm));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_sub_reg32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)((uint32_t)cpu_get_x(cpu, ir->rn) - (uint32_t)cpu_get_x(cpu, ir->rm)));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_subs_reg64(vcpu_t *cpu, const ir_insn_t *ir,
                                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t res = cpu_subs64(cpu_get_x(cpu, ir->rn), cpu_get_x(cpu, ir->rm), &cpu->nzcv);
    cpu_set_x_fast(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_subs_reg32(vcpu_t *cpu, const ir_insn_t *ir,
                                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t res = cpu_subs32((uint32_t)cpu_get_x(cpu, ir->rn), (uint32_t)cpu_get_x(cpu, ir->rm), &cpu->nzcv);
    cpu_set_x_fast(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_addsub_ext(vcpu_t *cpu, const ir_insn_t *ir,
                                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    bool sub = (ir->flags & IR_FLAG_SUB) != 0;
    bool setf = (ir->flags & IR_FLAG_SETFLAGS) != 0;
    uint32_t opt = (ir->op >> 8) & 7U;
    uint32_t sh = ir->op & 7U;
    uint64_t a = cpu_get_xsp(cpu, ir->rn);
    uint64_t b = apply_extend(cpu_get_x(cpu, ir->rm), opt, sh);
    uint64_t res;
    if (wide) {
        if (setf) res = sub ? cpu_subs64(a, b, &cpu->nzcv) : cpu_adds64(a, b, &cpu->nzcv);
        else res = sub ? (a - b) : (a + b);
    } else {
        if (setf) res = sub ? cpu_subs32((uint32_t)a, (uint32_t)b, &cpu->nzcv)
                            : cpu_adds32((uint32_t)a, (uint32_t)b, &cpu->nzcv);
        else res = (uint64_t)(sub ? ((uint32_t)a - (uint32_t)b) : ((uint32_t)a + (uint32_t)b));
    }
    if (setf) cpu_set_x(cpu, ir->rd, res);
    else cpu_set_xsp(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_addsub_carry(vcpu_t *cpu, const ir_insn_t *ir,
                                         softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    bool sub = (ir->flags & IR_FLAG_SUB) != 0;
    bool setf = (ir->flags & IR_FLAG_SETFLAGS) != 0;
    uint64_t a = cpu_get_x(cpu, ir->rn);
    uint64_t b = cpu_get_x(cpu, ir->rm);
    uint64_t res;
    if (wide) {
        if (sub) res = setf ? cpu_sbcs64(a, b, cpu->nzcv, &cpu->nzcv) : cpu_sbc64(a, b, cpu->nzcv);
        else res = setf ? cpu_adcs64(a, b, cpu->nzcv, &cpu->nzcv) : cpu_adc64(a, b, cpu->nzcv);
    } else {
        if (sub) res = setf ? cpu_sbcs32((uint32_t)a, (uint32_t)b, cpu->nzcv, &cpu->nzcv)
                            : cpu_sbc32((uint32_t)a, (uint32_t)b, cpu->nzcv);
        else res = setf ? cpu_adcs32((uint32_t)a, (uint32_t)b, cpu->nzcv, &cpu->nzcv)
                        : cpu_adc32((uint32_t)a, (uint32_t)b, cpu->nzcv);
    }
    cpu_set_x(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_log_imm(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    uint64_t a = cpu_get_x(cpu, ir->rn);
    uint64_t imm = ir->target_or_imm;
    if (!wide) a = (uint32_t)a;
    switch (ir->op) {
    case 0U: cpu_set_xsp(cpu, ir->rd, a & imm); break;
    case 1U: cpu_set_xsp(cpu, ir->rd, a | imm); break;
    case 2U: cpu_set_xsp(cpu, ir->rd, a ^ imm); break;
    default: {
        uint64_t r = wide ? cpu_ands64(a, imm, &cpu->nzcv) : cpu_ands32((uint32_t)a, (uint32_t)imm, &cpu->nzcv);
        cpu_set_x(cpu, ir->rd, r);
        break;
    }
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_log_shift(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    bool inv = (ir->flags & IR_FLAG_INV) != 0;
    uint32_t sh_type = (ir->op >> 8) & 3U;
    uint32_t sh_amt = ir->op & 0x3FU;
    uint32_t opc = (ir->op >> 10) & 3U;
    uint64_t a = cpu_get_x(cpu, ir->rn);
    uint64_t b = apply_shift(cpu_get_x(cpu, ir->rm), sh_type, sh_amt, wide);
    if (!wide) a = (uint32_t)a;
    if (inv) b = wide ? ~b : (uint64_t)(uint32_t)~b;
    uint64_t res;
    switch (opc) {
    case 0U: res = a & b; break;
    case 1U: res = a | b; break;
    case 2U: res = a ^ b; break;
    default: res = wide ? cpu_ands64(a, b, &cpu->nzcv) : cpu_ands32((uint32_t)a, (uint32_t)b, &cpu->nzcv); break;
    }
    cpu_set_x(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_mov_reg64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, cpu_get_x(cpu, ir->rm));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_mov_reg32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)(uint32_t)cpu_get_x(cpu, ir->rm));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_and_reg64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, cpu_get_x(cpu, ir->rn) & cpu_get_x(cpu, ir->rm));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_orr_reg64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, cpu_get_x(cpu, ir->rn) | cpu_get_x(cpu, ir->rm));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_eor_reg64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, cpu_get_x(cpu, ir->rn) ^ cpu_get_x(cpu, ir->rm));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_and_reg32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)((uint32_t)cpu_get_x(cpu, ir->rn) & (uint32_t)cpu_get_x(cpu, ir->rm)));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_orr_reg32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)((uint32_t)cpu_get_x(cpu, ir->rn) | (uint32_t)cpu_get_x(cpu, ir->rm)));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_eor_reg32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)((uint32_t)cpu_get_x(cpu, ir->rn) ^ (uint32_t)cpu_get_x(cpu, ir->rm)));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ands_reg64(vcpu_t *cpu, const ir_insn_t *ir,
                                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t r = cpu_ands64(cpu_get_x(cpu, ir->rn), cpu_get_x(cpu, ir->rm), &cpu->nzcv);
    cpu_set_x_fast(cpu, ir->rd, r);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ands_reg32(vcpu_t *cpu, const ir_insn_t *ir,
                                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t r = cpu_ands32((uint32_t)cpu_get_x(cpu, ir->rn), (uint32_t)cpu_get_x(cpu, ir->rm), &cpu->nzcv);
    cpu_set_x_fast(cpu, ir->rd, r);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_mov_imm(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, ir->target_or_imm);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_adr(vcpu_t *cpu, const ir_insn_t *ir,
                                softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, cpu_page_va(cpu) + (uint64_t)ir->simm);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_lsl_imm64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, cpu_get_x(cpu, ir->rn) << ir->op);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_lsl_imm32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)((uint32_t)cpu_get_x(cpu, ir->rn) << ir->op));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_lsr_imm64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, cpu_get_x(cpu, ir->rn) >> ir->op);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_lsr_imm32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)((uint32_t)cpu_get_x(cpu, ir->rn) >> ir->op));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_asr_imm64(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)((int64_t)cpu_get_x(cpu, ir->rn) >> ir->op));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_asr_imm32(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)(uint32_t)((int32_t)(uint32_t)cpu_get_x(cpu, ir->rn) >> ir->op));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ubfx64(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (cpu_get_x(cpu, ir->rn) >> ir->op) & ir->target_or_imm);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ubfx32(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)(((uint32_t)cpu_get_x(cpu, ir->rn) >> ir->op) & (uint32_t)ir->target_or_imm));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_sbfx64(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint32_t lsh = ir->op >> 8;
    uint32_t rsh = ir->op & 0xFFU;
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)((int64_t)(cpu_get_x(cpu, ir->rn) << lsh) >> rsh));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_sbfx32(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint32_t lsh = ir->op >> 8;
    uint32_t rsh = ir->op & 0xFFU;
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)(uint32_t)((int32_t)((uint32_t)cpu_get_x(cpu, ir->rn) << lsh) >> rsh));
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_movk(vcpu_t *cpu, const ir_insn_t *ir,
                                 softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    uint32_t sh = ir->op;
    uint64_t cur = cpu_get_x(cpu, ir->rd);
    uint64_t val = (cur & ~(0xFFFFULL << sh)) | (ir->target_or_imm << sh);
    if (!wide) val = (uint32_t)val;
    cpu_set_x(cpu, ir->rd, val);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_bitfield(vcpu_t *cpu, const ir_insn_t *ir,
                                     softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    uint32_t opc = (ir->op >> 12) & 3U;
    uint32_t immr = (ir->op >> 6) & 0x3FU;
    uint32_t imms = ir->op & 0x3FU;
    uint64_t src = cpu_get_x(cpu, ir->rn);
    uint64_t dst = opc == 1U ? cpu_get_x(cpu, ir->rd) : 0ULL;
    uint64_t wmask = 0, tmask = 0;
    vcpu_decode_bitmask(wide ? 1U : 0U, imms, immr, wide, false, &wmask, &tmask);
    uint64_t rot;
    if (wide) {
        rot = immr ? ((src >> immr) | (src << (64U - immr))) : src;
    } else {
        uint32_t s32 = (uint32_t)src;
        dst = (uint32_t)dst;
        rot = immr ? (uint64_t)((s32 >> immr) | (s32 << (32U - immr))) : (uint64_t)s32;
    }
    uint64_t bot = (dst & ~wmask) | (rot & wmask);
    uint64_t top = 0;
    if (opc == 0U) {
        bool sign = ((src >> imms) & 1ULL) != 0;
        top = sign ? (wide ? UINT64_MAX : 0xFFFFFFFFULL) : 0ULL;
    } else if (opc == 1U) {
        top = dst;
    }
    uint64_t res = (top & ~tmask) | (bot & tmask);
    if (!wide) res = (uint32_t)res;
    cpu_set_x(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_extr(vcpu_t *cpu, const ir_insn_t *ir,
                                 softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    uint32_t lsb = ir->op;
    uint64_t hi = cpu_get_x(cpu, ir->rn);
    uint64_t lo = cpu_get_x(cpu, ir->rm);
    uint64_t res;
    if (wide) {
        res = lsb == 0U ? lo : ((lo >> lsb) | (hi << (64U - lsb)));
    } else {
        uint32_t h32 = (uint32_t)hi, l32 = (uint32_t)lo;
        res = lsb == 0U ? (uint64_t)l32 : (uint64_t)((l32 >> lsb) | (h32 << (32U - lsb)));
    }
    cpu_set_x(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_condcmp(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint32_t cond = ir->op & 15U;
    uint32_t nzcv_imm = (ir->op >> 4) & 15U;
    if (!cpu_cond_holds(cpu->nzcv, cond)) {
        cpu->nzcv = nzcv_imm << 28;
        CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
    }
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    bool sub = (ir->flags & IR_FLAG_SUB) != 0;
    bool is_imm = (ir->flags & IR_FLAG_INV) != 0;
    uint64_t a = cpu_get_x(cpu, ir->rn);
    uint64_t b = is_imm ? ir->target_or_imm : cpu_get_x(cpu, ir->rm);
    if (wide) {
        if (sub) (void)cpu_subs64(a, b, &cpu->nzcv);
        else (void)cpu_adds64(a, b, &cpu->nzcv);
    } else {
        if (sub) (void)cpu_subs32((uint32_t)a, (uint32_t)b, &cpu->nzcv);
        else (void)cpu_adds32((uint32_t)a, (uint32_t)b, &cpu->nzcv);
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_condsel(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    uint32_t cond = ir->op & 15U;
    uint32_t kind = (ir->op >> 4) & 3U;
    uint64_t res;
    if (cpu_cond_holds(cpu->nzcv, cond)) {
        res = cpu_get_x(cpu, ir->rn);
    } else {
        uint64_t m = cpu_get_x(cpu, ir->rm);
        if (kind == 0U) res = m;
        else if (kind == 1U) res = m + 1ULL;
        else if (kind == 2U) res = ~m;
        else res = -m;
    }
    if (!wide) res = (uint32_t)res;
    cpu_set_x(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_dp_1src(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    uint64_t v = cpu_get_x(cpu, ir->rn);
    uint64_t res = 0;
    switch (ir->op) {
    case 0U:
        if (wide) {
            __asm__("rbit %0, %1" : "=r"(res) : "r"(v));
        } else {
            uint32_t r32;
            __asm__("rbit %w0, %w1" : "=r"(r32) : "r"((uint32_t)v));
            res = r32;
        }
        break;
    case 1U:
        if (wide) {
            __asm__("rev16 %0, %1" : "=r"(res) : "r"(v));
        } else {
            uint32_t r32;
            __asm__("rev16 %w0, %w1" : "=r"(r32) : "r"((uint32_t)v));
            res = r32;
        }
        break;
    case 2U:
        if (wide) {
            __asm__("rev32 %0, %1" : "=r"(res) : "r"(v));
        } else {
            res = __builtin_bswap32((uint32_t)v);
        }
        break;
    case 3U:
        res = __builtin_bswap64(v);
        break;
    case 4U:
        if (wide) res = v == 0ULL ? 64ULL : (uint64_t)__builtin_clzll(v);
        else res = ((uint32_t)v) == 0U ? 32ULL : (uint64_t)__builtin_clz((uint32_t)v);
        break;
    default:
        if (wide) {
            uint64_t x = v ^ (uint64_t)((int64_t)v >> 63);
            uint64_t y = x << 1;
            res = y == 0ULL ? 63ULL : (uint64_t)(__builtin_clzll(y));
        } else {
            uint32_t v32 = (uint32_t)v;
            uint32_t x = v32 ^ (uint32_t)((int32_t)v32 >> 31);
            uint32_t y = x << 1;
            res = y == 0U ? 31ULL : (uint64_t)(__builtin_clz(y));
        }
        break;
    }
    cpu_set_x(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static uint64_t cssc_minmax(uint32_t opc, uint32_t bits, uint64_t a, uint64_t b) {
    bool less = (opc & 1U) ? a < b : cpu_sext(a, bits) < cpu_sext(b, bits);
    return less == ((opc & 2U) != 0) ? a : b;
}

static CPU_NOINLINE void op_cssc(vcpu_t *cpu, const ir_insn_t *ir,
                                 softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint32_t word = (uint32_t)ir->target_or_imm;
    uint32_t bits = (word >> 31) ? 64U : 32U;
    uint64_t mask = bits == 64U ? UINT64_MAX : UINT32_MAX;
    uint64_t n = cpu_get_x(cpu, (word >> 5) & 31U) & mask;
    uint64_t res;
    if (((word >> 27) & 1U) == 0U) {
        uint32_t opc = (word >> 18) & 3U;
        uint32_t imm8 = (word >> 10) & 0xFFU;
        res = cssc_minmax(opc, bits, n, (opc & 1U) ? imm8 : (uint64_t)(int64_t)(int8_t)imm8);
    } else if (((word >> 30) & 1U) == 0U) {
        res = cssc_minmax((word >> 10) & 3U, bits, n, cpu_get_x(cpu, (word >> 16) & 31U) & mask);
    } else {
        switch ((word >> 10) & 0x3FU) {
        case 6U: res = n == 0U ? bits : (uint64_t)__builtin_ctzll(n); break;
        case 7U: res = (uint64_t)__builtin_popcountll(n); break;
        default: res = cpu_sext(n, bits) < 0 ? -n : n; break;
        }
    }
    cpu_set_x(cpu, word & 31U, res & mask);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_flagm(vcpu_t *cpu, const ir_insn_t *ir,
                                  softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint32_t word = (uint32_t)ir->target_or_imm;
    uint32_t n = (cpu->nzcv >> 31) & 1U, z = (cpu->nzcv >> 30) & 1U;
    uint32_t c = (cpu->nzcv >> 29) & 1U, v = (cpu->nzcv >> 28) & 1U;
    if (word == 0xD500401FU) {
        c ^= 1U;
    } else if (word == 0xD500403FU) {
        uint32_t nn = !c && !z, nz = z && c, nc = c || z, nv = !c && z;
        n = nn, z = nz, c = nc, v = nv;
    } else if (word == 0xD500405FU) {
        z = z | v;
        c = c & !v;
        n = 0U;
        v = 0U;
    } else if ((word >> 31) == 0U) {
        uint32_t x = (uint32_t)cpu_get_x(cpu, (word >> 5) & 31U);
        uint32_t msb = ((word >> 14) & 1U) ? 15U : 7U;
        n = (x >> msb) & 1U;
        z = (x & ((2U << msb) - 1U)) == 0U;
        v = ((x >> (msb + 1U)) ^ (x >> msb)) & 1U;
    } else {
        uint64_t x = cpu_get_x(cpu, (word >> 5) & 31U);
        uint32_t shift = (word >> 15) & 63U;
        uint32_t flags = (uint32_t)((x >> shift) | (shift ? x << (64U - shift) : 0U)) & 15U;
        uint32_t keep = (cpu->nzcv >> 28) & ~word & 15U;
        cpu->nzcv = ((flags & word & 15U) | keep) << 28;
        CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
    }
    cpu->nzcv = (n << 31) | (z << 30) | (c << 29) | (v << 28);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_dp_2src(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    uint64_t a = cpu_get_x(cpu, ir->rn);
    uint64_t b = cpu_get_x(cpu, ir->rm);
    uint64_t res = 0;
    switch (ir->op) {
    case 0U:
        if (wide) res = b == 0ULL ? 0ULL : (a / b);
        else { uint32_t b32 = (uint32_t)b; res = b32 == 0U ? 0ULL : (uint64_t)((uint32_t)a / b32); }
        break;
    case 1U:
        if (wide) {
            int64_t sa = (int64_t)a, sb = (int64_t)b;
            if (sb == 0) res = 0ULL;
            else if (sa == INT64_MIN && sb == -1) res = (uint64_t)INT64_MIN;
            else res = (uint64_t)(sa / sb);
        } else {
            int32_t sa = (int32_t)a, sb = (int32_t)b;
            if (sb == 0) res = 0ULL;
            else if (sa == INT32_MIN && sb == -1) res = (uint64_t)(uint32_t)INT32_MIN;
            else res = (uint64_t)(uint32_t)(sa / sb);
        }
        break;
    case 2U:
        res = wide ? (a << (b & 63U)) : (uint64_t)((uint32_t)a << (b & 31U));
        break;
    case 3U:
        res = wide ? (a >> (b & 63U)) : (uint64_t)((uint32_t)a >> (b & 31U));
        break;
    case 4U:
        res = wide ? (uint64_t)((int64_t)a >> (b & 63U))
                   : (uint64_t)(uint32_t)((int32_t)a >> (b & 31U));
        break;
    default: {
        uint32_t sh = wide ? (uint32_t)(b & 63U) : (uint32_t)(b & 31U);
        if (wide) res = sh == 0U ? a : ((a >> sh) | (a << (64U - sh)));
        else { uint32_t a32 = (uint32_t)a; res = sh == 0U ? (uint64_t)a32 : (uint64_t)((a32 >> sh) | (a32 << (32U - sh))); }
        break;
    }
    }
    cpu_set_x(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_dp_3src(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t n = cpu_get_x(cpu, ir->rn);
    uint64_t m = cpu_get_x(cpu, ir->rm);
    uint64_t a = cpu_get_x(cpu, ir->ra);
    uint64_t res = 0;
    switch (ir->op) {
    case 0U: res = (uint64_t)((uint32_t)a + (uint32_t)n * (uint32_t)m); break;
    case 1U: res = (uint64_t)((uint32_t)a - (uint32_t)n * (uint32_t)m); break;
    case 2U: res = a + n * m; break;
    case 3U: res = a - n * m; break;
    case 4U: res = a + (uint64_t)((int64_t)(int32_t)n * (int64_t)(int32_t)m); break;
    case 5U: res = a - (uint64_t)((int64_t)(int32_t)n * (int64_t)(int32_t)m); break;
    case 6U: res = a + (uint64_t)(uint32_t)n * (uint64_t)(uint32_t)m; break;
    case 7U: res = a - (uint64_t)(uint32_t)n * (uint64_t)(uint32_t)m; break;
    case 8U: res = (uint64_t)(((__int128)(int64_t)n * (__int128)(int64_t)m) >> 64); break;
    default: res = (uint64_t)(((__uint128_t)n * (__uint128_t)m) >> 64); break;
    }
    cpu_set_x(cpu, ir->rd, res);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_b(vcpu_t *cpu, const ir_insn_t *ir,
                              softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    CPU_BRANCH(cpu, ir, tlb_r, tlb_w);
}

CPU_ALWAYS_INLINE void cpu_ras_push(vcpu_t *cpu, const ir_insn_t *ir) {
    uint64_t ret_pc = cpu_ir_pc(cpu, ir) + 4ULL;
    cpu->x[30] = ret_pc;
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    ras_entry_t *re = &ic->ras[ic->ras_sp++ & RAS_MASK];
    re->pc = ret_pc;
    re->ir = ir + 1;
    re->tag = cpu->ras_epoch;
    re->gen = (uint32_t)ic->cur_gen;
    re->host = 0;
}

static CPU_NOINLINE void op_bl(vcpu_t *cpu, const ir_insn_t *ir,
                               softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu_ras_push(cpu, ir);
    CPU_BRANCH(cpu, ir, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_b_cond(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (cpu_cond_holds(cpu->nzcv, ir->op)) {
        CPU_BRANCH(cpu, ir, tlb_r, tlb_w);
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_cbz(vcpu_t *cpu, const ir_insn_t *ir,
                                softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t v = cpu_get_x(cpu, ir->rd);
    if (!(ir->flags & IR_FLAG_WIDE)) v = (uint32_t)v;
    bool taken = (ir->flags & IR_FLAG_INV) ? (v != 0ULL) : (v == 0ULL);
    if (taken) {
        CPU_BRANCH(cpu, ir, tlb_r, tlb_w);
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_tbz(vcpu_t *cpu, const ir_insn_t *ir,
                                softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t bit = (cpu_get_x(cpu, ir->rd) >> ir->op) & 1ULL;
    bool taken = (ir->flags & IR_FLAG_INV) ? (bit != 0ULL) : (bit == 0ULL);
    if (taken) {
        CPU_BRANCH(cpu, ir, tlb_r, tlb_w);
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ret(vcpu_t *cpu, const ir_insn_t *ir,
                                softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t target = cpu_get_x(cpu, ir->rn);
    if (__builtin_expect(--cpu->backedge_budget <= 0, 0)) {
        if (cpu_backedge_miss_pc(cpu, target)) {
            return;
        }
    }
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    uint32_t idx = (ic->ras_sp - 1U) & RAS_MASK;
    const ras_entry_t *re = &ic->ras[idx];
    if (__builtin_expect(re->pc == target && re->ir != NULL && re->tag == cpu->ras_epoch, 1)) {
        ir_page_t *pg = (ir_page_t *)((uintptr_t)re->ir & ~(uintptr_t)(POOL_SLOT_BYTES - 1U));
        if (__builtin_expect(atomic_load_explicit(&pg->gen, memory_order_relaxed) == re->gen, 1)) {
            ic->ras_sp = idx;
            ic->cur_page = pg;
            ic->cur_gen = re->gen;
            ic->cur_va = (target - 4ULL) & ~(uint64_t)EMU_PAGE_MASK;
            ic->cur_exec_epoch = cpu->exec_epoch;
            CPU_NEXT(cpu, re->ir, tlb_r, tlb_w);
        }
    }
    CPU_JUMP_PC_NOBUDGET(cpu, target, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_branch_reg(vcpu_t *cpu, const ir_insn_t *ir,
                                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t target = cpu_get_x(cpu, ir->rn);
    if (ir->op == 1U) {
        cpu_ras_push(cpu, ir);
    }
    CPU_JUMP_PC(cpu, target, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ldr_u64(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    uint64_t val = 0;
    if (!cpu_read_64(cpu, ir, 0, tlb_r, va, &val)) {
        return;
    }
    cpu_set_x_fast(cpu, ir->rd, val);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ldr_u32(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    uint32_t val = 0;
    if (!cpu_read_32(cpu, ir, 0, tlb_r, va, &val)) {
        return;
    }
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)val);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ldrsw_u(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    uint32_t val = 0;
    if (!cpu_read_32(cpu, ir, 0, tlb_r, va, &val)) {
        return;
    }
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)(int64_t)(int32_t)val);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ldrh_u(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    uint16_t val = 0;
    if (!cpu_read_16(cpu, ir, 0, tlb_r, va, &val)) {
        return;
    }
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)val);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ldrb_u(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    uint8_t val = 0;
    if (!cpu_read_8(cpu, ir, 0, tlb_r, va, &val)) {
        return;
    }
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)val);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_str_u64(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    if (!cpu_write_64(cpu, ir, 0, tlb_w, va, cpu_get_x(cpu, ir->rd))) {
        return;
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_str_u32(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    if (!cpu_write_32(cpu, ir, 0, tlb_w, va, (uint32_t)cpu_get_x(cpu, ir->rd))) {
        return;
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_strh_u(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    if (!cpu_write_16(cpu, ir, 0, tlb_w, va, (uint16_t)cpu_get_x(cpu, ir->rd))) {
        return;
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_strb_u(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    if (!cpu_write_8(cpu, ir, 0, tlb_w, va, (uint8_t)cpu_get_x(cpu, ir->rd))) {
        return;
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ldp_64(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t base = cpu_get_xsp(cpu, ir->rn);
    uint64_t off = (uint64_t)ir->simm;
    uint64_t va = (ir->flags & IR_FLAG_POST) ? base : (base + off);
    uint64_t v1 = 0, v2 = 0;
    if (!cpu_read_pair_64(cpu, ir, 0, tlb_r, va, &v1, &v2)) {
        return;
    }
    if (ir->flags & (IR_FLAG_PRE | IR_FLAG_POST)) {
        cpu_set_xsp(cpu, ir->rn, base + off);
    }
    cpu_set_x_fast(cpu, ir->rd, v1);
    cpu_set_x_fast(cpu, ir->rm, v2);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_stp_64(vcpu_t *cpu, const ir_insn_t *ir,
                                   softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint64_t base = cpu_get_xsp(cpu, ir->rn);
    uint64_t off = (uint64_t)ir->simm;
    uint64_t va = (ir->flags & IR_FLAG_POST) ? base : (base + off);
    if (!cpu_write_pair_64(cpu, ir, 0, tlb_w, va, cpu_get_x(cpu, ir->rd), cpu_get_x(cpu, ir->rm))) {
        return;
    }
    if (ir->flags & (IR_FLAG_PRE | IR_FLAG_POST)) {
        cpu_set_xsp(cpu, ir->rn, base + off);
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ldst_single(vcpu_t *cpu, const ir_insn_t *ir,
                                        softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool is_simd = (ir->flags & IR_FLAG_SIMD) != 0;
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint32_t size = ir->op & 7U;
    bool is_load = ((ir->op >> 3) & 1U) != 0;
    uint32_t sext_mode = (ir->op >> 4) & 3U;
    bool is_regoff = ((ir->op >> 6) & 1U) != 0;
    uint64_t base = cpu_get_xsp(cpu, ir->rn);
    uint64_t off;
    if (is_regoff) {
        uint32_t opt = (ir->op >> 8) & 7U;
        uint32_t sh = (ir->op >> 11) & 7U;
        off = apply_extend(cpu_get_x(cpu, ir->rm), opt, sh);
    } else {
        off = (uint64_t)ir->simm;
    }
    uint64_t va = (ir->flags & IR_FLAG_POST) ? base : (base + off);

    if (is_load) {
        if (is_simd) {
            __uint128_t v = 0;
            bool ok = false;
            if (size == 0U) { uint8_t b = 0; ok = cpu_read_8(cpu, ir, 0, tlb_r, va, &b); v = b; }
            else if (size == 1U) { uint16_t h = 0; ok = cpu_read_16(cpu, ir, 0, tlb_r, va, &h); v = h; }
            else if (size == 2U) { uint32_t w = 0; ok = cpu_read_32(cpu, ir, 0, tlb_r, va, &w); v = w; }
            else if (size == 3U) { uint64_t d = 0; ok = cpu_read_64(cpu, ir, 0, tlb_r, va, &d); v = d; }
            else { ok = cpu_read_128(cpu, ir, 0, tlb_r, va, &v); }
            if (!ok) return;
            cpu->v[ir->rd] = v;
        } else {
            uint64_t v = 0;
            bool ok = false;
            if (size == 0U) { uint8_t b = 0; ok = cpu_read_8(cpu, ir, 0, tlb_r, va, &b); v = b; }
            else if (size == 1U) { uint16_t h = 0; ok = cpu_read_16(cpu, ir, 0, tlb_r, va, &h); v = h; }
            else if (size == 2U) { uint32_t w = 0; ok = cpu_read_32(cpu, ir, 0, tlb_r, va, &w); v = w; }
            else { ok = cpu_read_64(cpu, ir, 0, tlb_r, va, &v); }
            if (!ok) return;
            if (sext_mode == 1U) v = (uint64_t)cpu_sext(v, (1U << size) * 8U);
            else if (sext_mode == 2U) v = (uint64_t)(uint32_t)cpu_sext(v, (1U << size) * 8U);
            cpu_set_x(cpu, ir->rd, v);
        }
    } else {
        if (is_simd) {
            __uint128_t v = cpu->v[ir->rd];
            bool ok = false;
            if (size == 0U) ok = cpu_write_8(cpu, ir, 0, tlb_w, va, (uint8_t)v);
            else if (size == 1U) ok = cpu_write_16(cpu, ir, 0, tlb_w, va, (uint16_t)v);
            else if (size == 2U) ok = cpu_write_32(cpu, ir, 0, tlb_w, va, (uint32_t)v);
            else if (size == 3U) ok = cpu_write_64(cpu, ir, 0, tlb_w, va, (uint64_t)v);
            else ok = cpu_write_128(cpu, ir, 0, tlb_w, va, v);
            if (!ok) return;
        } else {
            uint64_t v = cpu_get_x(cpu, ir->rd);
            bool ok = false;
            if (size == 0U) ok = cpu_write_8(cpu, ir, 0, tlb_w, va, (uint8_t)v);
            else if (size == 1U) ok = cpu_write_16(cpu, ir, 0, tlb_w, va, (uint16_t)v);
            else if (size == 2U) ok = cpu_write_32(cpu, ir, 0, tlb_w, va, (uint32_t)v);
            else ok = cpu_write_64(cpu, ir, 0, tlb_w, va, v);
            if (!ok) return;
        }
    }

    if (ir->flags & (IR_FLAG_PRE | IR_FLAG_POST)) {
        cpu_set_xsp(cpu, ir->rn, base + off);
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ldst_pair(vcpu_t *cpu, const ir_insn_t *ir,
                                      softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool is_simd = (ir->flags & IR_FLAG_SIMD) != 0;
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    uint32_t size = ir->op & 7U;
    bool is_load = ((ir->op >> 3) & 1U) != 0;
    bool is_signed = ((ir->op >> 4) & 1U) != 0;
    uint32_t step = 1U << size;
    uint64_t base = cpu_get_xsp(cpu, ir->rn);
    uint64_t off = (uint64_t)ir->simm;
    uint64_t va = (ir->flags & IR_FLAG_POST) ? base : (base + off);

    if (is_load) {
        if (is_simd) {
            __uint128_t v1 = 0, v2 = 0;
            bool ok = false;
            if (size == 2U) {
                uint32_t a = 0, b = 0;
                ok = cpu_read_32(cpu, ir, 0, tlb_r, va, &a) && cpu_read_32(cpu, ir, 0, tlb_r, va + step, &b);
                v1 = a; v2 = b;
            } else if (size == 3U) {
                uint64_t a = 0, b = 0;
                ok = cpu_read_64(cpu, ir, 0, tlb_r, va, &a) && cpu_read_64(cpu, ir, 0, tlb_r, va + step, &b);
                v1 = a; v2 = b;
            } else {
                ok = cpu_read_128(cpu, ir, 0, tlb_r, va, &v1) && cpu_read_128(cpu, ir, 0, tlb_r, va + step, &v2);
            }
            if (!ok) return;
            if (ir->flags & (IR_FLAG_PRE | IR_FLAG_POST)) cpu_set_xsp(cpu, ir->rn, base + off);
            cpu->v[ir->rd] = v1;
            cpu->v[ir->rm] = v2;
        } else {
            uint64_t v1 = 0, v2 = 0;
            bool ok = false;
            if (size == 2U) {
                uint32_t a = 0, b = 0;
                ok = cpu_read_32(cpu, ir, 0, tlb_r, va, &a) && cpu_read_32(cpu, ir, 0, tlb_r, va + step, &b);
                v1 = is_signed ? (uint64_t)(int64_t)(int32_t)a : (uint64_t)a;
                v2 = is_signed ? (uint64_t)(int64_t)(int32_t)b : (uint64_t)b;
            } else {
                ok = cpu_read_pair_64(cpu, ir, 0, tlb_r, va, &v1, &v2);
            }
            if (!ok) return;
            if (ir->flags & (IR_FLAG_PRE | IR_FLAG_POST)) cpu_set_xsp(cpu, ir->rn, base + off);
            cpu_set_x(cpu, ir->rd, v1);
            cpu_set_x(cpu, ir->rm, v2);
        }
    } else {
        bool ok = false;
        if (is_simd) {
            if (size == 2U) {
                ok = cpu_write_32(cpu, ir, 0, tlb_w, va, (uint32_t)cpu->v[ir->rd]) &&
                     cpu_write_32(cpu, ir, 0, tlb_w, va + step, (uint32_t)cpu->v[ir->rm]);
            } else if (size == 3U) {
                ok = cpu_write_64(cpu, ir, 0, tlb_w, va, (uint64_t)cpu->v[ir->rd]) &&
                     cpu_write_64(cpu, ir, 0, tlb_w, va + step, (uint64_t)cpu->v[ir->rm]);
            } else {
                ok = cpu_write_128(cpu, ir, 0, tlb_w, va, cpu->v[ir->rd]) &&
                     cpu_write_128(cpu, ir, 0, tlb_w, va + step, cpu->v[ir->rm]);
            }
        } else {
            if (size == 2U) {
                ok = cpu_write_32(cpu, ir, 0, tlb_w, va, (uint32_t)cpu_get_x(cpu, ir->rd)) &&
                     cpu_write_32(cpu, ir, 0, tlb_w, va + step, (uint32_t)cpu_get_x(cpu, ir->rm));
            } else {
                ok = cpu_write_pair_64(cpu, ir, 0, tlb_w, va, cpu_get_x(cpu, ir->rd), cpu_get_x(cpu, ir->rm));
            }
        }
        if (!ok) return;
        if (ir->flags & (IR_FLAG_PRE | IR_FLAG_POST)) cpu_set_xsp(cpu, ir->rn, base + off);
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_ldr_lit(vcpu_t *cpu, const ir_insn_t *ir,
                                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool is_simd = (ir->flags & IR_FLAG_SIMD) != 0;
    uint64_t va = cpu_page_va(cpu) + (uint64_t)ir->simm;
    if (is_simd) {
        __uint128_t v = 0;
        bool ok = false;
        if (ir->op == 0U) { uint32_t w = 0; ok = cpu_read_32(cpu, ir, 0, tlb_r, va, &w); v = w; }
        else if (ir->op == 1U) { uint64_t d = 0; ok = cpu_read_64(cpu, ir, 0, tlb_r, va, &d); v = d; }
        else { ok = cpu_read_128(cpu, ir, 0, tlb_r, va, &v); }
        if (!ok) return;
        cpu->v[ir->rd] = v;
    } else {
        uint64_t v = 0;
        bool ok = false;
        if (ir->op == 0U) { uint32_t w = 0; ok = cpu_read_32(cpu, ir, 0, tlb_r, va, &w); v = w; }
        else if (ir->op == 1U) { ok = cpu_read_64(cpu, ir, 0, tlb_r, va, &v); }
        else { uint32_t w = 0; ok = cpu_read_32(cpu, ir, 0, tlb_r, va, &w); v = (uint64_t)(int64_t)(int32_t)w; }
        if (!ok) return;
        cpu_set_x(cpu, ir->rd, v);
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_fused_subs_imm_bcond(vcpu_t *cpu, const ir_insn_t *ir,
                                                 softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t res = (ir->flags & IR_FLAG_WIDE)
                       ? cpu_subs64(cpu_get_xsp(cpu, ir->rn), ir->target_or_imm, &cpu->nzcv)
                       : cpu_subs32((uint32_t)cpu_get_xsp(cpu, ir->rn), (uint32_t)ir->target_or_imm, &cpu->nzcv);
    cpu_set_x_fast(cpu, ir->rd, res);
    const ir_insn_t *br = ir + 1;
    if (cpu_cond_holds(cpu->nzcv, br->op)) {
        CPU_BRANCH(cpu, br, tlb_r, tlb_w);
    }
    CPU_NEXT(cpu, ir + 2, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_fused_subs_reg_bcond(vcpu_t *cpu, const ir_insn_t *ir,
                                                 softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    bool wide = (ir->flags & IR_FLAG_WIDE) != 0;
    uint32_t sh_type = (ir->op >> 8) & 3U;
    uint32_t sh_amt = ir->op & 0x3FU;
    uint64_t a = cpu_get_x(cpu, ir->rn);
    uint64_t b = apply_shift(cpu_get_x(cpu, ir->rm), sh_type, sh_amt, wide);
    uint64_t res = wide ? cpu_subs64(a, b, &cpu->nzcv) : cpu_subs32((uint32_t)a, (uint32_t)b, &cpu->nzcv);
    cpu_set_x(cpu, ir->rd, res);
    const ir_insn_t *br = ir + 1;
    if (cpu_cond_holds(cpu->nzcv, br->op)) {
        CPU_BRANCH(cpu, br, tlb_r, tlb_w);
    }
    CPU_NEXT(cpu, ir + 2, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_fused_subs_reg0_bcond(vcpu_t *cpu, const ir_insn_t *ir,
                                                  softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint64_t a = cpu_get_x(cpu, ir->rn);
    uint64_t b = cpu_get_x(cpu, ir->rm);
    uint64_t res = (ir->flags & IR_FLAG_WIDE)
                       ? cpu_subs64(a, b, &cpu->nzcv)
                       : cpu_subs32((uint32_t)a, (uint32_t)b, &cpu->nzcv);
    cpu_set_x_fast(cpu, ir->rd, res);
    const ir_insn_t *br = ir + 1;
    if (cpu_cond_holds(cpu->nzcv, br->op)) {
        CPU_BRANCH(cpu, br, tlb_r, tlb_w);
    }
    CPU_NEXT(cpu, ir + 2, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_fused_adrp_add(vcpu_t *cpu, const ir_insn_t *ir,
                                           softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    const ir_insn_t *second = ir + 1;
    uint64_t page = cpu_page_va(cpu) + (uint64_t)ir->simm;
    cpu_set_x_fast(cpu, ir->rd, page);
    cpu_set_xsp(cpu, second->rd, page + second->target_or_imm);
    CPU_NEXT(cpu, ir + 2, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_fused_adrp_ldr64(vcpu_t *cpu, const ir_insn_t *ir,
                                             softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    const ir_insn_t *second = ir + 1;
    uint64_t page = cpu_page_va(cpu) + (uint64_t)ir->simm;
    cpu_set_x_fast(cpu, ir->rd, page);
    uint64_t val = 0;
    if (!cpu_read_64(cpu, ir, 4U, tlb_r, page + second->target_or_imm, &val)) {
        return;
    }
    cpu_set_x_fast(cpu, second->rd, val);
    CPU_NEXT(cpu, ir + 2, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_fused_adrp_ldr32(vcpu_t *cpu, const ir_insn_t *ir,
                                             softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    const ir_insn_t *second = ir + 1;
    uint64_t page = cpu_page_va(cpu) + (uint64_t)ir->simm;
    cpu_set_x_fast(cpu, ir->rd, page);
    uint32_t val = 0;
    if (!cpu_read_32(cpu, ir, 4U, tlb_r, page + second->target_or_imm, &val)) {
        return;
    }
    cpu_set_x_fast(cpu, second->rd, (uint64_t)val);
    CPU_NEXT(cpu, ir + 2, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_fused_ldr64_add64(vcpu_t *cpu, const ir_insn_t *ir,
                                              softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    const ir_insn_t *second = ir + 1;
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    uint64_t val = 0;
    if (!cpu_read_64(cpu, ir, 0, tlb_r, va, &val)) {
        return;
    }
    cpu_set_x_fast(cpu, ir->rd, val);
    cpu_set_x_fast(cpu, second->rd, cpu_get_x(cpu, second->rn) + cpu_get_x(cpu, second->rm));
    CPU_NEXT(cpu, ir + 2, tlb_r, tlb_w);
}

static CPU_NOINLINE void op_fused_ldr32_add32(vcpu_t *cpu, const ir_insn_t *ir,
                                              softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (!cpu_check_sp_align(cpu, ir->rn, cpu_ir_pc(cpu, ir))) {
        return;
    }
    const ir_insn_t *second = ir + 1;
    uint64_t va = cpu_get_xsp(cpu, ir->rn) + ir->target_or_imm;
    uint32_t val = 0;
    if (!cpu_read_32(cpu, ir, 0, tlb_r, va, &val)) {
        return;
    }
    cpu_set_x_fast(cpu, ir->rd, (uint64_t)val);
    cpu_set_x_fast(cpu, second->rd, (uint64_t)((uint32_t)cpu_get_x(cpu, second->rn) + (uint32_t)cpu_get_x(cpu, second->rm)));
    CPU_NEXT(cpu, ir + 2, tlb_r, tlb_w);
}

static void predecode_ldst_common(uint32_t word, ir_insn_t *out, uint32_t mode) {
    uint32_t size = (word >> 30) & 3U;
    bool is_simd = ((word >> 26) & 1U) != 0;
    uint32_t opc = (word >> 22) & 3U;
    uint32_t rn = (word >> 5) & 31U;
    uint32_t rt = word & 31U;

    if (!is_simd && size == 3U && opc == 2U && (mode == 0U || mode == 1U || mode == 4U)) {
        out->handler = op_nop;
        return;
    }

    uint32_t scale = size;
    bool is_load = false;
    uint32_t sext_mode = 0U;
    if (is_simd) {
        scale = size + (((opc >> 1) & 1U) ? 4U : 0U);
        is_load = (opc & 1U) != 0;
    } else {
        if (opc == 0U) {
            is_load = false;
        } else if (opc == 1U) {
            is_load = true;
        } else if (opc == 2U) {
            is_load = true;
            sext_mode = 1U;
        } else {
            is_load = true;
            sext_mode = 2U;
        }
    }

    out->rd = (uint8_t)rt;
    out->rn = (uint8_t)rn;
    out->flags = is_simd ? IR_FLAG_SIMD : IR_FLAG_NONE;
    out->op = (uint16_t)(scale | (is_load ? 8U : 0U) | (sext_mode << 4));

    if (mode == 0U || mode == 1U) {
        out->target_or_imm = (mode == 0U)
                                 ? ((uint64_t)((word >> 10) & 0xFFFU) << scale)
                                 : (uint64_t)cpu_sext((word >> 12) & 0x1FFU, 9);
        if (!is_simd) {
            if (sext_mode == 0U) {
                if (scale == 3U) {
                    if (is_load) { out->rd = map_rd_zr(rt); out->handler = op_ldr_u64; }
                    else { out->handler = op_str_u64; }
                    return;
                }
                if (scale == 2U) {
                    if (is_load) { out->rd = map_rd_zr(rt); out->handler = op_ldr_u32; }
                    else { out->handler = op_str_u32; }
                    return;
                }
                if (scale == 1U) {
                    if (is_load) { out->rd = map_rd_zr(rt); out->handler = op_ldrh_u; }
                    else { out->handler = op_strh_u; }
                    return;
                }
                if (is_load) { out->rd = map_rd_zr(rt); out->handler = op_ldrb_u; }
                else { out->handler = op_strb_u; }
                return;
            } else if (is_load && sext_mode == 1U && scale == 2U) {
                out->rd = map_rd_zr(rt);
                out->handler = op_ldrsw_u;
                return;
            }
        }
        out->handler = op_ldst_single;
    } else if (mode == 2U) {
        out->simm = cpu_sext((word >> 12) & 0x1FFU, 9);
        out->flags |= IR_FLAG_POST;
        out->handler = op_ldst_single;
    } else if (mode == 3U) {
        out->simm = cpu_sext((word >> 12) & 0x1FFU, 9);
        out->flags |= IR_FLAG_PRE;
        out->handler = op_ldst_single;
    } else {
        uint32_t opt = (word >> 13) & 7U;
        uint32_t s_bit = (word >> 12) & 1U;
        if ((opt & 2U) == 0U) {
            out->handler = op_undef;
            return;
        }
        out->rm = (uint8_t)((word >> 16) & 31U);
        uint32_t sh = s_bit ? scale : 0U;
        out->op |= (uint16_t)((1U << 6) | (opt << 8) | (sh << 11));
        out->handler = op_ldst_single;
    }
}

static void predecode_pair(uint32_t word, ir_insn_t *out, uint8_t wb_flag) {
    uint32_t opc = (word >> 30) & 3U;
    bool is_simd = ((word >> 26) & 1U) != 0;
    bool is_load = ((word >> 22) & 1U) != 0;
    uint32_t scale = is_simd ? (2U + opc) : (2U + (opc >> 1));
    bool is_signed = (!is_simd && opc == 1U);
    int64_t imm7 = cpu_sext((word >> 15) & 0x7FU, 7) << scale;
    uint32_t rt1 = word & 31U;
    uint32_t rn = (word >> 5) & 31U;
    uint32_t rt2 = (word >> 10) & 31U;
    out->simm = imm7;
    out->rn = (uint8_t)rn;
    if (!is_simd && scale == 3U) {
        out->flags = wb_flag;
        if (is_load) {
            out->handler = op_ldp_64;
            out->rd = map_rd_zr(rt1);
            out->rm = map_rd_zr(rt2);
        } else {
            out->handler = op_stp_64;
            out->rd = (uint8_t)rt1;
            out->rm = (uint8_t)rt2;
        }
        return;
    }
    out->handler = op_ldst_pair;
    out->rd = (uint8_t)rt1;
    out->rm = (uint8_t)rt2;
    out->flags = (uint8_t)((is_simd ? IR_FLAG_SIMD : 0U) | wb_flag);
    out->op = (uint16_t)(scale | (is_load ? 8U : 0U) | (is_signed ? 16U : 0U));
}

static bool predecode_unsupported(uint32_t word);
static bool predecode_native(uint32_t word, ir_insn_t *out);

CPU_ALWAYS_INLINE void predecode_mark(uint32_t *targets, uint32_t idx) {
    targets[idx >> 5] |= 1U << (idx & 31U);
}

CPU_ALWAYS_INLINE bool predecode_marked(const uint32_t *targets, uint32_t idx) {
    return (targets[idx >> 5] & (1U << (idx & 31U))) != 0;
}

static void predecode_branch(ir_insn_t *out, ir_page_t *pg, uint32_t idx, int64_t off, uint32_t *targets) {
    int64_t rel = (int64_t)idx * 4 + off;
    if (rel >= 0 && rel < EMU_PAGE_SIZE) {
        uint32_t tidx = (uint32_t)rel >> 2;
        out->target_ir = &pg->insns[tidx];
        out->flags |= IR_FLAG_INPAGE;
        predecode_mark(targets, tidx);
    } else {
        out->simm = rel;
    }
}

static void predecode_insn(uint32_t word, ir_page_t *pg, uint32_t idx, uint32_t *targets) {
    ir_insn_t *out = &pg->insns[idx];
    memset(out, 0, sizeof(*out));
    a64_dec_op_t dec = a64_decode_word(word);

    uint32_t rd = word & 31U;
    uint32_t rn = (word >> 5) & 31U;
    uint32_t rm = (word >> 16) & 31U;
    uint32_t ra = (word >> 10) & 31U;
    bool sf = (word >> 31) != 0;

    if (predecode_unsupported(word)) {
        out->handler = op_undef;
        return;
    }

    switch (dec) {
    case A64_DEC_UNDEF:
    case A64_DEC_PERM_UNDEF_UDF:
    case A64_DEC_EXCEPTION_DCPS1:
    case A64_DEC_EXCEPTION_DCPS2:
    case A64_DEC_EXCEPTION_DCPS3:
    case A64_DEC_BRANCH_REG_DRPS:
    case A64_DEC_SYSTEMINSTRS_SYSL:
    case A64_DEC_EXCEPTION_HVC:
    case A64_DEC_EXCEPTION_SMC:
    case A64_DEC_EXCEPTION_HLT:
    case A64_DEC_BRANCH_REG_ERET:
        out->handler = op_undef;
        return;

    case A64_DEC_HINT_NOP:
    case A64_DEC_BARRIERS_SB:
        out->handler = op_nop;
        return;
    case A64_DEC_HINTS_WFI:
        out->handler = cpu_op_wfi;
        return;
    case A64_DEC_HINTS_WFE:
        out->handler = cpu_op_wfe;
        return;
    case A64_DEC_HINTS_SEV:
        out->handler = cpu_op_sev;
        return;
    case A64_DEC_HINTS_SEVL:
        out->handler = cpu_op_sevl;
        return;
    case A64_DEC_BARRIERS_DMB:
    case A64_DEC_BARRIERS_DSB:
    case A64_DEC_BARRIERS_ISB:
        out->handler = cpu_op_barrier;
        return;
    case A64_DEC_BARRIERS_CLREX:
        out->handler = cpu_op_clrex;
        return;

    case A64_DEC_EXCEPTION_SVC:
        out->handler = cpu_op_svc;
        out->target_or_imm = (word >> 5) & 0xFFFFU;
        return;
    case A64_DEC_EXCEPTION_BRK:
        out->handler = cpu_op_brk;
        out->target_or_imm = (word >> 5) & 0xFFFFU;
        return;

    case A64_DEC_SYSTEMMOVE_MRS:
        out->handler = cpu_op_sysreg_mrs;
        out->target_or_imm = word;
        return;
    case A64_DEC_SYSTEMMOVE_MSR:
        out->handler = cpu_op_sysreg_msr;
        out->target_or_imm = word;
        return;
    case A64_DEC_PSTATE_MSR:
        out->handler = cpu_op_pstate_msr;
        out->target_or_imm = word;
        return;
    case A64_DEC_PSTATE_CFINV:
    case A64_DEC_PSTATE_XAFLAG:
    case A64_DEC_PSTATE_AXFLAG:
    case A64_DEC_RMIF_RMIF:
    case A64_DEC_SETF_SETF8:
    case A64_DEC_SETF_SETF16:
        out->handler = op_flagm;
        out->target_or_imm = word;
        return;
    case A64_DEC_DP_1SRC_ABS:
    case A64_DEC_DP_1SRC_CNT:
    case A64_DEC_DP_1SRC_CTZ:
    case A64_DEC_DP_2SRC_SMAX:
    case A64_DEC_DP_2SRC_SMIN:
    case A64_DEC_DP_2SRC_UMAX:
    case A64_DEC_DP_2SRC_UMIN:
    case A64_DEC_MINMAX_IMM_SMAX:
    case A64_DEC_MINMAX_IMM_SMIN:
    case A64_DEC_MINMAX_IMM_UMAX:
    case A64_DEC_MINMAX_IMM_UMIN:
        out->handler = (cpu_host_features() & CPU_HOST_FEAT_CSSC) ? op_cssc : op_undef;
        out->target_or_imm = word;
        return;
    case A64_DEC_SYSTEMINSTRS_SYS:
        out->handler = cpu_op_sys_insn;
        out->target_or_imm = word;
        return;

    case A64_DEC_ADDSUB_IMM_ADD:
    case A64_DEC_ADDSUB_IMM_ADDS:
    case A64_DEC_ADDSUB_IMM_SUB:
    case A64_DEC_ADDSUB_IMM_SUBS: {
        uint64_t imm = (uint64_t)((word >> 10) & 0xFFFU) << (((word >> 22) & 1U) ? 12U : 0U);
        out->rn = (uint8_t)rn;
        out->target_or_imm = imm;
        out->flags = sf ? IR_FLAG_WIDE : IR_FLAG_NONE;
        if (dec == A64_DEC_ADDSUB_IMM_ADD) {
            out->rd = (uint8_t)rd;
            out->handler = sf ? op_add_imm64 : op_add_imm32;
        } else if (dec == A64_DEC_ADDSUB_IMM_SUB) {
            out->rd = (uint8_t)rd;
            out->handler = sf ? op_sub_imm64 : op_sub_imm32;
        } else if (dec == A64_DEC_ADDSUB_IMM_ADDS) {
            out->rd = map_rd_zr(rd);
            out->handler = sf ? op_adds_imm64 : op_adds_imm32;
        } else {
            out->rd = map_rd_zr(rd);
            out->handler = sf ? op_subs_imm64 : op_subs_imm32;
        }
        return;
    }

    case A64_DEC_ADDSUB_SHIFT_ADD:
    case A64_DEC_ADDSUB_SHIFT_ADDS:
    case A64_DEC_ADDSUB_SHIFT_SUB:
    case A64_DEC_ADDSUB_SHIFT_SUBS: {
        uint32_t sh_type = (word >> 22) & 3U;
        uint32_t sh_amt = (word >> 10) & 0x3FU;
        if (sh_type == 3U || (!sf && sh_amt >= 32U)) {
            out->handler = op_undef;
            return;
        }
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        out->op = (uint16_t)((sh_type << 8) | sh_amt);
        out->flags = (uint8_t)((sf ? IR_FLAG_WIDE : 0U) |
                               ((dec == A64_DEC_ADDSUB_SHIFT_SUB || dec == A64_DEC_ADDSUB_SHIFT_SUBS) ? IR_FLAG_SUB : 0U) |
                               ((dec == A64_DEC_ADDSUB_SHIFT_ADDS || dec == A64_DEC_ADDSUB_SHIFT_SUBS) ? IR_FLAG_SETFLAGS : 0U));
        if (sh_amt == 0U && dec == A64_DEC_ADDSUB_SHIFT_ADD) {
            out->rd = map_rd_zr(rd);
            out->handler = sf ? op_add_reg64 : op_add_reg32;
        } else if (sh_amt == 0U && dec == A64_DEC_ADDSUB_SHIFT_SUB) {
            out->rd = map_rd_zr(rd);
            out->handler = sf ? op_sub_reg64 : op_sub_reg32;
        } else if (sh_amt == 0U && dec == A64_DEC_ADDSUB_SHIFT_SUBS) {
            out->rd = map_rd_zr(rd);
            out->handler = sf ? op_subs_reg64 : op_subs_reg32;
        } else {
            out->rd = (uint8_t)rd;
            out->handler = op_addsub_shift;
        }
        return;
    }

    case A64_DEC_ADDSUB_EXT_ADD:
    case A64_DEC_ADDSUB_EXT_ADDS:
    case A64_DEC_ADDSUB_EXT_SUB:
    case A64_DEC_ADDSUB_EXT_SUBS: {
        uint32_t opt = (word >> 13) & 7U;
        uint32_t imm3 = (word >> 10) & 7U;
        if (imm3 > 4U) {
            out->handler = op_undef;
            return;
        }
        out->handler = op_addsub_ext;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        out->op = (uint16_t)((opt << 8) | imm3);
        out->flags = (uint8_t)((sf ? IR_FLAG_WIDE : 0U) |
                               ((dec == A64_DEC_ADDSUB_EXT_SUB || dec == A64_DEC_ADDSUB_EXT_SUBS) ? IR_FLAG_SUB : 0U) |
                               ((dec == A64_DEC_ADDSUB_EXT_ADDS || dec == A64_DEC_ADDSUB_EXT_SUBS) ? IR_FLAG_SETFLAGS : 0U));
        return;
    }

    case A64_DEC_ADDSUB_CARRY_ADC:
    case A64_DEC_ADDSUB_CARRY_ADCS:
    case A64_DEC_ADDSUB_CARRY_SBC:
    case A64_DEC_ADDSUB_CARRY_SBCS:
        out->handler = op_addsub_carry;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        out->flags = (uint8_t)((sf ? IR_FLAG_WIDE : 0U) |
                               ((dec == A64_DEC_ADDSUB_CARRY_SBC || dec == A64_DEC_ADDSUB_CARRY_SBCS) ? IR_FLAG_SUB : 0U) |
                               ((dec == A64_DEC_ADDSUB_CARRY_ADCS || dec == A64_DEC_ADDSUB_CARRY_SBCS) ? IR_FLAG_SETFLAGS : 0U));
        return;

    case A64_DEC_LOG_IMM_AND:
    case A64_DEC_LOG_IMM_ORR:
    case A64_DEC_LOG_IMM_EOR:
    case A64_DEC_LOG_IMM_ANDS: {
        uint32_t n = (word >> 22) & 1U;
        uint32_t immr = (word >> 16) & 0x3FU;
        uint32_t imms = (word >> 10) & 0x3FU;
        uint64_t imm = 0;
        if ((!sf && n != 0U) || !vcpu_decode_bitmask(n, imms, immr, sf, true, &imm, nullptr)) {
            out->handler = op_undef;
            return;
        }
        out->handler = op_log_imm;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->target_or_imm = imm;
        out->flags = sf ? IR_FLAG_WIDE : IR_FLAG_NONE;
        out->op = (uint16_t)((word >> 29) & 3U);
        return;
    }

    case A64_DEC_LOG_SHIFT_AND:
    case A64_DEC_LOG_SHIFT_BIC:
    case A64_DEC_LOG_SHIFT_ORR:
    case A64_DEC_LOG_SHIFT_ORN:
    case A64_DEC_LOG_SHIFT_EOR:
    case A64_DEC_LOG_SHIFT_EON:
    case A64_DEC_LOG_SHIFT_ANDS:
    case A64_DEC_LOG_SHIFT_BICS: {
        uint32_t sh_type = (word >> 22) & 3U;
        uint32_t sh_amt = (word >> 10) & 0x3FU;
        bool inv = ((word >> 21) & 1U) != 0;
        uint32_t opc = (word >> 29) & 3U;
        if (!sf && sh_amt >= 32U) {
            out->handler = op_undef;
            return;
        }
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        if (!inv && sh_amt == 0U) {
            out->rd = map_rd_zr(rd);
            if (opc == 1U && rn == 31U) {
                out->handler = sf ? op_mov_reg64 : op_mov_reg32;
                return;
            }
            if (opc == 0U) { out->handler = sf ? op_and_reg64 : op_and_reg32; return; }
            if (opc == 1U) { out->handler = sf ? op_orr_reg64 : op_orr_reg32; return; }
            if (opc == 2U) { out->handler = sf ? op_eor_reg64 : op_eor_reg32; return; }
            out->handler = sf ? op_ands_reg64 : op_ands_reg32;
            return;
        }
        out->rd = (uint8_t)rd;
        out->handler = op_log_shift;
        out->flags = (uint8_t)((sf ? IR_FLAG_WIDE : 0U) | (inv ? IR_FLAG_INV : 0U));
        out->op = (uint16_t)((opc << 10) | (sh_type << 8) | sh_amt);
        return;
    }

    case A64_DEC_MOVEWIDE_MOVZ:
    case A64_DEC_MOVEWIDE_MOVN:
    case A64_DEC_MOVEWIDE_MOVK: {
        uint32_t hw = (word >> 21) & 3U;
        uint64_t imm16 = (word >> 5) & 0xFFFFU;
        if (!sf && hw >= 2U) {
            out->handler = op_undef;
            return;
        }
        out->flags = sf ? IR_FLAG_WIDE : IR_FLAG_NONE;
        if (dec == A64_DEC_MOVEWIDE_MOVK) {
            out->rd = (uint8_t)rd;
            out->handler = op_movk;
            out->target_or_imm = imm16;
            out->op = (uint16_t)(hw * 16U);
        } else {
            uint64_t v = imm16 << (hw * 16U);
            if (dec == A64_DEC_MOVEWIDE_MOVN) {
                v = sf ? ~v : (uint64_t)(uint32_t)~v;
            }
            out->rd = map_rd_zr(rd);
            out->handler = op_mov_imm;
            out->target_or_imm = v;
        }
        return;
    }

    case A64_DEC_BITFIELD_SBFM:
    case A64_DEC_BITFIELD_BFM:
    case A64_DEC_BITFIELD_UBFM: {
        uint32_t n = (word >> 22) & 1U;
        uint32_t immr = (word >> 16) & 0x3FU;
        uint32_t imms = (word >> 10) & 0x3FU;
        if (n != (sf ? 1U : 0U) || (!sf && (immr >= 32U || imms >= 32U))) {
            out->handler = op_undef;
            return;
        }
        uint32_t bits = sf ? 64U : 32U;
        out->rn = (uint8_t)rn;
        out->flags = sf ? IR_FLAG_WIDE : IR_FLAG_NONE;
        if (dec == A64_DEC_BITFIELD_UBFM) {
            if (imms == bits - 1U) {
                out->rd = map_rd_zr(rd);
                out->op = (uint16_t)immr;
                out->handler = sf ? op_lsr_imm64 : op_lsr_imm32;
                return;
            }
            if (imms + 1U == immr) {
                out->rd = map_rd_zr(rd);
                out->op = (uint16_t)(bits - immr);
                out->handler = sf ? op_lsl_imm64 : op_lsl_imm32;
                return;
            }
            if (imms >= immr) {
                uint32_t width = imms - immr + 1U;
                out->rd = map_rd_zr(rd);
                out->op = (uint16_t)immr;
                out->target_or_imm = (width == 64U) ? UINT64_MAX : ((1ULL << width) - 1ULL);
                out->handler = sf ? op_ubfx64 : op_ubfx32;
                return;
            }
        } else if (dec == A64_DEC_BITFIELD_SBFM) {
            if (imms == bits - 1U) {
                out->rd = map_rd_zr(rd);
                out->op = (uint16_t)immr;
                out->handler = sf ? op_asr_imm64 : op_asr_imm32;
                return;
            }
            if (imms >= immr) {
                uint32_t width = imms - immr + 1U;
                uint32_t lsh = (bits - 1U) - imms;
                uint32_t rsh = bits - width;
                out->rd = map_rd_zr(rd);
                out->op = (uint16_t)((lsh << 8) | rsh);
                out->handler = sf ? op_sbfx64 : op_sbfx32;
                return;
            }
        }
        uint32_t opc = (word >> 29) & 3U;
        out->handler = op_bitfield;
        out->rd = (uint8_t)rd;
        out->op = (uint16_t)((opc << 12) | (immr << 6) | imms);
        return;
    }

    case A64_DEC_EXTRACT_EXTR: {
        uint32_t n = (word >> 22) & 1U;
        uint32_t imms = (word >> 10) & 0x3FU;
        if (n != (sf ? 1U : 0U) || (!sf && imms >= 32U)) {
            out->handler = op_undef;
            return;
        }
        out->handler = op_extr;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        out->flags = sf ? IR_FLAG_WIDE : IR_FLAG_NONE;
        out->op = (uint16_t)imms;
        return;
    }

    case A64_DEC_PCRELADDR_ADR:
    case A64_DEC_PCRELADDR_ADRP: {
        uint64_t imm21 = (((word >> 5) & 0x7FFFFULL) << 2) | ((word >> 29) & 3ULL);
        int64_t simm = cpu_sext(imm21, 21);
        out->handler = op_adr;
        out->rd = map_rd_zr(rd);
        out->flags = (dec == A64_DEC_PCRELADDR_ADRP) ? IR_FLAG_WIDE : IR_FLAG_NONE;
        out->simm = (dec == A64_DEC_PCRELADDR_ADRP) ? (int64_t)((uint64_t)simm << 12) : (int64_t)idx * 4 + simm;
        return;
    }

    case A64_DEC_CONDCMP_REG_CCMN:
    case A64_DEC_CONDCMP_REG_CCMP:
    case A64_DEC_CONDCMP_IMM_CCMN:
    case A64_DEC_CONDCMP_IMM_CCMP: {
        bool is_sub = (dec == A64_DEC_CONDCMP_REG_CCMP || dec == A64_DEC_CONDCMP_IMM_CCMP);
        bool is_imm = (dec == A64_DEC_CONDCMP_IMM_CCMN || dec == A64_DEC_CONDCMP_IMM_CCMP);
        out->handler = op_condcmp;
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        out->target_or_imm = rm;
        out->flags = (uint8_t)((sf ? IR_FLAG_WIDE : 0U) | (is_sub ? IR_FLAG_SUB : 0U) | (is_imm ? IR_FLAG_INV : 0U));
        out->op = (uint16_t)(((word >> 12) & 15U) | ((word & 15U) << 4));
        return;
    }

    case A64_DEC_CONDSEL_CSEL:
    case A64_DEC_CONDSEL_CSINC:
    case A64_DEC_CONDSEL_CSINV:
    case A64_DEC_CONDSEL_CSNEG: {
        uint32_t kind = (((word >> 30) & 1U) << 1) | ((word >> 10) & 1U);
        out->handler = op_condsel;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        out->flags = sf ? IR_FLAG_WIDE : IR_FLAG_NONE;
        out->op = (uint16_t)(((word >> 12) & 15U) | (kind << 4));
        return;
    }

    case A64_DEC_DP_1SRC_RBIT:
    case A64_DEC_DP_1SRC_REV16:
    case A64_DEC_DP_1SRC_REV32:
    case A64_DEC_DP_1SRC_REV:
    case A64_DEC_DP_1SRC_CLZ:
    case A64_DEC_DP_1SRC_CLS:
        out->handler = op_dp_1src;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->flags = sf ? IR_FLAG_WIDE : IR_FLAG_NONE;
        out->op = (uint16_t)((word >> 10) & 7U);
        return;

    case A64_DEC_DP_2SRC_UDIV:
    case A64_DEC_DP_2SRC_SDIV:
    case A64_DEC_DP_2SRC_LSLV:
    case A64_DEC_DP_2SRC_LSRV:
    case A64_DEC_DP_2SRC_ASRV:
    case A64_DEC_DP_2SRC_RORV: {
        uint32_t sub = 0;
        if (dec == A64_DEC_DP_2SRC_UDIV) sub = 0U;
        else if (dec == A64_DEC_DP_2SRC_SDIV) sub = 1U;
        else if (dec == A64_DEC_DP_2SRC_LSLV) sub = 2U;
        else if (dec == A64_DEC_DP_2SRC_LSRV) sub = 3U;
        else if (dec == A64_DEC_DP_2SRC_ASRV) sub = 4U;
        else sub = 5U;
        out->handler = op_dp_2src;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        out->flags = sf ? IR_FLAG_WIDE : IR_FLAG_NONE;
        out->op = (uint16_t)sub;
        return;
    }

    case A64_DEC_DP_2SRC_CRC32B:  out->handler = cpu_op_crc32; out->rd = (uint8_t)rd; out->rn = (uint8_t)rn; out->rm = (uint8_t)rm; out->op = SUBOP_CRC32B; return;
    case A64_DEC_DP_2SRC_CRC32H:  out->handler = cpu_op_crc32; out->rd = (uint8_t)rd; out->rn = (uint8_t)rn; out->rm = (uint8_t)rm; out->op = SUBOP_CRC32H; return;
    case A64_DEC_DP_2SRC_CRC32W:  out->handler = cpu_op_crc32; out->rd = (uint8_t)rd; out->rn = (uint8_t)rn; out->rm = (uint8_t)rm; out->op = SUBOP_CRC32W; return;
    case A64_DEC_DP_2SRC_CRC32X:  out->handler = cpu_op_crc32; out->rd = (uint8_t)rd; out->rn = (uint8_t)rn; out->rm = (uint8_t)rm; out->op = SUBOP_CRC32X; return;
    case A64_DEC_DP_2SRC_CRC32CB: out->handler = cpu_op_crc32; out->rd = (uint8_t)rd; out->rn = (uint8_t)rn; out->rm = (uint8_t)rm; out->op = SUBOP_CRC32CB; return;
    case A64_DEC_DP_2SRC_CRC32CH: out->handler = cpu_op_crc32; out->rd = (uint8_t)rd; out->rn = (uint8_t)rn; out->rm = (uint8_t)rm; out->op = SUBOP_CRC32CH; return;
    case A64_DEC_DP_2SRC_CRC32CW: out->handler = cpu_op_crc32; out->rd = (uint8_t)rd; out->rn = (uint8_t)rn; out->rm = (uint8_t)rm; out->op = SUBOP_CRC32CW; return;
    case A64_DEC_DP_2SRC_CRC32CX: out->handler = cpu_op_crc32; out->rd = (uint8_t)rd; out->rn = (uint8_t)rn; out->rm = (uint8_t)rm; out->op = SUBOP_CRC32CX; return;

    case A64_DEC_DP_3SRC_MADD:
    case A64_DEC_DP_3SRC_MSUB:
    case A64_DEC_DP_3SRC_SMADDL:
    case A64_DEC_DP_3SRC_SMSUBL:
    case A64_DEC_DP_3SRC_UMADDL:
    case A64_DEC_DP_3SRC_UMSUBL:
    case A64_DEC_DP_3SRC_SMULH:
    case A64_DEC_DP_3SRC_UMULH: {
        uint16_t sub = 0;
        if (dec == A64_DEC_DP_3SRC_MADD) sub = sf ? 2U : 0U;
        else if (dec == A64_DEC_DP_3SRC_MSUB) sub = sf ? 3U : 1U;
        else if (dec == A64_DEC_DP_3SRC_SMADDL) sub = 4U;
        else if (dec == A64_DEC_DP_3SRC_SMSUBL) sub = 5U;
        else if (dec == A64_DEC_DP_3SRC_UMADDL) sub = 6U;
        else if (dec == A64_DEC_DP_3SRC_UMSUBL) sub = 7U;
        else if (dec == A64_DEC_DP_3SRC_SMULH) sub = 8U;
        else sub = 9U;
        out->handler = op_dp_3src;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        out->ra = (uint8_t)ra;
        out->op = sub;
        return;
    }

    case A64_DEC_BRANCH_IMM_B:
    case A64_DEC_BRANCH_IMM_BL:
        out->handler = (dec == A64_DEC_BRANCH_IMM_BL) ? op_bl : op_b;
        predecode_branch(out, pg, idx, cpu_sext(word & 0x03FFFFFFU, 26) * 4, targets);
        if (dec == A64_DEC_BRANCH_IMM_BL && idx + 1U < IR_PAGE_INSNS) {
            predecode_mark(targets, idx + 1U);
        }
        return;

    case A64_DEC_B_COND:
        out->handler = op_b_cond;
        out->op = (uint16_t)(word & 15U);
        predecode_branch(out, pg, idx, cpu_sext((word >> 5) & 0x7FFFFU, 19) * 4, targets);
        return;

    case A64_DEC_COMPBRANCH_CBZ:
    case A64_DEC_COMPBRANCH_CBNZ:
        out->handler = op_cbz;
        out->rd = (uint8_t)rd;
        out->flags = (uint8_t)((sf ? IR_FLAG_WIDE : 0U) | (dec == A64_DEC_COMPBRANCH_CBNZ ? IR_FLAG_INV : 0U));
        predecode_branch(out, pg, idx, cpu_sext((word >> 5) & 0x7FFFFU, 19) * 4, targets);
        return;

    case A64_DEC_TESTBRANCH_TBZ:
    case A64_DEC_TESTBRANCH_TBNZ:
        out->handler = op_tbz;
        out->rd = (uint8_t)rd;
        out->op = (uint16_t)((((word >> 31) & 1U) << 5) | ((word >> 19) & 0x1FU));
        out->flags = (dec == A64_DEC_TESTBRANCH_TBNZ) ? IR_FLAG_INV : IR_FLAG_NONE;
        predecode_branch(out, pg, idx, cpu_sext((word >> 5) & 0x3FFFU, 14) * 4, targets);
        return;

    case A64_DEC_BRANCH_REG_RET:
        out->handler = op_ret;
        out->rn = (uint8_t)rn;
        return;

    case A64_DEC_BRANCH_REG_BR:
    case A64_DEC_BRANCH_REG_BLR:
        out->handler = op_branch_reg;
        out->rn = (uint8_t)rn;
        out->op = (dec == A64_DEC_BRANCH_REG_BLR) ? 1U : 0U;
        if (dec == A64_DEC_BRANCH_REG_BLR && idx + 1U < IR_PAGE_INSNS) {
            predecode_mark(targets, idx + 1U);
        }
        return;

    case A64_DEC_LDST_POS:      predecode_ldst_common(word, out, 0U); return;
    case A64_DEC_LDST_UNSCALED: predecode_ldst_common(word, out, 1U); return;
    case A64_DEC_LDST_IMMPOST:  predecode_ldst_common(word, out, 2U); return;
    case A64_DEC_LDST_IMMPRE:   predecode_ldst_common(word, out, 3U); return;
    case A64_DEC_LDST_REGOFF:   predecode_ldst_common(word, out, 4U); return;
    case A64_DEC_LDST_PAIR_OFF:
    case A64_DEC_LDST_NAPAIR:   predecode_pair(word, out, IR_FLAG_NONE); return;
    case A64_DEC_LDST_PAIR_POST: predecode_pair(word, out, IR_FLAG_POST); return;
    case A64_DEC_LDST_PAIR_PRE:  predecode_pair(word, out, IR_FLAG_PRE); return;

    case A64_DEC_LOADLIT: {
        uint32_t opc = (word >> 30) & 3U;
        bool is_simd = ((word >> 26) & 1U) != 0;
        if (!is_simd && opc == 3U) {
            out->handler = op_nop;
            return;
        }
        int64_t off = cpu_sext((word >> 5) & 0x7FFFFU, 19) * 4;
        out->handler = op_ldr_lit;
        out->rd = (uint8_t)rd;
        out->op = (uint16_t)opc;
        out->flags = is_simd ? IR_FLAG_SIMD : IR_FLAG_NONE;
        out->simm = (int64_t)idx * 4 + off;
        return;
    }

    case A64_DEC_LDST_UNPRIV:
        out->handler = cpu_op_ldst_unpriv;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->op = (uint16_t)(((word >> 30) & 3U) | (((word >> 22) & 3U) << 2));
        out->simm = cpu_sext((word >> 12) & 0x1FFU, 9);
        return;
    case A64_DEC_LDST_ORD:     out->handler = cpu_op_ldst_ord; out->target_or_imm = word; return;
    case A64_DEC_LDAPSTL_UNSCALED: out->handler = cpu_op_ldapstl_unscaled; out->target_or_imm = word; return;
    case A64_DEC_LDST_EXCLR:   out->handler = cpu_op_ldst_exclr; out->target_or_imm = word; return;
    case A64_DEC_LDST_EXCLP:   out->handler = cpu_op_ldst_exclp; out->target_or_imm = word; return;
    case A64_DEC_LSE_CAS:      out->handler = cpu_op_lse_cas; out->target_or_imm = word; return;
    case A64_DEC_LSE_CASP:     out->handler = cpu_op_lse_casp; out->target_or_imm = word; return;
    case A64_DEC_LSE_MEMOP:    out->handler = cpu_op_lse_memop; out->target_or_imm = word; return;
    case A64_DEC_MOPS_CPY: {
        if (rd == 31U || rn == 31U || rm == 31U || rd == rn || rd == rm || rn == rm) {
            out->handler = op_undef;
            return;
        }
        out->handler = cpu_op_mops_cpy;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        out->op = (uint16_t)(((word >> 22) & 3U) | (((word >> 26) & 1U) << 2) |
                             (((word >> 12) & 15U) << 4));
        out->target_or_imm = word;
        return;
    }
    case A64_DEC_MOPS_SET: {
        if (rd == 31U || rn == 31U || rd == rn || rd == rm || rn == rm) {
            out->handler = op_undef;
            return;
        }
        out->handler = cpu_op_mops_set;
        out->rd = (uint8_t)rd;
        out->rn = (uint8_t)rn;
        out->rm = (uint8_t)rm;
        out->op = (uint16_t)(((word >> 14) & 3U) | (((word >> 12) & 3U) << 4));
        out->target_or_imm = word;
        return;
    }
    case A64_DEC_ASISDLSE:
    case A64_DEC_ASISDLSEP:    out->handler = cpu_op_simd_ldst_multi; out->target_or_imm = word; return;
    case A64_DEC_ASISDLSO:
    case A64_DEC_ASISDLSOP:    out->handler = cpu_op_simd_ldst_single; out->target_or_imm = word; return;

    case A64_DEC_FLOATDP1:
        if (predecode_native(word, out)) return;
        out->handler = cpu_op_fp_scalar; out->op = SUBOP_FP_DP1; out->target_or_imm = word; return;
    case A64_DEC_FLOATDP2:     out->handler = cpu_op_fp_scalar; out->op = SUBOP_FP_DP2; out->target_or_imm = word; return;
    case A64_DEC_FLOATDP3:     out->handler = cpu_op_fp_scalar; out->op = SUBOP_FP_DP3; out->target_or_imm = word; return;
    case A64_DEC_FLOATCMP:     out->handler = cpu_op_fp_scalar; out->op = SUBOP_FP_CMP; out->target_or_imm = word; return;
    case A64_DEC_FLOATCCMP:    out->handler = cpu_op_fp_scalar; out->op = SUBOP_FP_CCMP; out->target_or_imm = word; return;
    case A64_DEC_FLOATSEL:     out->handler = cpu_op_fp_scalar; out->op = SUBOP_FP_SEL; out->target_or_imm = word; return;
    case A64_DEC_FLOATIMM:     out->handler = cpu_op_fp_scalar; out->op = SUBOP_FP_IMM; out->target_or_imm = word; return;
    case A64_DEC_FLOAT2INT:    out->handler = cpu_op_fp_scalar; out->op = SUBOP_FP_2INT; out->target_or_imm = word; return;
    case A64_DEC_FLOAT2FIX:    out->handler = cpu_op_fp_scalar; out->op = SUBOP_FP_2FIX; out->target_or_imm = word; return;

    case A64_DEC_CRYPTOAES:
    case A64_DEC_CRYPTOSHA2:
    case A64_DEC_CRYPTOSHA3:
    case A64_DEC_CRYPTO3_IMM6:
    case A64_DEC_CRYPTO4:
    case A64_DEC_CRYPTOSHA512_2:
    case A64_DEC_CRYPTOSHA512_3:
        if (!predecode_native(word, out)) {
            out->handler = op_undef;
        }
        return;

    case A64_DEC_ASIMDIMM:       out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_IMM; out->target_or_imm = word; return;
    case A64_DEC_ASIMDINS:       out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_INS; out->target_or_imm = word; return;
    case A64_DEC_ASISDONE:       out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_ONE; out->target_or_imm = word; return;
    case A64_DEC_ASIMDEXT:       out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_EXT; out->target_or_imm = word; return;
    case A64_DEC_ASIMDPERM:      out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_PERM; out->target_or_imm = word; return;
    case A64_DEC_ASIMDTBL:       out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_TBL; out->target_or_imm = word; return;
    case A64_DEC_ASIMDSAME:      out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_SAME; out->target_or_imm = word; return;
    case A64_DEC_ASIMDSAMEFP16:  out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_SAME_FP16; out->target_or_imm = word; return;
    case A64_DEC_ASIMDSAME2:
        if (predecode_native(word, out)) return;
        out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_SAME2; out->target_or_imm = word; return;
    case A64_DEC_ASIMDMISC:
        if (predecode_native(word, out)) return;
        out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_MISC; out->target_or_imm = word; return;
    case A64_DEC_ASIMDMISCFP16:  out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_MISC_FP16; out->target_or_imm = word; return;
    case A64_DEC_ASIMDSHF:       out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_SHF; out->target_or_imm = word; return;
    case A64_DEC_ASIMDDIFF:      out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_DIFF; out->target_or_imm = word; return;
    case A64_DEC_ASIMDELEM:
        if (predecode_native(word, out)) return;
        out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_ELEM; out->target_or_imm = word; return;
    case A64_DEC_ASIMDALL:       out->handler = cpu_op_simd_dp; out->op = SUBOP_SIMD_ALL; out->target_or_imm = word; return;
    case A64_DEC_ASISDSAME:      out->handler = cpu_op_simd_dp; out->op = SUBOP_SISD_SAME; out->target_or_imm = word; return;
    case A64_DEC_ASISDSAMEFP16:  out->handler = cpu_op_simd_dp; out->op = SUBOP_SISD_SAME_FP16; out->target_or_imm = word; return;
    case A64_DEC_ASISDSAME2:     out->handler = cpu_op_simd_dp; out->op = SUBOP_SISD_SAME2; out->target_or_imm = word; return;
    case A64_DEC_ASISDMISC:      out->handler = cpu_op_simd_dp; out->op = SUBOP_SISD_MISC; out->target_or_imm = word; return;
    case A64_DEC_ASISDMISCFP16:  out->handler = cpu_op_simd_dp; out->op = SUBOP_SISD_MISC_FP16; out->target_or_imm = word; return;
    case A64_DEC_ASISDSHF:       out->handler = cpu_op_simd_dp; out->op = SUBOP_SISD_SHF; out->target_or_imm = word; return;
    case A64_DEC_ASISDDIFF:      out->handler = cpu_op_simd_dp; out->op = SUBOP_SISD_DIFF; out->target_or_imm = word; return;
    case A64_DEC_ASISDELEM:      out->handler = cpu_op_simd_dp; out->op = SUBOP_SISD_ELEM; out->target_or_imm = word; return;
    case A64_DEC_ASISDPAIR:      out->handler = cpu_op_simd_dp; out->op = SUBOP_SISD_PAIR; out->target_or_imm = word; return;

    case A64_DEC_COUNT:
        out->handler = op_undef;
        return;
    }
}

static void fuse_page(ir_page_t *pg, const uint32_t *targets) {
    for (uint32_t i = 0; i + 1U < IR_PAGE_INSNS; ++i) {
        if (predecode_marked(targets, i + 1U)) {
            continue;
        }
        ir_insn_t *a = &pg->insns[i];
        ir_insn_t *b = &pg->insns[i + 1U];
        if ((a->handler == op_subs_imm64 || a->handler == op_subs_imm32) && b->handler == op_b_cond) {
            a->handler = op_fused_subs_imm_bcond;
            ++i;
        } else if ((a->handler == op_subs_reg64 || a->handler == op_subs_reg32) && b->handler == op_b_cond) {
            a->handler = op_fused_subs_reg0_bcond;
            ++i;
        } else if (a->handler == op_addsub_shift &&
                   (a->flags & (IR_FLAG_SUB | IR_FLAG_SETFLAGS)) == (IR_FLAG_SUB | IR_FLAG_SETFLAGS) &&
                   b->handler == op_b_cond) {
            a->handler = op_fused_subs_reg_bcond;
            ++i;
        } else if (a->handler == op_adr && (a->flags & IR_FLAG_WIDE) != 0 && a->rd < 31U && a->rd == b->rn) {
            if (b->handler == op_add_imm64) {
                a->handler = op_fused_adrp_add;
                ++i;
            } else if (b->handler == op_ldr_u64) {
                a->handler = op_fused_adrp_ldr64;
                ++i;
            } else if (b->handler == op_ldr_u32) {
                a->handler = op_fused_adrp_ldr32;
                ++i;
            }
        } else if (a->handler == op_ldr_u64 && b->handler == op_add_reg64) {
            a->handler = op_fused_ldr64_add64;
            ++i;
        } else if (a->handler == op_ldr_u32 && b->handler == op_add_reg32) {
            a->handler = op_fused_ldr32_add32;
            ++i;
        }
    }
}

#include "cpu_fast_decode.inc"
#include "cpu_jit.inc"

static void decode_page(ir_page_t *pg, bool jit) {
    uint32_t targets[IR_PAGE_INSNS / 32] = {0};
    const uint32_t *src = (const uint32_t *)pg->hva_page;
    uint64_t hash = 0xCBF29CE484222325ULL;
    for (uint32_t i = 0; i < IR_PAGE_INSNS; ++i) {
        pg->words[i] = __atomic_load_n(src + i, __ATOMIC_RELAXED);
        hash = (hash ^ pg->words[i]) * 0x100000001B3ULL;
    }
    pg->hash = hash;
    for (uint32_t i = 0; i < IR_PAGE_INSNS; ++i) {
        predecode_insn(pg->words[i], pg, i, targets);
    }
    memset(&pg->insns[IR_PAGE_INSNS], 0, sizeof(ir_insn_t));
    pg->insns[IR_PAGE_INSNS].handler = op_page_end;
    pg->insns[IR_PAGE_INSNS].fast_offset = cpu_fast_offsets[FAST_page_end];
    fuse_page(pg, targets);
    for (uint32_t i = 0; i < IR_PAGE_INSNS; ++i) {
        ir_insn_t *ir = &pg->insns[i];
        if (ir->flags & IR_FLAG_INPAGE) {
            while (ir->target_ir->handler == op_nop) {
                ++ir->target_ir;
            }
        }
        cpu_fast_decode(ir);
        ir->heat = jit && jit_classify(pg->words[i], ir) != JIT_NONE ? JIT_HEAT : 0;
    }
}

static void decode_new(vcpu_t *cpu, uint64_t pa_page, uintptr_t hva_page, uint32_t mode) {
    cpu_pool_t *pool = cpu_pool(cpu);
    ir_page_t *pg = cpu_pool_alloc(pool, cpu);
    pg->pa_page = pa_page;
    pg->hva_page = hva_page;
    memset(pg->sib, 0, sizeof(pg->sib));
    pg->mode = mode;
    pg->pfn_gen = atomic_load_explicit(cpu_pool_pfn_gen(pool, pa_page), memory_order_seq_cst);
    pg->code_gen = atomic_load_explicit(&pool->code_gen, memory_order_seq_cst);
    decode_page(pg, atomic_load_explicit(&pool->jit.active, memory_order_relaxed));
    cpu_pool_publish(pool, pg);
}

const ir_insn_t *cpu_fast_resolve(vcpu_t *cpu) {
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    ic->cur_page = NULL;

    while (cpu->exit.kind == VCPU_EXIT_NONE &&
           !atomic_load_explicit(&cpu->stop_requested, memory_order_acquire)) {
        if (__builtin_expect(cpu_jit_stale(cpu), 0)) {
            cpu_jit_sync(cpu);
        }
        cpu_qs_announce(cpu);

        if (atomic_load_explicit(&cpu->irq_pending, memory_order_acquire) != 0) {
            cpu->exit = (vcpu_exit_t){.kind = VCPU_EXIT_IRQ};
            break;
        }

        if (__builtin_expect((cpu->pc & 3ULL) != 0, 0)) {
            vcpu_raise_exception(cpu, (0x22U << 26) | (1U << 25), cpu->pc, cpu->pc);
            continue;
        }

        uint64_t pc = cpu->pc;
        uint64_t va_page = pc & ~(uint64_t)EMU_PAGE_MASK;
        uint64_t ec_tag = 0;
        uint32_t gen = 0;
        exec_cache_entry_t *e = exec_cache_slot(cpu, pc, &ec_tag);
        ir_page_t *pg = e != NULL ? exec_cache_hit(cpu, e, ec_tag, &gen) : NULL;

        if (__builtin_expect(pg == NULL, 0)) {
            mmu_translation_t tr;
            bool cacheable = false;
            if (!mmu_translate_exec(cpu, va_page, &tr, &cacheable)) {
                vcpu_raise_abort(cpu, pc, &tr, false, pc, true);
                continue;
            }
            uint64_t pa_page = tr.pa & ~(uint64_t)EMU_PAGE_MASK;
            uint32_t mode = (uint32_t)(cpu->tlb_asid_salt & MMU_SALT_PAGE_MODE);
            pg = cpu_pool_find(ic->pool, pa_page, mode, &gen);
            if (pg == NULL) {
                cpu_qs_park(cpu);
                decode_new(cpu, pa_page, tr.hva, mode);
                cpu_qs_unpark(cpu);
                continue;
            }
            if (e != NULL && cacheable) {
                e->tag = ec_tag;
                e->exec_epoch = cpu->exec_epoch;
                e->pg = pg;
                e->pg_gen = gen;
                e->pad = 0;
            }
        }

        ic->cur_page = pg;
        ic->cur_gen = gen;
        ic->cur_va = va_page;
        ic->cur_exec_epoch = cpu->exec_epoch;
        return &pg->insns[(pc & EMU_PAGE_MASK) >> 2];
    }

    return nullptr;
}

const ir_insn_t *cpu_fast_call(vcpu_t *cpu, const ir_insn_t *ir,
                               softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu->fast_next = nullptr;
    ir->handler(cpu, ir, tlb_r, tlb_w);
    return cpu->fast_next;
}

uintptr_t cpu_jit_helper(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    const cpu_icache_t *ic = (const cpu_icache_t *)cpu->icache;
    uint64_t ticks = ic->qs_ticks;
    uintptr_t next = (uintptr_t)cpu_fast_call(cpu, ir, tlb_r, tlb_w);
    return ic->qs_ticks == ticks ? next : next | 1U;
}

bool cpu_fast_poll(vcpu_t *cpu, const ir_insn_t *target) {
    return cpu_backedge_miss_pc(cpu, cpu_ir_pc(cpu, target));
}

void vcpu_run(vcpu_t *cpu) {
    cpu_qs_unpark(cpu);
    cpu_fast_run(cpu);
    cpu_fp_leave_guest(cpu);
    cpu_qs_park(cpu);
}

static void op_step(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *, softtlb_entry_t *) {
    cpu->pc = cpu_ir_pc(cpu, ir);
}

static void step_insn(vcpu_t *cpu, uint32_t word) {
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    ir_page_t *pg = ic->step_page;
    uint32_t idx = (uint32_t)(cpu->pc & EMU_PAGE_MASK) >> 2;
    uint32_t targets[IR_PAGE_INSNS / 32] = {0};
    pg->insns[idx + 1U] = (ir_insn_t){.handler = op_step};
    predecode_insn(word, pg, idx, targets);
    ir_insn_t *ir = &pg->insns[idx];
    if (ir->flags & IR_FLAG_INPAGE) {
        ir->flags &= (uint8_t)~IR_FLAG_INPAGE;
        ir->simm = (ir->target_ir - pg->insns) * 4;
    }

    cpu->exec_epoch++;
    cpu->ras_epoch++;
    cpu->backedge_budget = BACKEDGE_BUDGET_INIT;
    ic->cur_page = pg;
    ic->cur_gen = 1;
    ic->cur_va = cpu->pc & ~(uint64_t)EMU_PAGE_MASK;
    ic->cur_exec_epoch = 0;
    ir->handler(cpu, ir, cpu->tlb[SOFTTLB_READ], cpu->tlb[SOFTTLB_WRITE]);
    ic->cur_page = NULL;
    cpu->ras_epoch++;
    if (cpu->exit.kind == VCPU_EXIT_NONE) {
        vcpu_raise_exception(cpu, (0x32U << 26) | (1U << 25) | (1U << 24) | 0x22U, 0, cpu->pc);
    }
}

void vcpu_step(vcpu_t *cpu) {
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    if (!ic->step_page) {
        posix_memalign((void **)&ic->step_page, POOL_SLOT_BYTES, sizeof(ir_page_t));
        memset(ic->step_page, 0, sizeof(ir_page_t));
        atomic_store_explicit(&ic->step_page->gen, 1, memory_order_relaxed);
    }
    ic->cur_page = NULL;
    cpu_qs_unpark(cpu);
    mmu_translation_t tr;
    bool cacheable;
    if (atomic_load_explicit(&cpu->irq_pending, memory_order_acquire) != 0) {
        cpu->exit = (vcpu_exit_t){.kind = VCPU_EXIT_IRQ};
    } else if ((cpu->pc & 3ULL) != 0) {
        vcpu_raise_exception(cpu, (0x22U << 26) | (1U << 25), cpu->pc, cpu->pc);
    } else if (!mmu_translate_exec(cpu, cpu->pc & ~(uint64_t)EMU_PAGE_MASK, &tr, &cacheable)) {
        vcpu_raise_abort(cpu, cpu->pc, &tr, false, cpu->pc, true);
    } else {
        ic->step_page->hva_page = tr.hva;
        ic->step_page->pa_page = tr.pa & ~(uint64_t)EMU_PAGE_MASK;
        step_insn(cpu, __atomic_load_n((const uint32_t *)(tr.hva + (cpu->pc & EMU_PAGE_MASK)), __ATOMIC_ACQUIRE));
    }
    cpu_fp_leave_guest(cpu);
    cpu_qs_park(cpu);
}
