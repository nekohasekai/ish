#ifndef LINUX_EMU_H
#define LINUX_EMU_H

#include "../kernel/runtime/ish_kernel.h"

#include <stdbool.h>
#include <stdint.h>

struct emu;
struct emu_cpu;

#define EMU_MAX_CPUS 8

struct emu_config {
    void *ram;
    uint64_t ram_pa;
    uint64_t ram_size;
    uint32_t cpu_count;
    uint64_t tcr_el1;
    uint64_t mair_el1;
};

struct emu *emu_create(const struct emu_config *config);
void emu_destroy(struct emu *emu);
struct emu_cpu *emu_cpu(struct emu *emu, uint32_t id);

uint64_t emu_counter(struct emu *emu);
uint64_t emu_counter_frequency(void);
void emu_freeze_counter(struct emu *emu);
void emu_thaw_counter(struct emu *emu);
void emu_set_suspended(struct emu *emu, bool suspended);

uint64_t emu_host_reserve(void);

// On iOS the process must be CS_DEBUGGED, and on iOS 26 and later also traced by a debugger that answers
// brk #0xf00d: with x16 = 1 it prepares [x0, x0 + x1) for execution and returns x0 in x0, with x16 = 0 it detaches.
bool emu_jit_prepare(char **error);
bool emu_jit_prepared(void);

void emu_reclaim(struct emu *emu, bool aggressive);

struct emu_range {
    uint64_t start;
    uint64_t end;
};

void emu_discard(struct emu *emu, const struct emu_range *ranges, uint32_t count);

void emu_raise(struct emu_cpu *cpu, uint8_t lines);
void emu_lower(struct emu_cpu *cpu, uint8_t lines);

void emu_reset(struct emu_cpu *cpu);
uint32_t emu_run(struct emu_cpu *cpu, ish_kernel_regs *regs, ish_kernel_trap *trap);
void emu_load_thread(struct emu_cpu *cpu, const ish_kernel_thread *thread);
void emu_save_thread(struct emu_cpu *cpu, ish_kernel_thread *thread);

void emu_set_ttbr0(struct emu_cpu *cpu, uint64_t ttbr0);
void emu_flush_tlb_all(struct emu_cpu *cpu);
void emu_flush_tlb_asid(struct emu_cpu *cpu, uint64_t asid);
void emu_flush_tlb_range(struct emu_cpu *cpu, uint64_t asid, uint64_t start, uint64_t size);
void emu_flush_icache(struct emu_cpu *cpu, uint64_t pa, uint64_t size);

uint64_t emu_read_id_register(uint32_t encoding);

void emu_idle(struct emu_cpu *cpu);

#endif
