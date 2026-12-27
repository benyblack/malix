#include "virtio_blk.h"
#include "arch.h"
#include "blkdev.h"
#include "kprintf.h"
#include "kstring.h"
#include "sleeplock.h"
#include "spinlock.h"
#include "timer.h"
#include "virtio.h"

#define VIRTIO_BLK_T_IN      0U
#define VIRTIO_BLK_T_OUT     1U
#define VIRTIO_BLK_T_FLUSH   4U

#define VIRTIO_BLK_S_OK      0U
#define VIRTIO_BLK_S_IOERR   1U
#define VIRTIO_BLK_S_UNSUPP  2U

#define BLK_BOUNCE_SECTORS   8U /* 4 KiB bounce buffer = 1 ext2 block */

/* How long one request waits for the device's answer.  The machine is often
 * a machine on a machine, and when the host is busy the answer is late: a
 * late answer is not a failed one.  (It was a count of polls, ten million,
 * which is a third of a second on a machine under emulation.) */
#define BLK_ANSWER_MS 10000ULL
/* An answer that took longer than this is said on the console. */
#define BLK_SLOW_MS   1000ULL

struct virtio_blk_req {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

/* The lock of the disk sleeps.  It is held across each request, for as long
 * as the disk takes to answer, and every other thread that asks the disk
 * gives up its CPU until that one is answered: with a spinlock each spun
 * with the interrupts off, and on a host whose disk answered one read in
 * 250 ms the machine stood still for it.  The thread that asks keeps its
 * interrupts: a timer is taken while the disk is waited for. */
static struct sleeplock      blk_lock;
static struct virtio_dev    *blk_dev;
static struct virtqueue      blk_vq;
static uint64_t              blk_capacity;
static bool                  blk_ready;
/* A request was sent that the device never answered.  It is still the
 * device's: were another sent, this one's answer would be taken for that
 * one's, and its data for that one's data.  Nothing more is asked of it. */
static bool                  blk_failed;
/* Every request sent to the disk since the boot, for `free` to say.  Counted
 * under blk_lock, which every request takes, so none is lost when two
 * filesystems ask at once */
static uint64_t              blk_reads;
static uint64_t              blk_writes;

/* Static DMA-safe buffers in direct-mapped kernel BSS */
static struct virtio_blk_req blk_req_hdr __attribute__((aligned(64)));
static uint8_t               blk_bounce[BLK_BOUNCE_SECTORS * VIRTIO_BLK_SECTOR_SIZE]
                                 __attribute__((aligned(4096)));
static volatile uint8_t      blk_status __attribute__((aligned(64)));

static inline void blk_mb(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}

/* blkdev front for the virtio-blk volume (priv unused: single device) */
static int vblk_blkdev_read(void *priv, uint64_t sector, uint32_t count,
                            void *buf) {
    (void)priv;
    return virtio_blk_read(sector, count, buf);
}

static int vblk_blkdev_write(void *priv, uint64_t sector, uint32_t count,
                             const void *buf) {
    (void)priv;
    return virtio_blk_write(sector, count, buf);
}

int virtio_blk_init(void) {
    sleeplock_init(&blk_lock, "blk_lock");
    blk_dev      = NULL;
    blk_capacity = 0;
    blk_ready    = false;
    blk_failed   = false;
    blk_reads    = 0;
    blk_writes   = 0;

    struct virtio_dev *dev = virtio_find_device(VIRTIO_DEV_BLK);
    if (!dev) {
        return -ENOENT;
    }

    int rc = virtio_dev_reset_and_negotiate(dev, 0, NULL);
    if (rc < 0) {
        kprintf("[virtio-blk] feature negotiation failed (%d)\n", rc);
        return rc;
    }

    rc = virtio_queue_init(dev, &blk_vq, 0);
    if (rc < 0) {
        kprintf("[virtio-blk] virtqueue 0 init failed (%d)\n", rc);
        return rc;
    }

    virtio_dev_set_driver_ok(dev);

    blk_dev      = dev;
    blk_capacity = virtio_cfg_read64(dev, 0);
    blk_ready    = true;

    kprintf("[virtio-blk] ready: %lu sectors (%lu KiB, v%u, irq %u)\n",
            blk_capacity,
            (blk_capacity * (uint64_t)VIRTIO_BLK_SECTOR_SIZE) / 1024UL,
            dev->version,
            dev->irq);

    /* Expose the volume through the blkdev layer and parse its MBR, if any. */
    struct blkdev *bd = blkdev_register("vblk0", blk_capacity,
                                        vblk_blkdev_read, vblk_blkdev_write,
                                        NULL);
    if (bd) {
        blkdev_scan_partitions(bd);
    }
    return 0;
}

bool virtio_blk_present(void) {
    return blk_ready;
}

uint64_t virtio_blk_capacity_sectors(void) {
    return blk_capacity;
}

static int blk_io_chunk(uint64_t sector, uint32_t count, void *buf, bool is_write) {
    size_t bytes = (size_t)count * VIRTIO_BLK_SECTOR_SIZE;

    acquire_sleep(&blk_lock);
    /* The interrupts, off since this thread came into the kernel, are taken
     * while the disk is asked: nothing of the device is touched by an
     * interrupt, and a timer is.  What they were is put back after. */
    uint64_t daif = irq_save();
    irq_enable();
    if (blk_failed) {
        irq_restore(daif);
        release_sleep(&blk_lock);
        return -EIO;
    }

    int d0 = virtq_alloc_desc(&blk_vq);
    int d1 = virtq_alloc_desc(&blk_vq);
    int d2 = virtq_alloc_desc(&blk_vq);
    if (d0 < 0 || d1 < 0 || d2 < 0) {
        if (d0 >= 0) virtq_free_chain(&blk_vq, (uint16_t)d0);
        if (d1 >= 0) virtq_free_chain(&blk_vq, (uint16_t)d1);
        if (d2 >= 0) virtq_free_chain(&blk_vq, (uint16_t)d2);
        irq_restore(daif);
        release_sleep(&blk_lock);
        return -EIO;
    }

    blk_req_hdr.type     = is_write ? VIRTIO_BLK_T_OUT : VIRTIO_BLK_T_IN;
    blk_req_hdr.reserved = 0;
    blk_req_hdr.sector   = sector;
    blk_status           = 0xFFU;

    if (is_write) {
        memcpy(blk_bounce, buf, bytes);
    }

    blk_vq.desc[d0].addr  = VIRT_TO_PHYS(&blk_req_hdr);
    blk_vq.desc[d0].len   = (uint32_t)sizeof(blk_req_hdr);
    blk_vq.desc[d0].flags = VIRTQ_DESC_F_NEXT;
    blk_vq.desc[d0].next  = (uint16_t)d1;

    blk_vq.desc[d1].addr  = VIRT_TO_PHYS(blk_bounce);
    blk_vq.desc[d1].len   = (uint32_t)bytes;
    blk_vq.desc[d1].flags = VIRTQ_DESC_F_NEXT | (is_write ? 0U : VIRTQ_DESC_F_WRITE);
    blk_vq.desc[d1].next  = (uint16_t)d2;

    blk_vq.desc[d2].addr  = VIRT_TO_PHYS(&blk_status);
    blk_vq.desc[d2].len   = 1U;
    blk_vq.desc[d2].flags = VIRTQ_DESC_F_WRITE;
    blk_vq.desc[d2].next  = 0;

    blk_mb();
    if (is_write) {
        blk_writes++;
    } else {
        blk_reads++;
    }
    virtq_submit(blk_dev, &blk_vq, (uint16_t)d0);

    bool completed = false;
    uint16_t used_id = 0;
    uint32_t used_len = 0;
    uint64_t t0 = timer_mono_ns();
    for (;;) {
        blk_mb();
        if (virtq_poll_used(&blk_vq, &used_id, &used_len)) {
            completed = true;
            break;
        }
        if (timer_mono_ns() - t0 >= BLK_ANSWER_MS * 1000000ULL) {
            break;
        }
    }
    uint64_t took_ms = (timer_mono_ns() - t0) / 1000000ULL;

    (void)virtio_ack_irq(blk_dev);

    blk_mb();
    uint8_t status = blk_status;
    if (completed) {
        virtq_free_chain(&blk_vq, (uint16_t)d0);
        if (status == VIRTIO_BLK_S_OK && !is_write) {
            memcpy(buf, blk_bounce, bytes);
        }
    } else {
        /* The request stays the device's: its descriptors are not given out again. */
        blk_failed = true;
    }

    irq_restore(daif);
    release_sleep(&blk_lock);

    if (!completed) {
        kprintf("[virtio-blk] a %s of %u sectors at %lu had no answer in %lu ms: "
                "nothing more is asked of the disk\n",
                is_write ? "write" : "read", count, sector, took_ms);
        return -EIO;
    }
    if (took_ms >= BLK_SLOW_MS) {
        kprintf("[virtio-blk] a %s of %u sectors at %lu was answered after %lu ms\n",
                is_write ? "write" : "read", count, sector, took_ms);
    }
    if (status != VIRTIO_BLK_S_OK) {
        kprintf("[virtio-blk] a %s of %u sectors at %lu was refused (status %u)\n",
                is_write ? "write" : "read", count, sector, status);
        return -EIO;
    }
    return 0;
}

int virtio_blk_read(uint64_t sector, uint32_t count, void *buf) {
    if (!blk_ready || !buf) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }
    if (sector > blk_capacity || (uint64_t)count > blk_capacity - sector) {
        return -EINVAL;
    }

    uint8_t *dst = (uint8_t *)buf;
    uint32_t rem = count;
    uint64_t cur = sector;

    while (rem > 0) {
        uint32_t chunk = (rem > BLK_BOUNCE_SECTORS) ? BLK_BOUNCE_SECTORS : rem;
        int rc = blk_io_chunk(cur, chunk, dst, false);
        if (rc < 0) {
            return rc;
        }
        cur += chunk;
        rem -= chunk;
        dst += (size_t)chunk * VIRTIO_BLK_SECTOR_SIZE;
    }
    return 0;
}

int virtio_blk_write(uint64_t sector, uint32_t count, const void *buf) {
    if (!blk_ready || !buf) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }
    if (sector > blk_capacity || (uint64_t)count > blk_capacity - sector) {
        return -EINVAL;
    }

    const uint8_t *src = (const uint8_t *)buf;
    uint32_t rem = count;
    uint64_t cur = sector;

    while (rem > 0) {
        uint32_t chunk = (rem > BLK_BOUNCE_SECTORS) ? BLK_BOUNCE_SECTORS : rem;
        int rc = blk_io_chunk(cur, chunk, (void *)src, true);
        if (rc < 0) {
            return rc;
        }
        cur += chunk;
        rem -= chunk;
        src += (size_t)chunk * VIRTIO_BLK_SECTOR_SIZE;
    }
    return 0;
}

void virtio_blk_counts(uint64_t *reads, uint64_t *writes) {
    *reads  = blk_reads;
    *writes = blk_writes;
}
