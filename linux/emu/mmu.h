#ifndef LINUX_EMU_MMU_H
#define LINUX_EMU_MMU_H

#include "cpu.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum : uint64_t {
    MMU_SALT_ASID = 0xffff000000000000ULL,
    MMU_SALT_USER_TAG = 0xffff000000000ff0ULL,
    MMU_SALT_GRANULE_16K = 1ULL << 18,
    MMU_SALT_TBI0 = 1ULL << 19,
    MMU_SALT_PAGE_MODE = MMU_SALT_GRANULE_16K | MMU_SALT_TBI0,
};

typedef enum mmu_access : uint8_t {
    MMU_ACCESS_READ = 0,
    MMU_ACCESS_WRITE = 1,
    MMU_ACCESS_EXEC = 2,
    MMU_ACCESS_RESOLVE = 3,
} mmu_access_t;

typedef struct mmu_translation {
    uint64_t pa;
    uintptr_t hva;
    uint32_t fault_fsc;
} mmu_translation_t;

bool mmu_translate_and_fill(vcpu_t *cpu, uint64_t va, mmu_access_t access, mmu_translation_t *out,
                            bool *is_device_out);
bool mmu_translate_exec(vcpu_t *cpu, uint64_t va_page, mmu_translation_t *out, bool *cacheable_out);
bool mmu_resolve_va_pa(vcpu_t *cpu, uint64_t va_page, uint64_t *pa_out);

bool mmu_read_slow_n(vcpu_t *cpu, uint64_t va, uint32_t size, void *out);
bool mmu_read_pair_64_slow(vcpu_t *cpu, uint64_t va, uint64_t *out1, uint64_t *out2);
bool mmu_write_slow_n(vcpu_t *cpu, uint64_t va, uint32_t size, const void *in);
bool mmu_write_pair_64_slow(vcpu_t *cpu, uint64_t va, uint64_t val1, uint64_t val2);

static inline bool mmu_tlb_lookup_aligned(const softtlb_entry_t *bank, uint64_t asid_salt,
                                          uint64_t va, uintptr_t *hva_out) {
    if (__builtin_expect((va >> 48) != 0, 0)) {
        if ((asid_salt & MMU_SALT_TBI0) == 0) {
            return false;
        }
        va &= 0x00ffffffffffffffULL;
        if ((va >> 48) != 0) {
            return false;
        }
    }
    const softtlb_entry_t *entry = &bank[((va >> EMU_PAGE_SHIFT) ^ (uint32_t)asid_salt) & SOFTTLB_MASK];
    if (__builtin_expect(entry->tag == ((va & 0x0000fffffffff000ULL) | (asid_salt & MMU_SALT_USER_TAG)), 1)) {
        *hva_out = (uintptr_t)va + entry->addend;
        return true;
    }
    return false;
}

static inline bool mmu_tlb_lookup(const softtlb_entry_t *bank, uint64_t asid_salt,
                                  uint64_t va, uint64_t size, uintptr_t *hva_out) {
    if (__builtin_expect((((va + (size - 1)) ^ va) & EMU_PAGE_SIZE) != 0, 0)) {
        return false;
    }
    return mmu_tlb_lookup_aligned(bank, asid_salt, va, hva_out);
}

void mmu_update_asid_salt(vcpu_t *cpu);
void mmu_tlbi(vcpu_t *cpu, emu_tlbi_t op);
bool mmu_barrier_sync(vcpu_t *cpu);
void *mmu_gpa_to_hva(const struct emu *vm, uint64_t gpa, size_t len);

#endif
