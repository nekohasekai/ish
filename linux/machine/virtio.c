#include "internal.h"

#include <string.h>

enum : uint32_t {
    VIRTIO_MMIO_MAGIC_VALUE = 0x000,
    VIRTIO_MMIO_VERSION = 0x004,
    VIRTIO_MMIO_DEVICE_ID = 0x008,
    VIRTIO_MMIO_VENDOR_ID = 0x00c,
    VIRTIO_MMIO_DEVICE_FEATURES = 0x010,
    VIRTIO_MMIO_DEVICE_FEATURES_SEL = 0x014,
    VIRTIO_MMIO_DRIVER_FEATURES = 0x020,
    VIRTIO_MMIO_DRIVER_FEATURES_SEL = 0x024,
    VIRTIO_MMIO_QUEUE_SEL = 0x030,
    VIRTIO_MMIO_QUEUE_NUM_MAX = 0x034,
    VIRTIO_MMIO_QUEUE_NUM = 0x038,
    VIRTIO_MMIO_QUEUE_READY = 0x044,
    VIRTIO_MMIO_QUEUE_NOTIFY = 0x050,
    VIRTIO_MMIO_INTERRUPT_STATUS = 0x060,
    VIRTIO_MMIO_INTERRUPT_ACK = 0x064,
    VIRTIO_MMIO_STATUS = 0x070,
    VIRTIO_MMIO_QUEUE_DESC_LOW = 0x080,
    VIRTIO_MMIO_QUEUE_DESC_HIGH = 0x084,
    VIRTIO_MMIO_QUEUE_DRIVER_LOW = 0x090,
    VIRTIO_MMIO_QUEUE_DRIVER_HIGH = 0x094,
    VIRTIO_MMIO_QUEUE_DEVICE_LOW = 0x0a0,
    VIRTIO_MMIO_QUEUE_DEVICE_HIGH = 0x0a4,
    VIRTIO_MMIO_CONFIG = 0x100,
};

#define VIRTIO_MMIO_MAGIC 0x74726976U
#define VIRTIO_MMIO_VERSION_2 2U
#define VIRTIO_VENDOR_ISH 0x20485369U

#define VIRTIO_F_INDIRECT_DESC (1ULL << 28)
#define VIRTIO_F_RING_EVENT_IDX (1ULL << 29)
#define VIRTIO_F_VERSION_1 (1ULL << 32)

enum : uint16_t {
    VRING_DESC_F_NEXT = 1,
    VRING_DESC_F_WRITE = 2,
    VRING_DESC_F_INDIRECT = 4,
};

struct vring_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

struct vring_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
};

struct vring_used_elem {
    uint32_t id;
    uint32_t len;
};

struct vring_used {
    uint16_t flags;
    uint16_t idx;
    struct vring_used_elem ring[];
};

void virtio_attach(struct virtio_dev *dev, struct machine *m, uint32_t slot) {
    dev->machine = m;
    dev->spi = SPI_VIRTIO_BASE + slot;
    dev->features |= VIRTIO_F_VERSION_1 | VIRTIO_F_INDIRECT_DESC | VIRTIO_F_RING_EVENT_IDX;
    pthread_mutex_init(&dev->irq_lock, NULL);
    m->virtio[slot] = dev;
}

static void virtqueue_reset_state(struct virtqueue *vq) {
    atomic_store_explicit(&vq->ready, 0, memory_order_release);
    vq->num = 0;
    vq->desc_gpa = 0;
    vq->avail_gpa = 0;
    vq->used_gpa = 0;
    vq->last_avail_idx = 0;
    vq->used_idx = 0;
}

uint64_t virtio_mmio_read(struct virtio_dev *dev, uint32_t offset, uint32_t size) {
    if (offset >= VIRTIO_MMIO_CONFIG) {
        offset -= VIRTIO_MMIO_CONFIG;
        uint64_t val = 0;
        if (offset < dev->config_size) {
            uint32_t avail = dev->config_size - offset;
            memcpy(&val, (const uint8_t *)dev->config + offset, size < avail ? size : avail);
        }
        return val;
    }

    switch (offset) {
    case VIRTIO_MMIO_MAGIC_VALUE:
        return VIRTIO_MMIO_MAGIC;
    case VIRTIO_MMIO_VERSION:
        return VIRTIO_MMIO_VERSION_2;
    case VIRTIO_MMIO_DEVICE_ID:
        return dev->device_id;
    case VIRTIO_MMIO_VENDOR_ID:
        return VIRTIO_VENDOR_ISH;
    case VIRTIO_MMIO_DEVICE_FEATURES:
        if (dev->device_features_sel == 0) {
            return (uint32_t)dev->features;
        }
        if (dev->device_features_sel == 1) {
            return (uint32_t)(dev->features >> 32);
        }
        return 0;
    case VIRTIO_MMIO_QUEUE_NUM_MAX:
        return dev->queue_sel < dev->num_queues ? dev->queue_size : 0;
    case VIRTIO_MMIO_QUEUE_READY:
        return dev->queue_sel < dev->num_queues
                   ? atomic_load_explicit(&dev->queues[dev->queue_sel].ready, memory_order_acquire)
                   : 0;
    case VIRTIO_MMIO_INTERRUPT_STATUS:
        return atomic_load_explicit(&dev->interrupt_status, memory_order_acquire);
    case VIRTIO_MMIO_STATUS:
        return atomic_load_explicit(&dev->status, memory_order_acquire);
    default:
        return 0;
    }
}

void virtio_mmio_write(struct virtio_dev *dev, uint32_t offset, uint64_t val) {
    uint32_t v = (uint32_t)val;
    struct virtqueue *vq = dev->queue_sel < dev->num_queues ? &dev->queues[dev->queue_sel] : NULL;
    switch (offset) {
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL:
        dev->device_features_sel = v;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES:
        if (dev->driver_features_sel == 0) {
            dev->driver_features = (dev->driver_features & 0xFFFFFFFF00000000ULL) | (uint64_t)v;
        } else if (dev->driver_features_sel == 1) {
            dev->driver_features = (dev->driver_features & 0x00000000FFFFFFFFULL) | ((uint64_t)v << 32);
        }
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL:
        dev->driver_features_sel = v;
        break;
    case VIRTIO_MMIO_QUEUE_SEL:
        dev->queue_sel = v;
        break;
    case VIRTIO_MMIO_QUEUE_NUM:
        if (vq) {
            vq->num = v <= dev->queue_size ? v : dev->queue_size;
        }
        break;
    case VIRTIO_MMIO_QUEUE_READY:
        if (vq) {
            if (v) {
                atomic_store_explicit(&vq->ready, 1U, memory_order_release);
            } else {
                atomic_store_explicit(&vq->ready, 0, memory_order_release);
                vq->last_avail_idx = 0;
                vq->used_idx = 0;
            }
        }
        break;
    case VIRTIO_MMIO_QUEUE_NOTIFY:
        if (v < dev->num_queues && virtqueue_active(dev, &dev->queues[v])) {
            dev->notify(dev, v);
        }
        break;
    case VIRTIO_MMIO_INTERRUPT_ACK: {
        pthread_mutex_lock(&dev->irq_lock);
        uint32_t prev = atomic_fetch_and_explicit(&dev->interrupt_status, ~v, memory_order_acq_rel);
        if ((prev & ~v) == 0) {
            gic_set_spi(dev->machine, dev->spi, false);
        }
        pthread_mutex_unlock(&dev->irq_lock);
        break;
    }
    case VIRTIO_MMIO_STATUS: {
        if (v == 0) {
            atomic_store_explicit(&dev->status, 0, memory_order_release);
            for (uint32_t i = 0; i < dev->num_queues; i++) {
                atomic_store_explicit(&dev->queues[i].ready, 0, memory_order_release);
            }
            if (dev->reset) {
                dev->reset(dev);
            }
            dev->device_features_sel = 0;
            dev->driver_features_sel = 0;
            dev->driver_features = 0;
            dev->queue_sel = 0;
            pthread_mutex_lock(&dev->irq_lock);
            atomic_store_explicit(&dev->interrupt_status, 0, memory_order_release);
            gic_set_spi(dev->machine, dev->spi, false);
            pthread_mutex_unlock(&dev->irq_lock);
            for (uint32_t i = 0; i < dev->num_queues; i++) {
                virtqueue_reset_state(&dev->queues[i]);
            }
            break;
        }
        uint32_t prev_status = atomic_load_explicit(&dev->status, memory_order_acquire);
        if ((v & VIRTIO_STATUS_FEATURES_OK) && !(prev_status & VIRTIO_STATUS_FEATURES_OK)) {
            dev->driver_features &= dev->features;
            if (!(dev->driver_features & VIRTIO_F_VERSION_1)) {
                v &= ~VIRTIO_STATUS_FEATURES_OK;
            }
        }
        atomic_store_explicit(&dev->status, v, memory_order_release);
        break;
    }
    case VIRTIO_MMIO_QUEUE_DESC_LOW:
        if (vq) {
            vq->desc_gpa = (vq->desc_gpa & 0xFFFFFFFF00000000ULL) | (uint64_t)v;
        }
        break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH:
        if (vq) {
            vq->desc_gpa = (vq->desc_gpa & 0x00000000FFFFFFFFULL) | ((uint64_t)v << 32);
        }
        break;
    case VIRTIO_MMIO_QUEUE_DRIVER_LOW:
        if (vq) {
            vq->avail_gpa = (vq->avail_gpa & 0xFFFFFFFF00000000ULL) | (uint64_t)v;
        }
        break;
    case VIRTIO_MMIO_QUEUE_DRIVER_HIGH:
        if (vq) {
            vq->avail_gpa = (vq->avail_gpa & 0x00000000FFFFFFFFULL) | ((uint64_t)v << 32);
        }
        break;
    case VIRTIO_MMIO_QUEUE_DEVICE_LOW:
        if (vq) {
            vq->used_gpa = (vq->used_gpa & 0xFFFFFFFF00000000ULL) | (uint64_t)v;
        }
        break;
    case VIRTIO_MMIO_QUEUE_DEVICE_HIGH:
        if (vq) {
            vq->used_gpa = (vq->used_gpa & 0x00000000FFFFFFFFULL) | ((uint64_t)v << 32);
        }
        break;
    default:
        break;
    }
}

void virtio_raise_irq(struct virtio_dev *dev, uint32_t isr_bits) {
    pthread_mutex_lock(&dev->irq_lock);
    uint32_t old_status = atomic_fetch_or_explicit(&dev->interrupt_status, isr_bits, memory_order_release);
    if (old_status == 0) {
        gic_set_spi(dev->machine, dev->spi, true);
    }
    pthread_mutex_unlock(&dev->irq_lock);
}

static bool virtqueue_append_desc(struct virtio_dev *dev, const struct vring_desc *desc, struct virtio_iov *iov,
                                  size_t max_iov, size_t *out_cnt, size_t *in_cnt) {
    size_t total = *out_cnt + *in_cnt;
    if (total >= max_iov) {
        return false;
    }
    bool write = (desc->flags & VRING_DESC_F_WRITE) != 0;
    if (!write && *in_cnt > 0) {
        return false;
    }
    void *hva = NULL;
    if (desc->len > 0) {
        hva = machine_ram(dev->machine, desc->addr, desc->len);
        if (!hva) {
            return false;
        }
    }
    iov[total] = (struct virtio_iov){.base = hva, .len = desc->len, .write = write};
    if (write) {
        (*in_cnt)++;
    } else {
        (*out_cnt)++;
    }
    return true;
}

static bool virtqueue_fail(struct virtio_dev *dev) {
    uint32_t prev = atomic_fetch_or_explicit(&dev->status, VIRTIO_STATUS_DEVICE_NEEDS_RESET, memory_order_acq_rel);
    if (!(prev & VIRTIO_STATUS_DEVICE_NEEDS_RESET)) {
        virtio_raise_irq(dev, VIRTIO_MMIO_INT_CONFIG);
    }
    return false;
}

static struct vring_avail *avail_ring(struct virtio_dev *dev, struct virtqueue *vq) {
    return machine_ram(dev->machine, vq->avail_gpa, sizeof(struct vring_avail) + (size_t)vq->num * sizeof(uint16_t));
}

bool virtqueue_pop(struct virtio_dev *dev, struct virtqueue *vq, struct virtio_iov *iov, size_t max_iov,
                   uint16_t *head_out, size_t *count_out) {
    if (!atomic_load_explicit(&vq->ready, memory_order_acquire) || vq->num == 0 ||
        (atomic_load_explicit(&dev->status, memory_order_acquire) & VIRTIO_STATUS_DEVICE_NEEDS_RESET)) {
        return false;
    }

    struct vring_avail *avail = avail_ring(dev, vq);
    if (!avail) {
        return virtqueue_fail(dev);
    }

    uint16_t avail_idx = atomic_load_explicit((_Atomic uint16_t *)&avail->idx, memory_order_acquire);
    if (avail_idx == vq->last_avail_idx) {
        atomic_thread_fence(memory_order_seq_cst);
        avail_idx = atomic_load_explicit((_Atomic uint16_t *)&avail->idx, memory_order_acquire);
        if (avail_idx == vq->last_avail_idx) {
            return false;
        }
    }

    uint16_t head = avail->ring[vq->last_avail_idx % vq->num];
    if (head >= vq->num) {
        return virtqueue_fail(dev);
    }

    const struct vring_desc *desc_tbl =
        machine_ram(dev->machine, vq->desc_gpa, (size_t)vq->num * sizeof(struct vring_desc));
    if (!desc_tbl) {
        return virtqueue_fail(dev);
    }

    size_t out_cnt = 0;
    size_t in_cnt = 0;
    uint16_t idx = head;
    uint32_t steps = 0;

    for (;;) {
        if (steps++ >= vq->num || idx >= vq->num) {
            return virtqueue_fail(dev);
        }
        struct vring_desc d = desc_tbl[idx];

        if (d.flags & VRING_DESC_F_INDIRECT) {
            if ((d.flags & VRING_DESC_F_NEXT) || d.len == 0 || (d.len % sizeof(struct vring_desc)) != 0) {
                return virtqueue_fail(dev);
            }
            uint32_t ind_max = d.len / (uint32_t)sizeof(struct vring_desc);
            const struct vring_desc *ind_tbl = machine_ram(dev->machine, d.addr, d.len);
            if (!ind_tbl) {
                return virtqueue_fail(dev);
            }
            uint16_t ind_idx = 0;
            uint32_t ind_steps = 0;
            for (;;) {
                if (ind_steps++ >= ind_max || ind_idx >= ind_max) {
                    return virtqueue_fail(dev);
                }
                struct vring_desc id = ind_tbl[ind_idx];
                if ((id.flags & VRING_DESC_F_INDIRECT) ||
                    !virtqueue_append_desc(dev, &id, iov, max_iov, &out_cnt, &in_cnt)) {
                    return virtqueue_fail(dev);
                }
                if (!(id.flags & VRING_DESC_F_NEXT)) {
                    break;
                }
                ind_idx = id.next;
            }
            break;
        }

        if (!virtqueue_append_desc(dev, &d, iov, max_iov, &out_cnt, &in_cnt)) {
            return virtqueue_fail(dev);
        }
        if (!(d.flags & VRING_DESC_F_NEXT)) {
            break;
        }
        idx = d.next;
    }

    vq->last_avail_idx++;

    if (dev->driver_features & VIRTIO_F_RING_EVENT_IDX) {
        size_t off = sizeof(struct vring_used) + (size_t)vq->num * sizeof(struct vring_used_elem);
        uint16_t *avail_event = machine_ram(dev->machine, vq->used_gpa + off, sizeof(uint16_t));
        if (avail_event) {
            atomic_store_explicit((_Atomic uint16_t *)avail_event, vq->last_avail_idx, memory_order_seq_cst);
        }
    }

    *head_out = head;
    *count_out = out_cnt + in_cnt;
    return true;
}

void virtqueue_push(struct virtio_dev *dev, struct virtqueue *vq, uint16_t head, uint32_t len) {
    if (!atomic_load_explicit(&vq->ready, memory_order_acquire) || vq->num == 0) {
        return;
    }
    struct vring_used *used = machine_ram(dev->machine, vq->used_gpa,
                                          sizeof(struct vring_used) + (size_t)vq->num * sizeof(struct vring_used_elem));
    if (!used) {
        return;
    }
    used->ring[vq->used_idx % vq->num] = (struct vring_used_elem){.id = head, .len = len};
    vq->used_idx++;
    atomic_store_explicit((_Atomic uint16_t *)&used->idx, vq->used_idx, memory_order_release);
}

bool virtqueue_should_notify(struct virtio_dev *dev, struct virtqueue *vq, uint16_t old_used) {
    if (!atomic_load_explicit(&vq->ready, memory_order_acquire) || vq->num == 0) {
        return false;
    }
    atomic_thread_fence(memory_order_seq_cst);
    if (dev->driver_features & VIRTIO_F_RING_EVENT_IDX) {
        size_t off = sizeof(struct vring_avail) + (size_t)vq->num * sizeof(uint16_t);
        const uint16_t *used_event = machine_ram(dev->machine, vq->avail_gpa + off, sizeof(uint16_t));
        if (!used_event) {
            return true;
        }
        uint16_t ev = atomic_load_explicit((_Atomic uint16_t *)used_event, memory_order_acquire);
        uint16_t new_used = vq->used_idx;
        return (uint16_t)(new_used - ev - 1U) < (uint16_t)(new_used - old_used);
    }
    const struct vring_avail *avail = avail_ring(dev, vq);
    if (!avail) {
        return true;
    }
    uint16_t flags = atomic_load_explicit((_Atomic uint16_t *)&avail->flags, memory_order_acquire);
    return (flags & 1U) == 0;
}

bool virtqueue_has_avail(struct virtio_dev *dev, struct virtqueue *vq) {
    uint32_t status = atomic_load_explicit(&dev->status, memory_order_acquire);
    if (!atomic_load_explicit(&vq->ready, memory_order_acquire) || vq->num == 0 ||
        (status & (VIRTIO_STATUS_DRIVER_OK | VIRTIO_STATUS_DEVICE_NEEDS_RESET)) != VIRTIO_STATUS_DRIVER_OK) {
        return false;
    }
    const struct vring_avail *avail = avail_ring(dev, vq);
    if (!avail) {
        return false;
    }
    atomic_thread_fence(memory_order_seq_cst);
    return atomic_load_explicit((_Atomic uint16_t *)&avail->idx, memory_order_acquire) != vq->last_avail_idx;
}
