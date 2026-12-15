#include "cpu_internal.h"
#include "a64_sysreg_gen.inc"

#include <sys/sysctl.h>

enum : uint64_t {
    ID_MIDR_VAL = 0x000F0010ULL,
    ID_AA64PFR0_VAL = (1ULL << 0) | (1ULL << 4) | (1ULL << 56) | (1ULL << 60),
    ID_AA64PFR0_FP16 = (1ULL << 16) | (1ULL << 20),
    ID_AA64PFR1_VAL = 0x0000000000000000ULL,
    ID_AA64DFR0_VAL = 0x0000000000101006ULL,
    ID_AA64ISAR0_VAL = (2ULL << 4) | (1ULL << 8) | (1ULL << 16) | (2ULL << 20) | (1ULL << 28) |
                       (1ULL << 44) | (2ULL << 52) | (2ULL << 56),
    ID_AA64ISAR0_FHM = 1ULL << 48,
    ID_AA64ISAR0_SHA256 = 1ULL << 12,
    ID_AA64ISAR0_SHA512 = 2ULL << 12,
    ID_AA64ISAR0_SHA3 = 1ULL << 32,
    ID_AA64ISAR1_VAL = (2ULL << 0) | (1ULL << 16) | (2ULL << 20) | (1ULL << 36),
    ID_AA64ISAR1_JSCVT = 1ULL << 12,
    ID_AA64ISAR1_FRINTTS = 1ULL << 32,
    ID_AA64ISAR1_BF16 = 1ULL << 44,
    ID_AA64ISAR1_I8MM = 1ULL << 52,
    ID_AA64ISAR2_VAL = (1ULL << 16) | (1ULL << 20),
    ID_AA64ISAR2_CSSC = 1ULL << 52,
    ID_AA64MMFR0_VAL = 0x000000000F100022ULL | (1ULL << 60),
    ID_AA64MMFR1_VAL = (2ULL << 0) | (2ULL << 20) | (1ULL << 60),
    ID_AA64MMFR2_VAL = 1ULL << 60,
    ID_AA64MMFR2_AT = 1ULL << 32,
    CTR_EL0_VAL = 0x9444C00AULL,
};

static uint32_t cpu_detect_host_features(void) {
    static const char *const names[] = {
#define CPU_HOST_FEATURE_NAME(name) "hw.optional.arm.FEAT_" #name,
        CPU_HOST_FEATURES(CPU_HOST_FEATURE_NAME)
#undef CPU_HOST_FEATURE_NAME
    };
    uint32_t features = 0;
    for (uint32_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        int present = 0;
        size_t size = sizeof(present);
        if (sysctlbyname(names[i], &present, &size, nullptr, 0) == 0 && present) {
            features |= 1U << i;
        }
    }
    int present = 0;
    size_t size = sizeof(present);
    if (sysctlbyname("hw.optional.armv8_crc32", &present, &size, nullptr, 0) == 0 && present) {
        features |= CPU_HOST_FEAT_CRC32;
    }
    return features;
}

uint32_t cpu_host_features(void) {
    static _Atomic uint32_t cached;
    uint32_t features = atomic_load_explicit(&cached, memory_order_relaxed);
    if (features == 0) {
        features = cpu_detect_host_features() | (1U << 31);
        atomic_store_explicit(&cached, features, memory_order_relaxed);
    }
    return features;
}

bool vcpu_check_interrupts(vcpu_t *cpu) {
    return cpu_jit_stale(cpu) || atomic_load_explicit(&cpu->stop_requested, memory_order_relaxed) ||
           atomic_load_explicit(&cpu->irq_pending, memory_order_acquire) != 0;
}

static void raise_sys_trap(vcpu_t *cpu, const ir_insn_t *ir, uint32_t word) {
    uint32_t iss = (((word >> 19) & 3U) << 20) | (((word >> 5) & 7U) << 17) | (((word >> 16) & 7U) << 14) |
                   (((word >> 12) & 15U) << 10) | ((word & 31U) << 5) | (((word >> 8) & 15U) << 1) |
                   ((word >> 21) & 1U);
    vcpu_raise_exception(cpu, (0x18U << 26) | (1U << 25) | iss, 0, cpu_ir_pc(cpu, ir));
}

uint64_t emu_read_id_register(uint32_t encoding) {
    uint32_t host = cpu_host_features();
    switch (A64_SYSREG_KEY((encoding >> 19) & 3U, (encoding >> 16) & 7U, (encoding >> 12) & 15U,
                           (encoding >> 8) & 15U, (encoding >> 5) & 7U)) {
    case A64_SYSREG_MIDR_EL1: return ID_MIDR_VAL;
    case A64_SYSREG_CTR_EL0: return CTR_EL0_VAL;
    case A64_SYSREG_DCZID_EL0: return EMU_DCZID_BS;
    case A64_SYSREG_ID_AA64PFR0_EL1:
        return ID_AA64PFR0_VAL | ((host & CPU_HOST_FEAT_FP16) ? ID_AA64PFR0_FP16 : 0);
    case A64_SYSREG_ID_AA64PFR1_EL1: return ID_AA64PFR1_VAL;
    case A64_SYSREG_ID_AA64DFR0_EL1: return ID_AA64DFR0_VAL;
    case A64_SYSREG_ID_AA64ISAR0_EL1:
        return ID_AA64ISAR0_VAL | ((host & CPU_HOST_FEAT_SHA512) ? ID_AA64ISAR0_SHA512 : ID_AA64ISAR0_SHA256) |
               ((host & CPU_HOST_FEAT_SHA3) ? ID_AA64ISAR0_SHA3 : 0) |
               ((host & CPU_HOST_FEAT_FP16) ? ID_AA64ISAR0_FHM : 0);
    case A64_SYSREG_ID_AA64ISAR1_EL1:
        return ID_AA64ISAR1_VAL | ((host & CPU_HOST_FEAT_JSCVT) ? ID_AA64ISAR1_JSCVT : 0) |
               ((host & CPU_HOST_FEAT_FRINTTS) ? ID_AA64ISAR1_FRINTTS : 0) |
               ((host & CPU_HOST_FEAT_BF16) ? ID_AA64ISAR1_BF16 : 0) |
               ((host & CPU_HOST_FEAT_I8MM) ? ID_AA64ISAR1_I8MM : 0);
    case A64_SYSREG_ID_AA64ISAR2_EL1:
        return ID_AA64ISAR2_VAL | ((host & CPU_HOST_FEAT_CSSC) ? ID_AA64ISAR2_CSSC : 0);
    case A64_SYSREG_ID_AA64MMFR0_EL1: return ID_AA64MMFR0_VAL;
    case A64_SYSREG_ID_AA64MMFR1_EL1: return ID_AA64MMFR1_VAL;
    case A64_SYSREG_ID_AA64MMFR2_EL1:
        return ID_AA64MMFR2_VAL | ((host & CPU_HOST_FEAT_LSE2) ? ID_AA64MMFR2_AT : 0);
    default: return 0;
    }
}

void cpu_op_sysreg_mrs(vcpu_t *cpu, const ir_insn_t *ir,
                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint32_t word = (uint32_t)ir->target_or_imm;
    uint64_t val;
    switch ((uint16_t)(word >> 5)) {
    case A64_SYSREG_FPCR: val = cpu->fpcr; break;
    case A64_SYSREG_FPSR:
        if (cpu->fp_host_active) {
            cpu->fpsr = (cpu->fpsr | cpu_hw_read_fpsr()) & CPU_FPSR_MASK;
        }
        val = cpu->fpsr;
        break;
    case A64_SYSREG_NZCV: val = cpu->nzcv & 0xF0000000U; break;
    case A64_SYSREG_TPIDR_EL0: val = cpu->tpidr_el0; break;
    case A64_SYSREG_TPIDRRO_EL0: val = cpu->tpidrro_el0; break;
    case A64_SYSREG_CTR_EL0: val = CTR_EL0_VAL; break;
    case A64_SYSREG_DCZID_EL0: val = EMU_DCZID_BS; break;
    case A64_SYSREG_CNTFRQ_EL0: val = emu_counter_frequency(); break;
    case A64_SYSREG_CNTPCT_EL0:
    case A64_SYSREG_CNTPCTSS_EL0: val = emu_counter(cpu->vm); break;
    case A64_SYSREG_CNTVCT_EL0:
    case A64_SYSREG_CNTVCTSS_EL0: val = emu_timer_ticks() - cpu->counter_base; break;
    case A64_SYSREG_MDCCSR_EL0:
    case A64_SYSREG_DBGDTR_EL0:
    case A64_SYSREG_DBGDTRRX_EL0:
    case A64_SYSREG_PMCR_EL0:
    case A64_SYSREG_PMCNTENSET_EL0:
    case A64_SYSREG_PMCNTENCLR_EL0:
    case A64_SYSREG_PMOVSCLR_EL0:
    case A64_SYSREG_PMSELR_EL0:
    case A64_SYSREG_PMCEID0_EL0:
    case A64_SYSREG_PMCEID1_EL0:
    case A64_SYSREG_PMCCNTR_EL0:
    case A64_SYSREG_PMXEVTYPER_EL0:
    case A64_SYSREG_PMXEVCNTR_EL0:
    case A64_SYSREG_PMUSERENR_EL0:
    case A64_SYSREG_PMOVSSET_EL0: val = 0; break;
    default:
        raise_sys_trap(cpu, ir, word);
        return;
    }
    cpu_set_x(cpu, word & 31U, val);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

void cpu_op_sysreg_msr(vcpu_t *cpu, const ir_insn_t *ir,
                       softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint32_t word = (uint32_t)ir->target_or_imm;
    uint64_t val = cpu_get_x(cpu, word & 31U);
    switch ((uint16_t)(word >> 5)) {
    case A64_SYSREG_FPCR:
        cpu->fpcr = (uint32_t)val & CPU_FPCR_MASK;
        if (cpu->fp_host_active) {
            cpu_hw_write_fpcr(cpu->fpcr);
        }
        break;
    case A64_SYSREG_FPSR:
        cpu->fpsr = (uint32_t)val & CPU_FPSR_MASK;
        if (cpu->fp_host_active) {
            cpu_hw_write_fpsr(cpu->fpsr);
        }
        break;
    case A64_SYSREG_NZCV: cpu->nzcv = (uint32_t)(val & 0xF0000000U); break;
    case A64_SYSREG_TPIDR_EL0: cpu->tpidr_el0 = val; break;
    case A64_SYSREG_DBGDTR_EL0:
    case A64_SYSREG_DBGDTRTX_EL0:
    case A64_SYSREG_PMCR_EL0:
    case A64_SYSREG_PMCNTENSET_EL0:
    case A64_SYSREG_PMCNTENCLR_EL0:
    case A64_SYSREG_PMOVSCLR_EL0:
    case A64_SYSREG_PMSELR_EL0:
    case A64_SYSREG_PMCCNTR_EL0:
    case A64_SYSREG_PMXEVTYPER_EL0:
    case A64_SYSREG_PMXEVCNTR_EL0:
    case A64_SYSREG_PMUSERENR_EL0:
    case A64_SYSREG_PMOVSSET_EL0: break;
    default:
        raise_sys_trap(cpu, ir, word);
        return;
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

void cpu_op_pstate_msr(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *, softtlb_entry_t *) {
    uint32_t word = (uint32_t)ir->target_or_imm;
    uint32_t op1 = (word >> 16) & 7U;
    uint32_t op2 = (word >> 5) & 7U;
    if ((op1 == 0U && op2 >= 3U && op2 <= 5U) || (op1 == 3U && op2 >= 6U)) {
        raise_sys_trap(cpu, ir, word);
    } else {
        vcpu_raise_exception(cpu, 1U << 25, 0, cpu_ir_pc(cpu, ir));
    }
}

void cpu_op_sys_insn(vcpu_t *cpu, const ir_insn_t *ir,
                     softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    uint32_t word = (uint32_t)ir->target_or_imm;
    if (((word >> 16) & 7U) != 3U) {
        raise_sys_trap(cpu, ir, word);
        return;
    }
    uint64_t xt = cpu_get_x(cpu, word & 31U);
    switch ((uint16_t)((word >> 5) & 0x3FFFU)) {
    case A64_SYSOP_DC_ZVA: {
        uint64_t base = xt & ~((4ULL << EMU_DCZID_BS) - 1ULL);
        uintptr_t hva;
        if (!mmu_tlb_lookup_aligned(tlb_w, cpu->tlb_asid_salt, base, &hva)) {
            uint64_t elr = cpu_ir_pc(cpu, ir);
            mmu_translation_t tr;
            bool is_dev;
            if (!mmu_translate_and_fill(cpu, base, MMU_ACCESS_WRITE, &tr, &is_dev)) {
                vcpu_raise_abort(cpu, xt, &tr, true, elr, false);
                return;
            }
            if (is_dev) {
                vcpu_raise_abort(cpu, xt, NULL, true, elr, false);
                return;
            }
            hva = tr.hva;
        }
        memset((void *)hva, 0, 4U << EMU_DCZID_BS);
        break;
    }
    case A64_SYSOP_IC_IVAU:
        vcpu_flush_icache_va(cpu, xt);
        break;
    default:
        break;
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

void cpu_op_svc(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *, softtlb_entry_t *) {
    uint32_t imm16 = (uint32_t)ir->target_or_imm & 0xFFFFU;
    vcpu_raise_exception(cpu, (0x15U << 26) | (1U << 25) | imm16, 0, cpu_ir_pc(cpu, ir) + 4ULL);
}

void cpu_op_brk(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *, softtlb_entry_t *) {
    uint32_t imm16 = (uint32_t)ir->target_or_imm & 0xFFFFU;
    vcpu_raise_exception(cpu, (0x3CU << 26) | (1U << 25) | imm16, 0, cpu_ir_pc(cpu, ir));
}

void cpu_op_wfi(vcpu_t *cpu, const ir_insn_t *ir, softtlb_entry_t *, softtlb_entry_t *) {
    cpu->pc = cpu_ir_pc(cpu, ir) + 4ULL;
    cpu_fp_leave_guest(cpu);
    cpu_qs_park(cpu);
    cpu_pool_trim(cpu_pool(cpu), cpu);
    cpu_qs_unpark(cpu);
}

void cpu_op_wfe(vcpu_t *cpu, const ir_insn_t *ir,
                softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    if (atomic_exchange_explicit(&cpu->event_reg, false, memory_order_acq_rel)) {
        CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
    }
    if (vcpu_check_interrupts(cpu)) {
        cpu->pc = cpu_ir_pc(cpu, ir) + 4ULL;
        return;
    }
    cpu_fp_leave_guest(cpu);
    cpu_qs_park(cpu);
    emu_wfe(cpu);
    if (!cpu_qs_unpark(cpu) || vcpu_check_interrupts(cpu)) {
        cpu->pc = cpu_ir_pc(cpu, ir) + 4ULL;
        return;
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

void cpu_op_sev(vcpu_t *cpu, const ir_insn_t *ir,
                softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    emu_sev(cpu->vm);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

void cpu_op_sevl(vcpu_t *cpu, const ir_insn_t *ir,
                 softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    atomic_store_explicit(&cpu->event_reg, true, memory_order_release);
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

void cpu_op_barrier(vcpu_t *cpu, const ir_insn_t *ir,
                    softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    atomic_thread_fence(memory_order_seq_cst);
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    bool waited = cpu->barrier_pending && mmu_barrier_sync(cpu);
    if (__builtin_expect(waited || ic->cur_exec_epoch != cpu->exec_epoch || !cpu_page_live(cpu), 0)) {
        cpu->pc = cpu_ir_pc(cpu, ir) + 4ULL;
        return;
    }
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}

void cpu_op_clrex(vcpu_t *cpu, const ir_insn_t *ir,
                  softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w) {
    cpu->excl_valid = false;
    cpu->excl_hva = 0;
    CPU_NEXT(cpu, ir + 1, tlb_r, tlb_w);
}
