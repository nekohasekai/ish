#include "mmu.h"

#include "cpu_internal.h"

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

static uint16_t mmu_current_asid(const vcpu_t *cpu) {
    uint16_t asid = (uint16_t)(cpu->ttbr0_el1 >> 48);
    return ((cpu->tcr_el1 >> 36) & 1ULL) != 0 ? asid : asid & 0x00ffU;
}

static uint64_t mmu_user_salt(const vcpu_t *cpu, uint16_t asid) {
    uint32_t hash = (((uint32_t)asid * 40503U) >> 2) ^ ((uint32_t)cpu->tlb_user_gen << 4);
    return ((uint64_t)asid << 48) | (hash & (EXEC_CACHE_MASK & ~15U));
}

void mmu_update_asid_salt(vcpu_t *cpu) {
    uint64_t tcr = cpu->tcr_el1;
    uint64_t salt = mmu_user_salt(cpu, mmu_current_asid(cpu));
    if (((tcr >> 14) & 3ULL) == 2ULL) {
        salt |= MMU_SALT_GRANULE_16K;
    }
    if (((tcr >> 37) & 1ULL) != 0) {
        salt |= MMU_SALT_TBI0;
    }
    cpu->tlb_asid_salt = salt;
    cpu_ras_rekey(cpu);
}

static void tlb_flush_all(vcpu_t *cpu) {
    for (uint32_t b = 0; b < SOFTTLB_BANK_COUNT; b++) {
        for (uint32_t i = 0; i < SOFTTLB_ENTRIES; i++) {
            cpu->tlb[b][i].tag = SOFTTLB_TAG_INVALID;
        }
    }
    cpu->exec_epoch++;
    cpu->ras_epoch++;
}

static void tlb_flush_user_local(vcpu_t *cpu) {
    if ((++cpu->tlb_user_gen & 255U) == 0U) {
        tlb_flush_all(cpu);
    }
    mmu_update_asid_salt(cpu);
    ((cpu_icache_t *)cpu->icache)->cur_exec_epoch = 0;
}

static void tlb_flush_page_local(vcpu_t *cpu, uint64_t va, uint64_t salt) {
    uint32_t idx = (uint32_t)((va >> EMU_PAGE_SHIFT) ^ salt);
    uint64_t tag = (va & 0x0000fffffffff000ULL) | (salt & MMU_SALT_USER_TAG);
    for (uint32_t b = 0; b < SOFTTLB_BANK_COUNT; b++) {
        softtlb_entry_t *entry = &cpu->tlb[b][idx & SOFTTLB_MASK];
        if (entry->tag == tag) {
            entry->tag = SOFTTLB_TAG_INVALID;
        }
    }
    exec_cache_entry_t *exec_entry = &((exec_cache_entry_t *)cpu->exec_cache)[idx & EXEC_CACHE_MASK];
    if (exec_entry->tag == tag) {
        exec_entry->pg = NULL;
    }
    cpu_icache_t *ic = (cpu_icache_t *)cpu->icache;
    if ((ic->cur_va ^ va) < 0x4000ULL) {
        ic->cur_exec_epoch = 0;
    }
}

static void tlb_apply(vcpu_t *cpu, const emu_tlbi_t *op) {
    if ((op->pages == 0 && op->all_asids) || op->pages >= SOFTTLB_ENTRIES) {
        tlb_flush_all(cpu);
        return;
    }
    cpu->ras_epoch++;
    if ((op->va >> 48) == 0ULL && (op->pages == 0 || op->all_asids)) {
        tlb_flush_user_local(cpu);
        return;
    }
    uint64_t salt = mmu_user_salt(cpu, op->asid);
    uint64_t va = op->va;
    for (uint64_t i = 0; i < op->pages; i++, va += EMU_PAGE_SIZE) {
        tlb_flush_page_local(cpu, va, salt);
    }
}

static uint64_t mmu_canonicalize_va(uint64_t va) {
    if ((va >> 55) & 1ULL) {
        return va | 0xff00000000000000ULL;
    }
    return va & 0x00ffffffffffffffULL;
}

void mmu_tlbi(vcpu_t *cpu, emu_tlbi_t op) {
    op.va = mmu_canonicalize_va(op.va) & ~(uint64_t)EMU_PAGE_MASK;
    tlb_apply(cpu, &op);
}

bool mmu_barrier_sync(vcpu_t *cpu) {
    cpu->barrier_pending = false;
    if (cpu->ivau_epoch == 0) {
        return false;
    }
    cpu_qs_park(cpu);
    cpu_qs_wait(cpu_pool(cpu), cpu, cpu->ivau_epoch);
    cpu->ivau_epoch = 0;
    cpu_qs_unpark(cpu);
    return true;
}

void *mmu_gpa_to_hva(const struct emu *vm, uint64_t gpa, size_t len) {
    uint64_t off = gpa - vm->ram_pa;
    if (off > vm->ram_size || len > vm->ram_size - off) {
        return NULL;
    }
    return vm->ram + off;
}

typedef struct walk_detail {
    mmu_translation_t res;
    uint64_t va;
    bool ok;
    bool is_device;
    bool readable;
    bool writable;
} walk_detail_t;

static walk_detail_t mmu_walk(vcpu_t *cpu, uint64_t va, mmu_access_t access) {
    walk_detail_t out = {0};
    uint64_t tcr = cpu->tcr_el1;
    bool tbi = ((tcr >> 37) & 1ULL) != 0 && !(access == MMU_ACCESS_EXEC && ((tcr >> 51) & 1ULL) != 0);
    uint32_t ia_bits = 64U - (uint32_t)(tcr & 0x3fULL);
    if ((va & (tbi ? 0x00ffffffffffffffULL : ~0ULL) & ~((1ULL << ia_bits) - 1ULL)) != 0) {
        out.res.fault_fsc = 0x04U;
        return out;
    }
    out.va = va & 0x00ffffffffffffffULL;

    uint32_t granule_shift = ((tcr >> 14) & 3ULL) == 2ULL ? 14U : 12U;
    uint32_t stride = granule_shift - 3U;
    int start_level = 3 - (int)((ia_bits - granule_shift - 1U) / stride);
    uint32_t start_idx_bits = ia_bits - (granule_shift + (uint32_t)(3 - start_level) * stride);
    uint64_t root = cpu->ttbr0_el1 & 0x0000ffffffffffffULL & ~((1ULL << (start_idx_bits + 3U)) - 1ULL);
    bool ha = ((tcr >> 39) & 1ULL) != 0;
    bool hd = ha && ((tcr >> 40) & 1ULL) != 0;

retry:;
    uint64_t table = root;
    uint32_t ap_table = 0;
    bool uxn_table = false;
    uint64_t *desc_hva;
    uint64_t desc;
    uint64_t pa;
    int level = start_level;
    for (;; level++) {
        uint32_t shift = granule_shift + (uint32_t)(3 - level) * stride;
        uint32_t idx_bits = level == start_level ? start_idx_bits : stride;
        desc_hva = mmu_gpa_to_hva(cpu->vm, table + (((va >> shift) & ((1ULL << idx_bits) - 1ULL)) << 3), 8);
        if (!desc_hva) {
            out.res.fault_fsc = 0x14U + (uint32_t)level;
            return out;
        }
        desc = __atomic_load_n(desc_hva, __ATOMIC_ACQUIRE);
        if ((desc & 1ULL) == 0) {
            out.res.fault_fsc = 0x04U + (uint32_t)level;
            return out;
        }
        if (level < 3 && (desc & 2ULL) != 0) {
            ap_table |= (uint32_t)((desc >> 61) & 3ULL);
            uxn_table |= ((desc >> 60) & 1ULL) != 0;
            table = desc & 0x0000ffffffffffffULL & ~((1ULL << granule_shift) - 1ULL);
            continue;
        }
        if (level < 3 ? level < (granule_shift == 12U ? 1 : 2) : (desc & 2ULL) == 0) {
            out.res.fault_fsc = 0x04U + (uint32_t)level;
            return out;
        }
        uint64_t offset_mask = (1ULL << shift) - 1ULL;
        pa = (desc & 0x0000ffffffffffffULL & ~offset_mask) | (va & offset_mask);
        break;
    }

    uint64_t new_desc = desc;
    if (access != MMU_ACCESS_RESOLVE && (desc & (1ULL << 10)) == 0) {
        if (!ha) {
            out.res.fault_fsc = 0x08U + (uint32_t)level;
            return out;
        }
        new_desc |= 1ULL << 10;
    }
    if (access == MMU_ACCESS_WRITE && hd && (desc & (1ULL << 51)) != 0 && (ap_table & 2U) == 0) {
        new_desc &= ~(1ULL << 7);
    }

    uint32_t ap = (uint32_t)((new_desc >> 6) & 3ULL);
    if ((ap_table & 1U) != 0) {
        ap &= ~1U;
    }
    if ((ap_table & 2U) != 0) {
        ap |= 2U;
    }
    out.readable = (ap & 1U) != 0;
    out.writable = ap == 1U;
    bool perm_ok;
    switch (access) {
    case MMU_ACCESS_READ: perm_ok = out.readable; break;
    case MMU_ACCESS_WRITE: perm_ok = out.writable; break;
    case MMU_ACCESS_EXEC: perm_ok = out.readable && (desc & (1ULL << 54)) == 0 && !uxn_table; break;
    default: perm_ok = true; break;
    }
    if (!perm_ok) {
        out.res.fault_fsc = 0x0cU + (uint32_t)level;
        return out;
    }
    if (new_desc != desc &&
        !__atomic_compare_exchange_n(desc_hva, &desc, new_desc, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        goto retry;
    }

    out.is_device = ((cpu->mair_el1 >> (((desc >> 2) & 7ULL) * 8U)) & 0xf0ULL) == 0;
    void *hva = mmu_gpa_to_hva(cpu->vm, pa, 1);
    if (!hva) {
        out.res.fault_fsc = 0x10U;
        return out;
    }
    out.res.pa = pa;
    out.res.hva = (uintptr_t)hva;
    out.ok = true;
    return out;
}

static void mmu_tlb_fill(vcpu_t *cpu, const walk_detail_t *w) {
    if (w->is_device) {
        return;
    }
    uint64_t salt = cpu->tlb_asid_salt;
    uint32_t idx = (uint32_t)(((w->va >> EMU_PAGE_SHIFT) ^ (uint32_t)salt) & SOFTTLB_MASK);
    softtlb_entry_t entry = {(w->va & 0x0000fffffffff000ULL) | (salt & MMU_SALT_USER_TAG),
                             w->res.hva - (uintptr_t)w->va};
    if (w->readable) {
        cpu->tlb[SOFTTLB_READ][idx] = entry;
    }
    if (w->writable) {
        cpu->tlb[SOFTTLB_WRITE][idx] = entry;
    }
}

bool mmu_translate_and_fill(vcpu_t *cpu, uint64_t va, mmu_access_t access, mmu_translation_t *out,
                            bool *is_device_out) {
    walk_detail_t w = mmu_walk(cpu, va, access);
    *out = w.res;
    if (is_device_out) {
        *is_device_out = w.is_device;
    }
    if (w.ok) {
        mmu_tlb_fill(cpu, &w);
    }
    return w.ok;
}

bool mmu_translate_exec(vcpu_t *cpu, uint64_t va_page, mmu_translation_t *out, bool *cacheable_out) {
    walk_detail_t w = mmu_walk(cpu, va_page, MMU_ACCESS_EXEC);
    *out = w.res;
    *cacheable_out = !w.is_device;
    return w.ok;
}

bool mmu_resolve_va_pa(vcpu_t *cpu, uint64_t va_page, uint64_t *pa_out) {
    const struct emu *vm = cpu->vm;
    uintptr_t hva;
    if (mmu_tlb_lookup_aligned(cpu->tlb[SOFTTLB_READ], cpu->tlb_asid_salt, va_page, &hva)) {
        *pa_out = vm->ram_pa + (hva - (uintptr_t)vm->ram);
        return true;
    }
    walk_detail_t w = mmu_walk(cpu, va_page, MMU_ACCESS_RESOLVE);
    *pa_out = w.res.pa;
    return w.ok;
}

void vcpu_raise_abort(vcpu_t *cpu, uint64_t va, const mmu_translation_t *tr, bool is_write, uint64_t elr,
                      bool fetch) {
    uint32_t fsc = tr ? tr->fault_fsc : 0x21U;
    uint32_t ec = fetch ? 0x20U : 0x24U;
    vcpu_raise_exception(cpu, (ec << 26) | (1U << 25) | (!fetch && is_write ? 1U << 6 : 0U) | fsc, va, elr);
}

static bool mmu_data_page(vcpu_t *cpu, uint64_t va, bool write, bool unaligned, uintptr_t *hva_out) {
    walk_detail_t w = mmu_walk(cpu, va, write ? MMU_ACCESS_WRITE : MMU_ACCESS_READ);
    if (!w.ok || (unaligned && w.is_device)) {
        vcpu_raise_abort(cpu, va, w.ok ? NULL : &w.res, write, cpu->pc, false);
        return false;
    }
    mmu_tlb_fill(cpu, &w);
    *hva_out = w.res.hva;
    return true;
}

bool mmu_read_slow_n(vcpu_t *cpu, uint64_t va, uint32_t size, void *out) {
    bool unaligned = (va & (size - 1U)) != 0;
    uint32_t first = (uint32_t)(EMU_PAGE_SIZE - (va & EMU_PAGE_MASK));
    uintptr_t hva;
    if (!mmu_data_page(cpu, va, false, unaligned, &hva)) {
        return false;
    }
    if (first < size) {
        uintptr_t hva2;
        if (!mmu_data_page(cpu, va + first, false, true, &hva2)) {
            return false;
        }
        memcpy(out, (const void *)hva, first);
        memcpy((uint8_t *)out + first, (const void *)hva2, size - first);
        return true;
    }
    if (!unaligned) {
        switch (size) {
        case 1: *(uint8_t *)out = __atomic_load_n((const uint8_t *)hva, __ATOMIC_RELAXED); return true;
        case 2: *(uint16_t *)out = __atomic_load_n((const uint16_t *)hva, __ATOMIC_RELAXED); return true;
        case 4: *(uint32_t *)out = __atomic_load_n((const uint32_t *)hva, __ATOMIC_RELAXED); return true;
        case 8: *(uint64_t *)out = __atomic_load_n((const uint64_t *)hva, __ATOMIC_RELAXED); return true;
        default: break;
        }
    }
    memcpy(out, (const void *)hva, size);
    return true;
}

bool mmu_write_slow_n(vcpu_t *cpu, uint64_t va, uint32_t size, const void *in) {
    bool unaligned = (va & (size - 1U)) != 0;
    uint32_t first = (uint32_t)(EMU_PAGE_SIZE - (va & EMU_PAGE_MASK));
    uintptr_t hva;
    if (!mmu_data_page(cpu, va, true, unaligned, &hva)) {
        return false;
    }
    if (first < size) {
        uintptr_t hva2;
        if (!mmu_data_page(cpu, va + first, true, true, &hva2)) {
            return false;
        }
        memcpy((void *)hva, in, first);
        memcpy((void *)hva2, (const uint8_t *)in + first, size - first);
        return true;
    }
    if (!unaligned) {
        switch (size) {
        case 1: __atomic_store_n((uint8_t *)hva, *(const uint8_t *)in, __ATOMIC_RELAXED); return true;
        case 2: __atomic_store_n((uint16_t *)hva, *(const uint16_t *)in, __ATOMIC_RELAXED); return true;
        case 4: __atomic_store_n((uint32_t *)hva, *(const uint32_t *)in, __ATOMIC_RELAXED); return true;
        case 8: __atomic_store_n((uint64_t *)hva, *(const uint64_t *)in, __ATOMIC_RELAXED); return true;
        default: break;
        }
    }
    memcpy((void *)hva, in, size);
    return true;
}

bool mmu_read_pair_64_slow(vcpu_t *cpu, uint64_t va, uint64_t *out1, uint64_t *out2) {
    if ((va & 7ULL) != 0 || (va & EMU_PAGE_MASK) > EMU_PAGE_SIZE - 16U) {
        return mmu_read_slow_n(cpu, va, 8, out1) && mmu_read_slow_n(cpu, va + 8ULL, 8, out2);
    }
    uintptr_t hva;
    if (!mmu_data_page(cpu, va, false, false, &hva)) {
        return false;
    }
    __asm__ volatile("ldp %0, %1, [%2]" : "=r"(*out1), "=r"(*out2) : "r"(hva) : "memory");
    return true;
}

bool mmu_write_pair_64_slow(vcpu_t *cpu, uint64_t va, uint64_t val1, uint64_t val2) {
    if ((va & 7ULL) != 0 || (va & EMU_PAGE_MASK) > EMU_PAGE_SIZE - 16U) {
        return mmu_write_slow_n(cpu, va, 8, &val1) && mmu_write_slow_n(cpu, va + 8ULL, 8, &val2);
    }
    uintptr_t hva;
    if (!mmu_data_page(cpu, va, true, false, &hva)) {
        return false;
    }
    __asm__ volatile("stp %0, %1, [%2]" : : "r"(val1), "r"(val2), "r"(hva) : "memory");
    return true;
}
