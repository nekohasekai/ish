#include "internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

enum : uint32_t {
    FDT_MAGIC = 0xd00dfeedU,
    FDT_VERSION = 17U,
    FDT_LAST_COMP_VERSION = 16U,
    FDT_BEGIN_NODE = 0x00000001U,
    FDT_END_NODE = 0x00000002U,
    FDT_PROP = 0x00000003U,
    FDT_END = 0x00000009U,
    FDT_PHANDLE_GIC = 1U,
    FDT_PHANDLE_L2 = 2U,
    FDT_CACHE_LINE_SIZE = 64U,
    FDT_IRQ_SPI = 0U,
    FDT_IRQ_PPI = 1U,
    FDT_IRQ_LEVEL_HIGH = 4U,
};

struct fdt_buf {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool err;
};

struct fdt_writer {
    struct fdt_buf dt_struct;
    struct fdt_buf dt_strings;
};

static void buf_reserve(struct fdt_buf *b, size_t extra) {
    if (b->err || b->len + extra <= b->cap) {
        return;
    }
    size_t new_cap = b->cap ? b->cap * 2 : 1024;
    while (new_cap < b->len + extra) {
        new_cap *= 2;
    }
    uint8_t *p = realloc(b->data, new_cap);
    if (!p) {
        b->err = true;
        return;
    }
    b->data = p;
    b->cap = new_cap;
}

static void buf_put_bytes(struct fdt_buf *b, const void *src, size_t n) {
    if (n == 0) {
        return;
    }
    buf_reserve(b, n);
    if (b->err) {
        return;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void put_be32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v >> 24);
    dst[1] = (uint8_t)(v >> 16);
    dst[2] = (uint8_t)(v >> 8);
    dst[3] = (uint8_t)v;
}

static void buf_put_be32(struct fdt_buf *b, uint32_t v) {
    uint8_t tmp[4];
    put_be32(tmp, v);
    buf_put_bytes(b, tmp, 4);
}

static void buf_align4(struct fdt_buf *b) {
    static const uint8_t zeros[4] = {0, 0, 0, 0};
    buf_put_bytes(b, zeros, (4 - (b->len & 3U)) & 3U);
}

static uint32_t fdt_intern_string(struct fdt_writer *w, const char *s) {
    size_t slen = strlen(s) + 1;
    const uint8_t *cur = w->dt_strings.data;
    size_t off = 0;
    while (off < w->dt_strings.len) {
        size_t clen = strlen((const char *)(cur + off)) + 1;
        if (clen == slen && memcmp(cur + off, s, slen) == 0) {
            return (uint32_t)off;
        }
        off += clen;
    }
    uint32_t pos = (uint32_t)w->dt_strings.len;
    buf_put_bytes(&w->dt_strings, s, slen);
    return pos;
}

static void fdt_begin_node(struct fdt_writer *w, const char *name) {
    buf_put_be32(&w->dt_struct, FDT_BEGIN_NODE);
    buf_put_bytes(&w->dt_struct, name, strlen(name) + 1);
    buf_align4(&w->dt_struct);
}

static void fdt_end_node(struct fdt_writer *w) {
    buf_put_be32(&w->dt_struct, FDT_END_NODE);
}

static void fdt_prop(struct fdt_writer *w, const char *name, const void *val, size_t len) {
    uint32_t nameoff = fdt_intern_string(w, name);
    buf_put_be32(&w->dt_struct, FDT_PROP);
    buf_put_be32(&w->dt_struct, (uint32_t)len);
    buf_put_be32(&w->dt_struct, nameoff);
    buf_put_bytes(&w->dt_struct, val, len);
    buf_align4(&w->dt_struct);
}

static void fdt_prop_string(struct fdt_writer *w, const char *name, const char *value) {
    fdt_prop(w, name, value, strlen(value) + 1);
}

static void fdt_prop_cells(struct fdt_writer *w, const char *name, const uint32_t *cells, size_t count) {
    uint8_t tmp[64];
    for (size_t i = 0; i < count; i++) {
        put_be32(tmp + i * 4, cells[i]);
    }
    fdt_prop(w, name, tmp, count * 4);
}

static void fdt_prop_u32(struct fdt_writer *w, const char *name, uint32_t v) {
    fdt_prop_cells(w, name, &v, 1);
}

static void fdt_prop_reg(struct fdt_writer *w, uint64_t addr, uint64_t size) {
    uint32_t cells[4] = {(uint32_t)(addr >> 32), (uint32_t)addr, (uint32_t)(size >> 32), (uint32_t)size};
    fdt_prop_cells(w, "reg", cells, 4);
}

static void fdt_prop_spi(struct fdt_writer *w, uint32_t spi) {
    uint32_t cells[3] = {FDT_IRQ_SPI, spi, FDT_IRQ_LEVEL_HIGH};
    fdt_prop_cells(w, "interrupts", cells, 3);
}

static uint32_t host_sysctl_u32(const char *name) {
    uint64_t value = 0;
    size_t len = sizeof(value);
    if (sysctlbyname(name, &value, &len, NULL, 0) != 0) {
        return 0;
    }
    return (uint32_t)value;
}

int fdt_build(struct machine *m) {
    uint32_t cpu_count = m->config.cpu_count;
    uint32_t l1i_size = host_sysctl_u32("hw.perflevel0.l1icachesize");
    uint32_t l1d_size = host_sysctl_u32("hw.perflevel0.l1dcachesize");
    uint32_t l2_size = host_sysctl_u32("hw.perflevel0.l2cachesize");

    struct fdt_writer w = {0};

    fdt_begin_node(&w, "");
    fdt_prop_string(&w, "compatible", "linux,dummy-virt");
    fdt_prop_string(&w, "model", "iSH");
    fdt_prop_u32(&w, "#address-cells", 2);
    fdt_prop_u32(&w, "#size-cells", 2);
    fdt_prop_u32(&w, "interrupt-parent", FDT_PHANDLE_GIC);

    fdt_begin_node(&w, "chosen");
    fdt_prop_string(&w, "bootargs", m->config.command_line);
    fdt_end_node(&w);

    fdt_begin_node(&w, "cpus");
    fdt_prop_u32(&w, "#address-cells", 1);
    fdt_prop_u32(&w, "#size-cells", 0);
    for (uint32_t i = 0; i < cpu_count; i++) {
        char name[16];
        snprintf(name, sizeof(name), "cpu@%x", i);
        fdt_begin_node(&w, name);
        fdt_prop_string(&w, "device_type", "cpu");
        fdt_prop_string(&w, "compatible", "arm,armv8");
        fdt_prop_u32(&w, "reg", i);
        if (l1i_size != 0) {
            fdt_prop_u32(&w, "i-cache-size", l1i_size);
            fdt_prop_u32(&w, "i-cache-line-size", FDT_CACHE_LINE_SIZE);
        }
        if (l1d_size != 0) {
            fdt_prop_u32(&w, "d-cache-size", l1d_size);
            fdt_prop_u32(&w, "d-cache-line-size", FDT_CACHE_LINE_SIZE);
        }
        if (l2_size != 0) {
            fdt_prop_u32(&w, "next-level-cache", FDT_PHANDLE_L2);
        }
        fdt_end_node(&w);
    }
    if (l2_size != 0) {
        fdt_begin_node(&w, "l2-cache");
        fdt_prop_string(&w, "compatible", "cache");
        fdt_prop_u32(&w, "cache-level", 2);
        fdt_prop(&w, "cache-unified", NULL, 0);
        fdt_prop_u32(&w, "cache-size", l2_size);
        fdt_prop_u32(&w, "cache-line-size", FDT_CACHE_LINE_SIZE);
        fdt_prop_u32(&w, "phandle", FDT_PHANDLE_L2);
        fdt_end_node(&w);
    }
    fdt_end_node(&w);

    fdt_begin_node(&w, "intc@8000000");
    fdt_prop_string(&w, "compatible", "arm,cortex-a15-gic");
    fdt_prop_u32(&w, "#interrupt-cells", 3);
    fdt_prop_u32(&w, "#address-cells", 2);
    fdt_prop_u32(&w, "#size-cells", 2);
    fdt_prop(&w, "interrupt-controller", NULL, 0);
    uint32_t gic_reg[8] = {
        (uint32_t)(MACHINE_GICD_BASE >> 32), (uint32_t)MACHINE_GICD_BASE,
        (uint32_t)(MACHINE_GICD_SIZE >> 32), (uint32_t)MACHINE_GICD_SIZE,
        (uint32_t)(MACHINE_GICC_BASE >> 32), (uint32_t)MACHINE_GICC_BASE,
        (uint32_t)(MACHINE_GICC_SIZE >> 32), (uint32_t)MACHINE_GICC_SIZE,
    };
    fdt_prop_cells(&w, "reg", gic_reg, 8);
    fdt_prop_u32(&w, "phandle", FDT_PHANDLE_GIC);
    fdt_end_node(&w);

    fdt_begin_node(&w, "timer");
    fdt_prop_string(&w, "compatible", "ish,timer");
    uint32_t timer_irq[3] = {FDT_IRQ_PPI, GIC_PPI_TIMER - 16, (((1U << cpu_count) - 1U) << 8) | FDT_IRQ_LEVEL_HIGH};
    fdt_prop_cells(&w, "interrupts", timer_irq, 3);
    fdt_end_node(&w);

    fdt_begin_node(&w, "host");
    fdt_prop_string(&w, "compatible", "ish,host");
    fdt_prop_spi(&w, SPI_HOST);
    fdt_end_node(&w);

    fdt_begin_node(&w, "host-net");
    fdt_prop_string(&w, "compatible", "ish,host-net");
    fdt_prop_spi(&w, SPI_HOST_NET);
    fdt_end_node(&w);

    for (uint32_t slot = 0; slot < VIRTIO_SLOT_COUNT; slot++) {
        if (!m->virtio[slot]) {
            continue;
        }
        uint64_t addr = MACHINE_VIRTIO_BASE + (uint64_t)slot * MACHINE_VIRTIO_STRIDE;
        char name[32];
        snprintf(name, sizeof(name), "virtio_mmio@%llx", (unsigned long long)addr);
        fdt_begin_node(&w, name);
        fdt_prop_string(&w, "compatible", "virtio,mmio");
        fdt_prop_reg(&w, addr, MACHINE_VIRTIO_STRIDE);
        fdt_prop_spi(&w, m->virtio[slot]->spi);
        fdt_prop(&w, "dma-coherent", NULL, 0);
        fdt_end_node(&w);
    }

    fdt_begin_node(&w, "memory@40000000");
    fdt_prop_string(&w, "device_type", "memory");
    fdt_prop_reg(&w, MACHINE_RAM_BASE, m->config.ram_size);
    fdt_end_node(&w);

    fdt_end_node(&w);
    buf_put_be32(&w.dt_struct, FDT_END);

    uint32_t rsvmap_off = 40U;
    uint32_t struct_off = rsvmap_off + 16U;
    uint32_t struct_size = (uint32_t)w.dt_struct.len;
    uint32_t strings_off = struct_off + struct_size;
    uint32_t strings_size = (uint32_t)w.dt_strings.len;
    uint32_t total_size = (strings_off + strings_size + 7U) & ~7U;

    int rc = 0;
    if (w.dt_struct.err || w.dt_strings.err) {
        rc = -ENOMEM;
    } else if (total_size > MACHINE_FDT_MAX_SIZE) {
        rc = -ENOSPC;
    } else {
        uint8_t *dst = m->ram;
        memset(dst, 0, total_size);
        uint32_t hdr[10] = {
            FDT_MAGIC, total_size, struct_off, strings_off, rsvmap_off,
            FDT_VERSION, FDT_LAST_COMP_VERSION, 0, strings_size, struct_size,
        };
        for (size_t i = 0; i < 10; i++) {
            put_be32(dst + i * 4, hdr[i]);
        }
        memcpy(dst + struct_off, w.dt_struct.data, struct_size);
        memcpy(dst + strings_off, w.dt_strings.data, strings_size);
    }
    free(w.dt_struct.data);
    free(w.dt_strings.data);
    return rc;
}
