#ifndef LINUX_MACHINE_INTERNAL_H
#define LINUX_MACHINE_INTERNAL_H

#include "machine.h"

#include "../emu/emu.h"

#include <mach/semaphore.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    MACHINE_MAX_CPUS = 8,

    GIC_SPI_COUNT = 64,
    GIC_SPI_WORDS = GIC_SPI_COUNT / 32,
    GIC_IRQ_COUNT = 32 + GIC_SPI_COUNT,
    GIC_PPI_TIMER = 27,
    GIC_SPI_BASE = 32,

    SPI_HOST = 0,
    SPI_HOST_NET = 1,
    SPI_VIRTIO_BASE = 16,

    VIRTIO_SLOT_BLK = 0,
    VIRTIO_SLOT_BALLOON = 1,
    VIRTIO_SLOT_RNG = 2,
    VIRTIO_SLOT_COUNT = 3,
    VIRTIO_MAX_QUEUES = 3,
    VIRTIO_BLK_WORKERS = 4,

    EMU_LINE_IRQ = 1U << 0,
    EMU_LINE_STOP = 1U << 1,
    EMU_LINE_SUSPEND = 1U << 2,
};

#define MACHINE_GICD_BASE 0x08000000ULL
#define MACHINE_GICD_SIZE 0x00010000ULL
#define MACHINE_GICC_BASE 0x08010000ULL
#define MACHINE_GICC_SIZE 0x00002000ULL
#define MACHINE_VIRTIO_BASE 0x0a000000ULL
#define MACHINE_VIRTIO_STRIDE 0x00000200ULL
#define MACHINE_RAM_BASE 0x40000000ULL
#define MACHINE_FDT_MAX_SIZE 0x00010000ULL

struct machine;

struct gic_cpu {
    uint32_t ctlr;
    uint32_t pmr;
    uint32_t bpr;
    uint32_t enabled_local;
    uint32_t pending_local;
    uint32_t level_local;
    uint32_t active_local;
    uint32_t icfgr_ppi;
    uint32_t apr;
    uint8_t sgi_pending[16];
    uint8_t priority_local[32];
};

struct gic {
    pthread_mutex_t lock;
    bool enabled;
    uint32_t spi_enabled[GIC_SPI_WORDS];
    uint32_t spi_pending[GIC_SPI_WORDS];
    uint32_t spi_level[GIC_SPI_WORDS];
    uint32_t spi_active[GIC_SPI_WORDS];
    uint8_t spi_priority[GIC_SPI_COUNT];
    uint8_t spi_targets[GIC_SPI_COUNT];
    uint32_t spi_icfgr[GIC_SPI_COUNT / 16];
    struct gic_cpu cpu[MACHINE_MAX_CPUS];
};

struct timer {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    bool suspended;
    uint64_t deadlines[MACHINE_MAX_CPUS];
};

struct machine_cpu {
    struct machine *machine;
    struct emu_cpu *emu;
    uint32_t id;
    _Atomic bool online;
    uint32_t wfi_poll_ticks;
    alignas(64) _Atomic bool irq;
    _Atomic bool parked;
    _Atomic uint32_t park_seq;
    pthread_mutex_t park_lock;
    pthread_cond_t park_cond;
    _Atomic uint32_t suspended_epoch;
    semaphore_t resume_sem;
};

struct virtio_iov {
    void *base;
    size_t len;
    bool write;
};

struct virtqueue {
    uint32_t num;
    _Atomic uint32_t ready;
    uint64_t desc_gpa;
    uint64_t avail_gpa;
    uint64_t used_gpa;
    uint16_t last_avail_idx;
    uint16_t used_idx;
};

struct virtio_dev {
    uint32_t device_id;
    uint64_t features;
    const void *config;
    uint32_t config_size;
    uint32_t num_queues;
    uint32_t queue_size;
    void (*notify)(struct virtio_dev *dev, uint32_t queue);
    void (*reset)(struct virtio_dev *dev);

    struct machine *machine;
    uint32_t spi;
    _Atomic uint32_t status;
    uint32_t device_features_sel;
    uint32_t driver_features_sel;
    uint64_t driver_features;
    uint32_t queue_sel;
    struct virtqueue queues[VIRTIO_MAX_QUEUES];
    pthread_mutex_t irq_lock;
    _Atomic uint32_t interrupt_status;
};

struct __attribute__((packed)) virtio_blk_config {
    uint64_t capacity;
    uint32_t size_max;
    uint32_t seg_max;
    struct {
        uint16_t cylinders;
        uint8_t heads;
        uint8_t sectors;
    } geometry;
    uint32_t blk_size;
    struct {
        uint8_t physical_block_exp;
        uint8_t alignment_offset;
        uint16_t min_io_size;
        uint32_t opt_io_size;
    } topology;
    uint8_t writeback;
    uint8_t unused0;
    uint16_t num_queues;
    uint32_t max_discard_sectors;
    uint32_t max_discard_seg;
    uint32_t discard_sector_alignment;
    uint32_t max_write_zeroes_sectors;
    uint32_t max_write_zeroes_seg;
    uint8_t write_zeroes_may_unmap;
    uint8_t unused1[3];
};

struct virtio_blk_worker {
    struct virtio_blk *blk;
    pthread_mutex_t lock;
    pthread_cond_t work_cond;
    pthread_cond_t idle_cond;
    bool pending;
    bool busy;
};

struct virtio_blk {
    struct virtio_dev dev;
    int fd;
    bool read_only;
    struct virtio_blk_config config;
    pthread_mutex_t ring_lock;
    struct virtio_blk_worker workers[VIRTIO_BLK_WORKERS];
    _Atomic uint32_t next_worker;
    _Atomic bool dirty;
};

struct machine {
    struct machine_config config;
    uint8_t *ram;
    struct emu *emu;
    ish_kernel_machine kernel_machine;
    void *kernel;

    uint32_t wfi_poll_min;
    uint32_t wfi_poll_max;

    pthread_mutex_t state_lock;
    pthread_mutex_t suspend_lock;
    uint32_t online_count;
    bool reboot;
    _Atomic bool stopping;
    _Atomic bool suspended;
    _Atomic uint32_t suspend_epoch;
    semaphore_t suspend_ack;

    struct gic gic;
    struct timer timer;

    struct virtio_dev *virtio[VIRTIO_SLOT_COUNT];
    struct virtio_blk blk;
    struct virtio_dev balloon;
    struct virtio_dev rng;

    struct machine_cpu cpus[MACHINE_MAX_CPUS];
};

static inline void *machine_ram(struct machine *m, uint64_t pa, uint64_t size) {
    uint64_t offset = pa - MACHINE_RAM_BASE;
    if (pa < MACHINE_RAM_BASE || offset > m->config.ram_size || size > m->config.ram_size - offset) {
        return NULL;
    }
    return m->ram + offset;
}

void machine_cpu_set_irq(struct machine *m, uint32_t cpu, bool level);
void machine_cpu_wake(struct machine_cpu *cpu);
bool machine_cpu_checkpoint(struct machine_cpu *cpu);
int32_t machine_start_cpu(struct machine *m, uint32_t cpu);
void machine_stop(struct machine *m, bool reboot);
void machine_discard_ranges(struct machine *m, struct emu_range *ranges, size_t count);

extern const ish_kernel_host machine_host;

void gic_init(struct machine *m);
void gic_set_spi(struct machine *m, uint32_t spi, bool level);
void gic_set_ppi(struct machine *m, uint32_t cpu, uint32_t intid, bool level);
uint64_t gic_dist_read(struct machine *m, uint32_t cpu, uint32_t offset, uint32_t size);
void gic_dist_write(struct machine *m, uint32_t cpu, uint32_t offset, uint32_t size, uint64_t val);
uint64_t gic_cpu_read(struct machine *m, uint32_t cpu, uint32_t offset);
void gic_cpu_write(struct machine *m, uint32_t cpu, uint32_t offset, uint64_t val);

void timer_init(struct machine *m);
int timer_start(struct machine *m);
void timer_set(struct machine *m, uint32_t cpu, uint64_t deadline);
void timer_suspend(struct machine *m);
void timer_resume(struct machine *m);

int fdt_build(struct machine *m);

void virtio_attach(struct virtio_dev *dev, struct machine *m, uint32_t slot);
uint64_t virtio_mmio_read(struct virtio_dev *dev, uint32_t offset, uint32_t size);
void virtio_mmio_write(struct virtio_dev *dev, uint32_t offset, uint64_t val);
void virtio_raise_irq(struct virtio_dev *dev, uint32_t isr_bits);
bool virtqueue_pop(struct virtio_dev *dev, struct virtqueue *vq, struct virtio_iov *iov, size_t max_iov,
                   uint16_t *head_out, size_t *count_out);
void virtqueue_push(struct virtio_dev *dev, struct virtqueue *vq, uint16_t head, uint32_t len);
bool virtqueue_should_notify(struct virtio_dev *dev, struct virtqueue *vq, uint16_t old_used);
bool virtqueue_has_avail(struct virtio_dev *dev, struct virtqueue *vq);

int virtio_blk_init(struct virtio_blk *blk, struct machine *m, int fd);
int virtio_blk_start(struct virtio_blk *blk);
void virtio_blk_flush(struct virtio_blk *blk);
void virtio_balloon_init(struct virtio_dev *dev, struct machine *m);
void virtio_rng_init(struct virtio_dev *dev, struct machine *m);

enum : uint32_t {
    VIRTIO_ID_BLOCK = 2,
    VIRTIO_ID_RNG = 4,
    VIRTIO_ID_BALLOON = 5,
};

enum : uint32_t {
    VIRTIO_STATUS_DRIVER_OK = 1U << 2,
    VIRTIO_STATUS_FEATURES_OK = 1U << 3,
    VIRTIO_STATUS_DEVICE_NEEDS_RESET = 1U << 6,
};

enum : uint32_t {
    VIRTIO_MMIO_INT_VRING = 1U << 0,
    VIRTIO_MMIO_INT_CONFIG = 1U << 1,
};

static inline bool virtqueue_active(struct virtio_dev *dev, struct virtqueue *vq) {
    return atomic_load_explicit(&vq->ready, memory_order_acquire) &&
           (atomic_load_explicit(&dev->status, memory_order_acquire) & VIRTIO_STATUS_DRIVER_OK);
}

#endif
