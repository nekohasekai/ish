#include "internal.h"

enum : uint32_t {
    GIC_SPURIOUS_IRQ = 1023,
    GIC_IDLE_PRIO = 0xff,
    GIC_PRIO_SHIFT = 3,
    GICC_CTLR_EOIMODE = 1U << 9,
    GICD_BANK_BYTES = 4 * (1 + GIC_SPI_WORDS),
};

static uint32_t running_prio(uint32_t apr) {
    return apr ? (uint32_t)__builtin_ctz(apr) << GIC_PRIO_SHIFT : GIC_IDLE_PRIO;
}

static uint32_t highest_pending_locked(const struct gic *g, uint32_t cpu_id, uint32_t *prio_out) {
    const struct gic_cpu *c = &g->cpu[cpu_id];
    uint32_t best_id = GIC_SPURIOUS_IRQ;
    uint32_t best_prio = GIC_IDLE_PRIO;

    if (!g->enabled) {
        *prio_out = best_prio;
        return GIC_SPURIOUS_IRQ;
    }

    uint32_t eff_local = c->pending_local & 0x0000ffffU;
    for (uint32_t id = 16; id < 32; id++) {
        uint32_t bit = 1U << id;
        bool edge = ((c->icfgr_ppi >> ((id - 16U) * 2U + 1U)) & 1U) != 0;
        if (edge ? ((c->pending_local & bit) != 0) : (((c->pending_local | c->level_local) & bit) != 0)) {
            eff_local |= bit;
        }
    }

    uint32_t cand = eff_local & c->enabled_local & ~c->active_local;
    while (cand) {
        uint32_t id = (uint32_t)__builtin_ctz(cand);
        cand &= cand - 1;
        uint32_t p = c->priority_local[id];
        if (p < best_prio) {
            best_prio = p;
            best_id = id;
        }
    }

    uint8_t cpu_mask = (uint8_t)(1U << cpu_id);
    for (uint32_t w = 0; w < GIC_SPI_WORDS; w++) {
        uint32_t maybe = (g->spi_pending[w] | g->spi_level[w]) & g->spi_enabled[w] & ~g->spi_active[w];
        while (maybe) {
            uint32_t bit = (uint32_t)__builtin_ctz(maybe);
            maybe &= maybe - 1;
            uint32_t idx = w * 32U + bit;
            if ((g->spi_targets[idx] & cpu_mask) == 0) {
                continue;
            }
            bool edge = ((g->spi_icfgr[idx / 16U] >> ((idx % 16U) * 2U + 1U)) & 1U) != 0;
            bool pend = edge ? ((g->spi_pending[w] & (1U << bit)) != 0)
                             : (((g->spi_pending[w] | g->spi_level[w]) & (1U << bit)) != 0);
            if (!pend) {
                continue;
            }
            uint32_t p = g->spi_priority[idx];
            if (p < best_prio) {
                best_prio = p;
                best_id = GIC_SPI_BASE + idx;
            }
        }
    }

    *prio_out = best_prio;
    return best_id;
}

static void update_cpu_locked(struct machine *m, uint32_t cpu_id) {
    struct gic *g = &m->gic;
    struct gic_cpu *c = &g->cpu[cpu_id];
    uint32_t best_prio = GIC_IDLE_PRIO;
    uint32_t best_id = GIC_SPURIOUS_IRQ;

    if (g->enabled && (c->ctlr & 1U)) {
        best_id = highest_pending_locked(g, cpu_id, &best_prio);
        uint32_t run_prio = running_prio(c->apr);
        uint32_t limit = c->pmr < run_prio ? c->pmr : run_prio;
        if (best_id >= GIC_IRQ_COUNT || best_prio >= limit) {
            best_id = GIC_SPURIOUS_IRQ;
        }
    }
    machine_cpu_set_irq(m, cpu_id, best_id < GIC_IRQ_COUNT);
}

static void update_all_locked(struct machine *m) {
    for (uint32_t i = 0; i < m->config.cpu_count; i++) {
        update_cpu_locked(m, i);
    }
}

static void deactivate_locked(struct machine *m, uint32_t cpu_id, uint32_t id) {
    struct gic *g = &m->gic;
    if (id < 32U) {
        g->cpu[cpu_id].active_local &= ~(1U << id);
        update_cpu_locked(m, cpu_id);
    } else if (id < GIC_IRQ_COUNT) {
        uint32_t idx = id - GIC_SPI_BASE;
        g->spi_active[idx / 32U] &= ~(1U << (idx % 32U));
        update_all_locked(m);
    }
}

void gic_init(struct machine *m) {
    struct gic *g = &m->gic;
    pthread_mutex_init(&g->lock, NULL);
    for (uint32_t i = 0; i < GIC_SPI_COUNT; i++) {
        g->spi_targets[i] = 0x01;
    }
    for (uint32_t c = 0; c < MACHINE_MAX_CPUS; c++) {
        g->cpu[c].enabled_local = 0x0000ffffU;
    }
}

void gic_set_spi(struct machine *m, uint32_t spi, bool level) {
    struct gic *g = &m->gic;
    uint32_t w = spi / 32U;
    uint32_t bit = 1U << (spi % 32U);

    pthread_mutex_lock(&g->lock);
    if (((g->spi_level[w] & bit) != 0) != level) {
        if (level) {
            g->spi_level[w] |= bit;
            g->spi_pending[w] |= bit;
        } else {
            g->spi_level[w] &= ~bit;
        }
        update_all_locked(m);
    }
    pthread_mutex_unlock(&g->lock);
}

void gic_set_ppi(struct machine *m, uint32_t cpu, uint32_t intid, bool level) {
    struct gic *g = &m->gic;
    struct gic_cpu *c = &g->cpu[cpu];
    uint32_t bit = 1U << intid;

    pthread_mutex_lock(&g->lock);
    if (((c->level_local & bit) != 0) != level) {
        if (level) {
            c->level_local |= bit;
            c->pending_local |= bit;
        } else {
            c->level_local &= ~bit;
        }
        update_cpu_locked(m, cpu);
    }
    pthread_mutex_unlock(&g->lock);
}

static uint32_t read_byte_array(const struct gic *g, uint32_t cpu_id, uint32_t base_irq, uint32_t size,
                                bool is_targets) {
    uint32_t res = 0;
    for (uint32_t i = 0; i < size && i < 4; i++) {
        uint32_t irq = base_irq + i;
        uint8_t b = 0;
        if (irq < GIC_IRQ_COUNT) {
            if (is_targets) {
                b = (irq < 32U) ? (uint8_t)(1U << cpu_id) : g->spi_targets[irq - GIC_SPI_BASE];
            } else {
                b = (irq < 32U) ? g->cpu[cpu_id].priority_local[irq] : g->spi_priority[irq - GIC_SPI_BASE];
            }
        }
        res |= ((uint32_t)b << (i * 8U));
    }
    return res;
}

static void write_byte_array(struct machine *m, uint32_t cpu_id, uint32_t base_irq, uint32_t size, uint64_t val,
                             bool is_targets) {
    struct gic *g = &m->gic;
    uint8_t valid_cpus = (uint8_t)((1U << m->config.cpu_count) - 1U);
    for (uint32_t i = 0; i < size && i < 4; i++) {
        uint32_t irq = base_irq + i;
        uint8_t b = (uint8_t)((val >> (i * 8U)) & 0xffU);
        if (irq >= GIC_IRQ_COUNT) {
            continue;
        }
        if (is_targets) {
            if (irq >= 32U) {
                g->spi_targets[irq - GIC_SPI_BASE] = (uint8_t)(b & valid_cpus);
            }
        } else if (irq < 32U) {
            g->cpu[cpu_id].priority_local[irq] = b;
        } else {
            g->spi_priority[irq - GIC_SPI_BASE] = b;
        }
    }
}

uint64_t gic_dist_read(struct machine *m, uint32_t cpu_id, uint32_t offset, uint32_t size) {
    struct gic *g = &m->gic;
    uint32_t alias = offset & ~0x80U;
    uint32_t res = 0;

    pthread_mutex_lock(&g->lock);
    struct gic_cpu *c = &g->cpu[cpu_id];

    if (offset == 0x000) {
        res = g->enabled ? 1U : 0U;
    } else if (offset == 0x004) {
        res = (((m->config.cpu_count - 1U) & 7U) << 5) | ((GIC_IRQ_COUNT / 32U) - 1U);
    } else if (offset == 0x008) {
        res = 0x0200143bU;
    } else if (alias >= 0x100 && alias < 0x100 + GICD_BANK_BYTES) {
        uint32_t n = (alias - 0x100) / 4U;
        res = (n == 0) ? c->enabled_local : g->spi_enabled[n - 1U];
    } else if (alias >= 0x200 && alias < 0x200 + GICD_BANK_BYTES) {
        uint32_t n = (alias - 0x200) / 4U;
        res = (n == 0) ? (c->pending_local | c->level_local) : (g->spi_pending[n - 1U] | g->spi_level[n - 1U]);
    } else if (alias >= 0x300 && alias < 0x300 + GICD_BANK_BYTES) {
        uint32_t n = (alias - 0x300) / 4U;
        res = (n == 0) ? c->active_local : g->spi_active[n - 1U];
    } else if (offset >= 0x400 && offset < 0x400 + GIC_IRQ_COUNT) {
        res = read_byte_array(g, cpu_id, offset - 0x400, size, false);
    } else if (offset >= 0x800 && offset < 0x800 + GIC_IRQ_COUNT) {
        res = read_byte_array(g, cpu_id, offset - 0x800, size, true);
    } else if (offset >= 0xc00 && offset < 0xc00 + GIC_IRQ_COUNT / 4) {
        uint32_t n = (offset - 0xc00) / 4U;
        if (n == 0) {
            res = 0xaaaaaaaaU;
        } else if (n == 1) {
            res = c->icfgr_ppi;
        } else {
            res = g->spi_icfgr[n - 2U];
        }
    } else if (offset >= 0xf10 && offset < 0xf30) {
        uint32_t base = (offset - 0xf10) & 0xfU;
        for (uint32_t i = 0; i < size && i < 4 && base + i < 16U; i++) {
            res |= ((uint32_t)c->sgi_pending[base + i] << (i * 8U));
        }
    } else if (offset >= 0xfe0 && offset < 0x1000) {
        static const uint8_t ids[8] = {0x90, 0xb4, 0x2b, 0x00, 0x0d, 0xf0, 0x05, 0xb1};
        res = ids[(offset - 0xfe0) / 4U];
    }

    pthread_mutex_unlock(&g->lock);
    return res;
}

void gic_dist_write(struct machine *m, uint32_t cpu_id, uint32_t offset, uint32_t size, uint64_t val) {
    struct gic *g = &m->gic;
    uint32_t v = (uint32_t)val;

    pthread_mutex_lock(&g->lock);
    struct gic_cpu *c = &g->cpu[cpu_id];

    if (offset == 0x000) {
        g->enabled = (v & 1U) != 0;
        update_all_locked(m);
    } else if (offset >= 0x100 && offset < 0x100 + GICD_BANK_BYTES) {
        uint32_t n = (offset - 0x100) / 4U;
        if (n == 0) {
            c->enabled_local |= v | 0x0000ffffU;
            update_cpu_locked(m, cpu_id);
        } else {
            g->spi_enabled[n - 1U] |= v;
            update_all_locked(m);
        }
    } else if (offset >= 0x180 && offset < 0x180 + GICD_BANK_BYTES) {
        uint32_t n = (offset - 0x180) / 4U;
        if (n == 0) {
            c->enabled_local = (c->enabled_local & ~v) | 0x0000ffffU;
            update_cpu_locked(m, cpu_id);
        } else {
            g->spi_enabled[n - 1U] &= ~v;
            update_all_locked(m);
        }
    } else if (offset >= 0x200 && offset < 0x200 + GICD_BANK_BYTES) {
        uint32_t n = (offset - 0x200) / 4U;
        if (n == 0) {
            c->pending_local |= (v & 0xffff0000U);
            update_cpu_locked(m, cpu_id);
        } else {
            g->spi_pending[n - 1U] |= v;
            update_all_locked(m);
        }
    } else if (offset >= 0x280 && offset < 0x280 + GICD_BANK_BYTES) {
        uint32_t n = (offset - 0x280) / 4U;
        if (n == 0) {
            c->pending_local &= ~(v & 0xffff0000U);
            update_cpu_locked(m, cpu_id);
        } else {
            g->spi_pending[n - 1U] &= ~v;
            update_all_locked(m);
        }
    } else if (offset >= 0x300 && offset < 0x300 + GICD_BANK_BYTES) {
        uint32_t n = (offset - 0x300) / 4U;
        if (n == 0) {
            c->active_local |= v;
            update_cpu_locked(m, cpu_id);
        } else {
            g->spi_active[n - 1U] |= v;
            update_all_locked(m);
        }
    } else if (offset >= 0x380 && offset < 0x380 + GICD_BANK_BYTES) {
        uint32_t n = (offset - 0x380) / 4U;
        if (n == 0) {
            c->active_local &= ~v;
            update_cpu_locked(m, cpu_id);
        } else {
            g->spi_active[n - 1U] &= ~v;
            update_all_locked(m);
        }
    } else if (offset >= 0x400 && offset < 0x400 + GIC_IRQ_COUNT) {
        write_byte_array(m, cpu_id, offset - 0x400, size, val, false);
        update_all_locked(m);
    } else if (offset >= 0x800 && offset < 0x800 + GIC_IRQ_COUNT) {
        write_byte_array(m, cpu_id, offset - 0x800, size, val, true);
        update_all_locked(m);
    } else if (offset >= 0xc00 && offset < 0xc00 + GIC_IRQ_COUNT / 4) {
        uint32_t n = (offset - 0xc00) / 4U;
        if (n == 1) {
            c->icfgr_ppi = v & 0xaaaaaaaaU;
            update_cpu_locked(m, cpu_id);
        } else if (n >= 2) {
            g->spi_icfgr[n - 2U] = v & 0xaaaaaaaaU;
            update_all_locked(m);
        }
    } else if (offset == 0xf00) {
        uint32_t intid = v & 0xfU;
        uint32_t filter = (v >> 24) & 3U;
        uint32_t all_mask = (1U << m->config.cpu_count) - 1U;
        uint32_t targets = 0;
        if (filter == 0) {
            targets = ((v >> 16) & 0xffU) & all_mask;
        } else if (filter == 1) {
            targets = all_mask & ~(1U << cpu_id);
        } else if (filter == 2) {
            targets = (1U << cpu_id) & all_mask;
        }
        for (uint32_t t = 0; t < m->config.cpu_count; t++) {
            if (targets & (1U << t)) {
                g->cpu[t].sgi_pending[intid] |= (uint8_t)(1U << cpu_id);
                g->cpu[t].pending_local |= (1U << intid);
                update_cpu_locked(m, t);
            }
        }
    } else if (offset >= 0xf10 && offset < 0xf20) {
        uint32_t base = offset - 0xf10;
        for (uint32_t i = 0; i < size && i < 4 && base + i < 16U; i++) {
            uint8_t clr = (uint8_t)((val >> (i * 8U)) & 0xffU);
            c->sgi_pending[base + i] &= (uint8_t)~clr;
            if (c->sgi_pending[base + i] == 0) {
                c->pending_local &= ~(1U << (base + i));
            }
        }
        update_cpu_locked(m, cpu_id);
    } else if (offset >= 0xf20 && offset < 0xf30) {
        uint32_t base = offset - 0xf20;
        uint8_t all_mask = (uint8_t)((1U << m->config.cpu_count) - 1U);
        for (uint32_t i = 0; i < size && i < 4 && base + i < 16U; i++) {
            uint8_t set = (uint8_t)(((val >> (i * 8U)) & 0xffU) & all_mask);
            if (set) {
                c->sgi_pending[base + i] |= set;
                c->pending_local |= (1U << (base + i));
            }
        }
        update_cpu_locked(m, cpu_id);
    }

    pthread_mutex_unlock(&g->lock);
}

uint64_t gic_cpu_read(struct machine *m, uint32_t cpu_id, uint32_t offset) {
    struct gic *g = &m->gic;
    uint32_t res = 0;

    pthread_mutex_lock(&g->lock);
    struct gic_cpu *c = &g->cpu[cpu_id];

    switch (offset) {
    case 0x000:
        res = c->ctlr;
        break;
    case 0x004:
        res = c->pmr;
        break;
    case 0x008:
        res = c->bpr;
        break;
    case 0x00c: {
        uint32_t best_prio = GIC_IDLE_PRIO;
        uint32_t id = (c->ctlr & 1U) ? highest_pending_locked(g, cpu_id, &best_prio) : GIC_SPURIOUS_IRQ;
        uint32_t run_prio = running_prio(c->apr);
        uint32_t limit = c->pmr < run_prio ? c->pmr : run_prio;
        if (id >= GIC_IRQ_COUNT || best_prio >= limit) {
            res = GIC_SPURIOUS_IRQ;
            break;
        }
        c->apr |= 1U << (best_prio >> GIC_PRIO_SHIFT);
        if (id < 16U) {
            uint8_t srcs = c->sgi_pending[id];
            uint32_t src = srcs ? (uint32_t)__builtin_ctz(srcs) : 0U;
            c->sgi_pending[id] &= (uint8_t)~(1U << src);
            if (c->sgi_pending[id] == 0) {
                c->pending_local &= ~(1U << id);
            }
            c->active_local |= (1U << id);
            res = (src << 10) | id;
            update_cpu_locked(m, cpu_id);
        } else if (id < 32U) {
            c->pending_local &= ~(1U << id);
            c->active_local |= (1U << id);
            res = id;
            update_cpu_locked(m, cpu_id);
        } else {
            uint32_t idx = id - GIC_SPI_BASE;
            uint32_t w = idx / 32U;
            uint32_t bit = 1U << (idx % 32U);
            g->spi_pending[w] &= ~bit;
            g->spi_active[w] |= bit;
            res = id;
            update_all_locked(m);
        }
        break;
    }
    case 0x014:
        res = running_prio(c->apr);
        break;
    case 0x018: {
        uint32_t best_prio = GIC_IDLE_PRIO;
        uint32_t id = highest_pending_locked(g, cpu_id, &best_prio);
        if (id < 16U && c->sgi_pending[id]) {
            uint32_t src = (uint32_t)__builtin_ctz(c->sgi_pending[id]);
            res = (src << 10) | id;
        } else {
            res = id;
        }
        break;
    }
    case 0x0d0:
        res = c->apr;
        break;
    case 0x0fc:
        res = 0x0202143bU;
        break;
    default:
        break;
    }

    pthread_mutex_unlock(&g->lock);
    return res;
}

void gic_cpu_write(struct machine *m, uint32_t cpu_id, uint32_t offset, uint64_t val) {
    struct gic *g = &m->gic;
    uint32_t v = (uint32_t)val;

    pthread_mutex_lock(&g->lock);
    struct gic_cpu *c = &g->cpu[cpu_id];

    switch (offset) {
    case 0x000:
        c->ctlr = v & 0x201U;
        update_cpu_locked(m, cpu_id);
        break;
    case 0x004:
        c->pmr = v & 0xffU;
        update_cpu_locked(m, cpu_id);
        break;
    case 0x008:
        c->bpr = v & 7U;
        break;
    case 0x010:
        c->apr &= c->apr - 1U;
        if ((c->ctlr & GICC_CTLR_EOIMODE) == 0) {
            deactivate_locked(m, cpu_id, v & 0x3ffU);
        }
        update_cpu_locked(m, cpu_id);
        break;
    case 0x0d0:
        c->apr = v;
        update_cpu_locked(m, cpu_id);
        break;
    case 0x1000:
        deactivate_locked(m, cpu_id, v & 0x3ffU);
        break;
    default:
        break;
    }

    pthread_mutex_unlock(&g->lock);
}
