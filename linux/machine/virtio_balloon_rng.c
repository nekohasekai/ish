#include "internal.h"

#include <stdlib.h>

enum : uint64_t {
    VIRTIO_BALLOON_F_REPORTING = 1ULL << 5,
};

enum {
    VIRTIO_RNG_QUEUE_SIZE = 64,
    VIRTIO_RNG_MAX_IOV = 64,

    VIRTIO_BALLOON_VQ_REPORTING = 2,
    VIRTIO_BALLOON_QUEUES = 3,
    VIRTIO_BALLOON_QUEUE_SIZE = 128,
    VIRTIO_BALLOON_MAX_IOV = 256,
};

static void rng_notify(struct virtio_dev *dev, uint32_t queue) {
    struct virtqueue *vq = &dev->queues[queue];
    uint16_t old_used = vq->used_idx;
    bool pushed = false;

    for (;;) {
        struct virtio_iov iov[VIRTIO_RNG_MAX_IOV];
        uint16_t head = 0;
        size_t count = 0;
        if (!virtqueue_pop(dev, vq, iov, VIRTIO_RNG_MAX_IOV, &head, &count)) {
            break;
        }
        uint32_t written = 0;
        for (size_t i = 0; i < count; i++) {
            if (iov[i].write && iov[i].len > 0) {
                arc4random_buf(iov[i].base, iov[i].len);
                written += (uint32_t)iov[i].len;
            }
        }
        virtqueue_push(dev, vq, head, written);
        pushed = true;
    }

    if (pushed && virtqueue_should_notify(dev, vq, old_used)) {
        virtio_raise_irq(dev, VIRTIO_MMIO_INT_VRING);
    }
}

void virtio_rng_init(struct virtio_dev *dev, struct machine *m) {
    *dev = (struct virtio_dev){
        .device_id = VIRTIO_ID_RNG,
        .num_queues = 1,
        .queue_size = VIRTIO_RNG_QUEUE_SIZE,
        .notify = rng_notify,
    };
    virtio_attach(dev, m, VIRTIO_SLOT_RNG);
}

static void balloon_notify(struct virtio_dev *dev, uint32_t queue) {
    struct virtqueue *vq = &dev->queues[queue];
    uint16_t old_used = vq->used_idx;
    bool pushed = false;

    for (;;) {
        struct virtio_iov iov[VIRTIO_BALLOON_MAX_IOV];
        uint16_t head = 0;
        size_t count = 0;
        if (!virtqueue_pop(dev, vq, iov, VIRTIO_BALLOON_MAX_IOV, &head, &count)) {
            break;
        }

        if (queue == VIRTIO_BALLOON_VQ_REPORTING) {
            struct emu_range ranges[VIRTIO_BALLOON_MAX_IOV];
            size_t range_count = 0;
            for (size_t i = 0; i < count; i++) {
                if (iov[i].write && iov[i].len > 0) {
                    uint64_t start = MACHINE_RAM_BASE + (uint64_t)((uint8_t *)iov[i].base - dev->machine->ram);
                    ranges[range_count++] = (struct emu_range){.start = start, .end = start + iov[i].len};
                }
            }
            machine_discard_ranges(dev->machine, ranges, range_count);
        }

        virtqueue_push(dev, vq, head, 0);
        pushed = true;
    }

    if (pushed && virtqueue_should_notify(dev, vq, old_used)) {
        virtio_raise_irq(dev, VIRTIO_MMIO_INT_VRING);
    }
}

void virtio_balloon_init(struct virtio_dev *dev, struct machine *m) {
    *dev = (struct virtio_dev){
        .device_id = VIRTIO_ID_BALLOON,
        .features = VIRTIO_BALLOON_F_REPORTING,
        .num_queues = VIRTIO_BALLOON_QUEUES,
        .queue_size = VIRTIO_BALLOON_QUEUE_SIZE,
        .notify = balloon_notify,
    };
    virtio_attach(dev, m, VIRTIO_SLOT_BALLOON);
}
