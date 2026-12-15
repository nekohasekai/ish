#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

enum : uint64_t {
    VIRTIO_BLK_F_SIZE_MAX = 1ULL << 1,
    VIRTIO_BLK_F_SEG_MAX = 1ULL << 2,
    VIRTIO_BLK_F_RO = 1ULL << 5,
    VIRTIO_BLK_F_BLK_SIZE = 1ULL << 6,
    VIRTIO_BLK_F_TOPOLOGY = 1ULL << 10,
    VIRTIO_BLK_F_DISCARD = 1ULL << 13,
    VIRTIO_BLK_F_WRITE_ZEROES = 1ULL << 14,
};

enum : uint32_t {
    VIRTIO_BLK_T_IN = 0,
    VIRTIO_BLK_T_OUT = 1,
    VIRTIO_BLK_T_GET_ID = 8,
    VIRTIO_BLK_T_DISCARD = 11,
    VIRTIO_BLK_T_WRITE_ZEROES = 13,
};

enum : uint8_t {
    VIRTIO_BLK_S_OK = 0,
    VIRTIO_BLK_S_IOERR = 1,
    VIRTIO_BLK_S_UNSUPP = 2,
};

enum {
    VIRTIO_BLK_MAX_IOV = 512,
    VIRTIO_BLK_MAX_DWZ_SEG = 256,
    VIRTIO_BLK_QUEUE_SIZE = 256,
    VIRTIO_BLK_SECTOR_SIZE = 512,
    VIRTIO_BLK_BLOCK_SIZE = 4096,
    VIRTIO_BLK_ID_BYTES = 20,
    VIRTIO_BLK_WRITE_ZEROES_UNMAP = 1,
};

struct __attribute__((packed)) virtio_blk_req_hdr {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
};

struct __attribute__((packed)) virtio_blk_dwz {
    uint64_t sector;
    uint32_t num_sectors;
    uint32_t flags;
};

static const char serial[VIRTIO_BLK_ID_BYTES] = "root";

static size_t iov_read(const struct virtio_iov *iov, size_t iov_cnt, size_t skip, void *dst, size_t len) {
    uint8_t *out = dst;
    size_t copied = 0;
    for (size_t i = 0; i < iov_cnt && copied < len; i++) {
        if (iov[i].write) {
            continue;
        }
        if (skip >= iov[i].len) {
            skip -= iov[i].len;
            continue;
        }
        size_t take = iov[i].len - skip;
        if (take > len - copied) {
            take = len - copied;
        }
        memcpy(out + copied, (const uint8_t *)iov[i].base + skip, take);
        copied += take;
        skip = 0;
    }
    return copied;
}

static void iov_write(const struct virtio_iov *iov, size_t iov_cnt, size_t skip, const void *src, size_t len) {
    const uint8_t *in = src;
    size_t copied = 0;
    for (size_t i = 0; i < iov_cnt && copied < len; i++) {
        if (!iov[i].write) {
            continue;
        }
        if (skip >= iov[i].len) {
            skip -= iov[i].len;
            continue;
        }
        size_t take = iov[i].len - skip;
        if (take > len - copied) {
            take = len - copied;
        }
        memcpy((uint8_t *)iov[i].base + skip, in + copied, take);
        copied += take;
        skip = 0;
    }
}

static size_t iov_total(const struct virtio_iov *iov, size_t iov_cnt, bool write) {
    size_t total = 0;
    for (size_t i = 0; i < iov_cnt; i++) {
        if (iov[i].write == write) {
            total += iov[i].len;
        }
    }
    return total;
}

static int iov_spans(const struct virtio_iov *iov, size_t iov_cnt, bool write, size_t skip, size_t len,
                     struct iovec *spans) {
    int used = 0;
    for (size_t i = 0; i < iov_cnt && len > 0; i++) {
        if (iov[i].write != write) {
            continue;
        }
        if (skip >= iov[i].len) {
            skip -= iov[i].len;
            continue;
        }
        size_t span = iov[i].len - skip;
        if (span > len) {
            span = len;
        }
        spans[used++] = (struct iovec){.iov_base = (uint8_t *)iov[i].base + skip, .iov_len = span};
        len -= span;
        skip = 0;
    }
    return used;
}

static int write_zeros(int fd, off_t offset, off_t length) {
    static const uint8_t zeros[65536];
    while (length > 0) {
        size_t chunk = length < (off_t)sizeof(zeros) ? (size_t)length : sizeof(zeros);
        ssize_t n = pwrite(fd, zeros, chunk, offset);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        offset += n;
        length -= n;
    }
    return 0;
}

static int punch_hole(int fd, uint64_t offset, uint64_t length) {
    struct fpunchhole ph = {
        .fp_offset = (off_t)offset,
        .fp_length = (off_t)length,
    };
    return fcntl(fd, F_PUNCHHOLE, &ph);
}

static void worker_kick(struct virtio_blk_worker *worker) {
    pthread_mutex_lock(&worker->lock);
    worker->pending = true;
    pthread_cond_signal(&worker->work_cond);
    pthread_mutex_unlock(&worker->lock);
}

static void worker_wait_idle(struct virtio_blk_worker *worker) {
    pthread_mutex_lock(&worker->lock);
    while (worker->pending || worker->busy) {
        pthread_cond_wait(&worker->idle_cond, &worker->lock);
    }
    pthread_mutex_unlock(&worker->lock);
}

static void blk_kick(struct virtio_blk *blk) {
    uint32_t next = atomic_fetch_add_explicit(&blk->next_worker, 1, memory_order_relaxed);
    worker_kick(&blk->workers[next % VIRTIO_BLK_WORKERS]);
}

static uint8_t handle_rw(struct virtio_blk *blk, uint32_t type, uint64_t sector, const struct virtio_iov *iov,
                         size_t total_iov, size_t in_total, uint32_t *written_out) {
    if (type == VIRTIO_BLK_T_OUT && blk->read_only) {
        return VIRTIO_BLK_S_IOERR;
    }
    struct iovec vecs[VIRTIO_BLK_MAX_IOV];
    size_t data_bytes;
    int vec_cnt;
    if (type == VIRTIO_BLK_T_IN) {
        data_bytes = in_total - 1;
        vec_cnt = iov_spans(iov, total_iov, true, 0, data_bytes, vecs);
    } else {
        data_bytes = iov_total(iov, total_iov, false) - sizeof(struct virtio_blk_req_hdr);
        vec_cnt = iov_spans(iov, total_iov, false, sizeof(struct virtio_blk_req_hdr), data_bytes, vecs);
    }

    if ((data_bytes % VIRTIO_BLK_SECTOR_SIZE) != 0) {
        return VIRTIO_BLK_S_IOERR;
    }
    uint64_t sectors = data_bytes / VIRTIO_BLK_SECTOR_SIZE;
    if (sector > blk->config.capacity || sectors > blk->config.capacity - sector) {
        return VIRTIO_BLK_S_IOERR;
    }
    if (data_bytes == 0) {
        return VIRTIO_BLK_S_OK;
    }

    off_t offset = (off_t)(sector * VIRTIO_BLK_SECTOR_SIZE);
    size_t done = 0;
    int idx = 0;
    while (done < data_bytes && idx < vec_cnt) {
        ssize_t n;
        do {
            n = (type == VIRTIO_BLK_T_IN) ? preadv(blk->fd, &vecs[idx], vec_cnt - idx, offset)
                                          : pwritev(blk->fd, &vecs[idx], vec_cnt - idx, offset);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            return VIRTIO_BLK_S_IOERR;
        }
        done += (size_t)n;
        offset += n;
        size_t adv = (size_t)n;
        while (idx < vec_cnt && adv >= vecs[idx].iov_len) {
            adv -= vecs[idx].iov_len;
            idx++;
        }
        if (idx < vec_cnt && adv > 0) {
            vecs[idx].iov_base = (uint8_t *)vecs[idx].iov_base + adv;
            vecs[idx].iov_len -= adv;
        }
    }

    if (type == VIRTIO_BLK_T_IN) {
        *written_out = (uint32_t)done;
    }
    return VIRTIO_BLK_S_OK;
}

static uint8_t handle_dwz(struct virtio_blk *blk, uint32_t type, const struct virtio_iov *iov, size_t total_iov) {
    if (blk->read_only) {
        return VIRTIO_BLK_S_IOERR;
    }
    size_t out_total = iov_total(iov, total_iov, false);
    if (out_total < sizeof(struct virtio_blk_req_hdr) + sizeof(struct virtio_blk_dwz)) {
        return VIRTIO_BLK_S_IOERR;
    }
    size_t payload = out_total - sizeof(struct virtio_blk_req_hdr);
    if ((payload % sizeof(struct virtio_blk_dwz)) != 0) {
        return VIRTIO_BLK_S_IOERR;
    }
    size_t segs = payload / sizeof(struct virtio_blk_dwz);
    if (segs > VIRTIO_BLK_MAX_DWZ_SEG) {
        return VIRTIO_BLK_S_IOERR;
    }

    struct virtio_blk_dwz reqs[VIRTIO_BLK_MAX_DWZ_SEG];
    iov_read(iov, total_iov, sizeof(struct virtio_blk_req_hdr), reqs, payload);

    for (size_t i = 0; i < segs; i++) {
        uint64_t sec = reqs[i].sector;
        uint64_t cnt = reqs[i].num_sectors;
        if (sec > blk->config.capacity || cnt > blk->config.capacity - sec) {
            return VIRTIO_BLK_S_IOERR;
        }
        uint64_t off = sec * VIRTIO_BLK_SECTOR_SIZE;
        uint64_t len = cnt * VIRTIO_BLK_SECTOR_SIZE;
        if (len == 0) {
            continue;
        }
        uint64_t aligned_start = (off + (VIRTIO_BLK_BLOCK_SIZE - 1)) & ~(uint64_t)(VIRTIO_BLK_BLOCK_SIZE - 1);
        uint64_t aligned_end = (off + len) & ~(uint64_t)(VIRTIO_BLK_BLOCK_SIZE - 1);
        int punched = -1;
        if (aligned_end > aligned_start &&
            (type == VIRTIO_BLK_T_DISCARD || (reqs[i].flags & VIRTIO_BLK_WRITE_ZEROES_UNMAP))) {
            punched = punch_hole(blk->fd, aligned_start, aligned_end - aligned_start);
            if (punched < 0 && type == VIRTIO_BLK_T_DISCARD && errno != ENOTSUP && errno != EINVAL &&
                errno != ENOSYS) {
                return VIRTIO_BLK_S_IOERR;
            }
        }
        if (type == VIRTIO_BLK_T_DISCARD) {
            continue;
        }
        if (punched == 0) {
            if ((aligned_start > off && write_zeros(blk->fd, (off_t)off, (off_t)(aligned_start - off)) < 0) ||
                (off + len > aligned_end &&
                 write_zeros(blk->fd, (off_t)aligned_end, (off_t)(off + len - aligned_end)) < 0)) {
                return VIRTIO_BLK_S_IOERR;
            }
        } else if (write_zeros(blk->fd, (off_t)off, (off_t)len) < 0) {
            return VIRTIO_BLK_S_IOERR;
        }
    }
    return VIRTIO_BLK_S_OK;
}

static void blk_run(struct virtio_blk *blk) {
    struct virtio_dev *dev = &blk->dev;
    struct virtqueue *vq = &dev->queues[0];
    if (!virtqueue_active(dev, vq)) {
        return;
    }

    for (;;) {
        struct virtio_iov iov[VIRTIO_BLK_MAX_IOV];
        uint16_t head = 0;
        size_t total_iov = 0;
        pthread_mutex_lock(&blk->ring_lock);
        bool popped = virtqueue_pop(dev, vq, iov, VIRTIO_BLK_MAX_IOV, &head, &total_iov);
        bool more = popped && virtqueue_has_avail(dev, vq);
        pthread_mutex_unlock(&blk->ring_lock);
        if (!popped) {
            break;
        }
        if (more) {
            blk_kick(blk);
        }

        struct virtio_blk_req_hdr hdr = {0};
        uint8_t status = VIRTIO_BLK_S_IOERR;
        uint32_t data_written = 0;

        size_t in_total = iov_total(iov, total_iov, true);
        if (iov_read(iov, total_iov, 0, &hdr, sizeof(hdr)) == sizeof(hdr) && in_total >= 1) {
            switch (hdr.type) {
            case VIRTIO_BLK_T_IN:
                status = handle_rw(blk, hdr.type, hdr.sector, iov, total_iov, in_total, &data_written);
                break;
            case VIRTIO_BLK_T_OUT:
                status = handle_rw(blk, hdr.type, hdr.sector, iov, total_iov, in_total, &data_written);
                if (status == VIRTIO_BLK_S_OK) {
                    atomic_store_explicit(&blk->dirty, true, memory_order_relaxed);
                }
                break;
            case VIRTIO_BLK_T_GET_ID: {
                size_t n = in_total - 1;
                if (n > VIRTIO_BLK_ID_BYTES) {
                    n = VIRTIO_BLK_ID_BYTES;
                }
                iov_write(iov, total_iov, 0, serial, n);
                data_written = (uint32_t)n;
                status = VIRTIO_BLK_S_OK;
                break;
            }
            case VIRTIO_BLK_T_DISCARD:
            case VIRTIO_BLK_T_WRITE_ZEROES:
                status = handle_dwz(blk, hdr.type, iov, total_iov);
                if (status == VIRTIO_BLK_S_OK) {
                    atomic_store_explicit(&blk->dirty, true, memory_order_relaxed);
                }
                break;
            default:
                status = VIRTIO_BLK_S_UNSUPP;
                break;
            }
        }

        if (in_total >= 1) {
            iov_write(iov, total_iov, in_total - 1, &status, 1);
        }
        pthread_mutex_lock(&blk->ring_lock);
        uint16_t old_used = vq->used_idx;
        virtqueue_push(dev, vq, head, data_written + (in_total >= 1 ? 1U : 0U));
        bool notify = virtqueue_should_notify(dev, vq, old_used);
        pthread_mutex_unlock(&blk->ring_lock);
        if (notify) {
            virtio_raise_irq(dev, VIRTIO_MMIO_INT_VRING);
        }
    }
}

static void *worker_main(void *arg) {
    struct virtio_blk_worker *worker = arg;
    pthread_mutex_lock(&worker->lock);
    for (;;) {
        while (!worker->pending) {
            pthread_cond_wait(&worker->work_cond, &worker->lock);
        }
        worker->pending = false;
        worker->busy = true;
        pthread_mutex_unlock(&worker->lock);

        blk_run(worker->blk);

        pthread_mutex_lock(&worker->lock);
        worker->busy = false;
        if (!worker->pending) {
            pthread_cond_broadcast(&worker->idle_cond);
        }
    }
    return NULL;
}

static void wait_idle(struct virtio_blk *blk) {
    for (uint32_t i = 0; i < VIRTIO_BLK_WORKERS; i++) {
        worker_wait_idle(&blk->workers[i]);
    }
}

static void blk_notify(struct virtio_dev *dev, uint32_t) {
    blk_kick((struct virtio_blk *)dev);
}

static void blk_reset(struct virtio_dev *dev) {
    wait_idle((struct virtio_blk *)dev);
}

int virtio_blk_init(struct virtio_blk *blk, struct machine *m, int fd) {
    struct stat st;
    if (fstat(fd, &st) < 0) {
        return -errno;
    }
    blk->fd = fd;
    blk->read_only = (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY;
    blk->config = (struct virtio_blk_config){
        .capacity = (uint64_t)(st.st_size / VIRTIO_BLK_SECTOR_SIZE),
        .size_max = 1U << 20,
        .seg_max = VIRTIO_BLK_MAX_IOV - 2,
        .blk_size = VIRTIO_BLK_BLOCK_SIZE,
        .topology.min_io_size = 1,
        .num_queues = 1,
        .max_discard_sectors = 0x200000U,
        .max_discard_seg = VIRTIO_BLK_MAX_DWZ_SEG,
        .discard_sector_alignment = VIRTIO_BLK_BLOCK_SIZE / VIRTIO_BLK_SECTOR_SIZE,
        .max_write_zeroes_sectors = 0x200000U,
        .max_write_zeroes_seg = VIRTIO_BLK_MAX_DWZ_SEG,
        .write_zeroes_may_unmap = 1,
    };
    pthread_mutex_init(&blk->ring_lock, NULL);
    for (uint32_t i = 0; i < VIRTIO_BLK_WORKERS; i++) {
        struct virtio_blk_worker *worker = &blk->workers[i];
        worker->blk = blk;
        pthread_mutex_init(&worker->lock, NULL);
        pthread_cond_init(&worker->work_cond, NULL);
        pthread_cond_init(&worker->idle_cond, NULL);
    }
    blk->dev = (struct virtio_dev){
        .device_id = VIRTIO_ID_BLOCK,
        .features = VIRTIO_BLK_F_SIZE_MAX | VIRTIO_BLK_F_SEG_MAX | VIRTIO_BLK_F_BLK_SIZE | VIRTIO_BLK_F_TOPOLOGY |
                    (blk->read_only ? VIRTIO_BLK_F_RO : VIRTIO_BLK_F_DISCARD | VIRTIO_BLK_F_WRITE_ZEROES),
        .config = &blk->config,
        .config_size = sizeof(blk->config),
        .num_queues = 1,
        .queue_size = VIRTIO_BLK_QUEUE_SIZE,
        .notify = blk_notify,
        .reset = blk_reset,
    };
    virtio_attach(&blk->dev, m, VIRTIO_SLOT_BLK);
    return 0;
}

int virtio_blk_start(struct virtio_blk *blk) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = 0;
    for (uint32_t i = 0; i < VIRTIO_BLK_WORKERS && rc == 0; i++) {
        pthread_t thread;
        rc = pthread_create(&thread, &attr, worker_main, &blk->workers[i]);
    }
    pthread_attr_destroy(&attr);
    return -rc;
}

void virtio_blk_flush(struct virtio_blk *blk) {
    wait_idle(blk);
    if (atomic_exchange_explicit(&blk->dirty, false, memory_order_acq_rel) &&
        fcntl(blk->fd, F_BARRIERFSYNC) != 0 && fsync(blk->fd) != 0) {
        atomic_store_explicit(&blk->dirty, true, memory_order_relaxed);
    }
}
