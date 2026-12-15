#ifndef LINUX_EMU_CPU_H
#define LINUX_EMU_CPU_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    EMU_PAGE_SHIFT = 12,
    EMU_PAGE_SIZE = 1 << EMU_PAGE_SHIFT,
    EMU_PAGE_MASK = EMU_PAGE_SIZE - 1,
    SOFTTLB_ENTRIES = 4096,
    SOFTTLB_MASK = SOFTTLB_ENTRIES - 1,
};

#define SOFTTLB_TAG_INVALID 1ULL

typedef enum softtlb_bank : uint8_t {
    SOFTTLB_READ = 0,
    SOFTTLB_WRITE = 1,
    SOFTTLB_BANK_COUNT = 2,
} softtlb_bank_t;

typedef struct softtlb_entry {
    uint64_t tag;
    uintptr_t addend;
} softtlb_entry_t;

static_assert(sizeof(softtlb_entry_t) == 16);

typedef struct emu_tlbi {
    uint64_t va;
    uint64_t pages;
    uint16_t asid;
    bool all_asids;
} emu_tlbi_t;

typedef struct emu_cpu vcpu_t;

typedef struct ir_insn ir_insn_t;

typedef void (*ir_handler_fn)(vcpu_t *cpu, const ir_insn_t *ir,
                              softtlb_entry_t *tlb_r, softtlb_entry_t *tlb_w);

struct ir_insn {
    ir_handler_fn handler;
    union {
        uint64_t target_or_imm;
        int64_t simm;
        const ir_insn_t *target_ir;
    };
    uint8_t rd;
    uint8_t rn;
    uint8_t rm;
    uint8_t ra;
    uint16_t op;
    uint8_t flags;
    uint8_t heat;
    uint32_t fast_offset;
    uint8_t fast_rd;
    uint8_t fast_rn;
    uint8_t fast_rm;
    uint8_t fast_ra;
};

static_assert(sizeof(ir_insn_t) == 32);

typedef enum vcpu_exit_kind : uint8_t {
    VCPU_EXIT_NONE = 0,
    VCPU_EXIT_SYNC = 1,
    VCPU_EXIT_IRQ = 2,
} vcpu_exit_kind_t;

typedef struct vcpu_exit {
    uint64_t far;
    uint32_t esr;
    vcpu_exit_kind_t kind;
} vcpu_exit_t;

typedef struct vcpu_mmu_ctx vcpu_mmu_ctx_t;

struct emu_cpu {
    uint64_t x[33];
    uint64_t sp;
    uint64_t pc;
    uint32_t nzcv;
    uint8_t excl_size;
    bool excl_valid;
    bool fp_host_active;
    int32_t backedge_budget;
    uint32_t fpcr;
    uint32_t fpsr;
    uint32_t cpu_id;

    _Atomic uint32_t irq_pending;
    _Atomic bool stop_requested;
    _Atomic bool halted_wfi;
    _Atomic bool event_reg;
    _Atomic bool qs_request;

    uint64_t tlb_asid_salt;
    uint64_t ivau_epoch;
    bool barrier_pending;
    uint16_t tlb_user_gen;
    struct emu *vm;
    void *icache;
    const ir_insn_t *fast_next;
    uint64_t exec_epoch;
    uint64_t ras_epoch;

    alignas(16) __uint128_t v[32];

    alignas(16) __uint128_t excl_val;

    uint64_t ttbr0_el1;
    uint64_t tcr_el1;
    uint64_t mair_el1;
    uint64_t tpidr_el0;
    uint64_t tpidrro_el0;
    uint64_t counter_base;

    softtlb_entry_t (*tlb)[SOFTTLB_ENTRIES];
    void *exec_cache;
    vcpu_mmu_ctx_t *mmu_ctx;
    uintptr_t excl_hva;
    _Atomic uintptr_t wfe_watch_hva;
    uint32_t wfe_poll_ticks;
    vcpu_exit_t exit;
};

#endif
