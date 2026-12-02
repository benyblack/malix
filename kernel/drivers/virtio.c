#include "virtio.h"
#include "arch.h"
#include "gic.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"

/* Default QEMU virt VirtIO-MMIO slot geometry */
#define QEMU_VIRTIO_BASE   0x0A000000UL
#define QEMU_VIRTIO_STRIDE 0x00000200UL
#define QEMU_VIRTIO_COUNT  32U
#define QEMU_VIRTIO_IRQ0   48U

static struct virtio_dev devs[VIRTIO_MAX_DEVS];
static uint32_t          num_devs;

static inline void mb(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t virtio_read32(struct virtio_dev *dev, uintptr_t off) {
    return mmio_read32(dev->base + off);
}

void virtio_write32(struct virtio_dev *dev, uintptr_t off, uint32_t val) {
    mmio_write32(dev->base + off, val);
}

uint8_t virtio_cfg_read8(struct virtio_dev *dev, uintptr_t off) {
    return *(volatile uint8_t *)(dev->base + VIRTIO_MMIO_CONFIG + off);
}

uint32_t virtio_cfg_read32(struct virtio_dev *dev, uintptr_t off) {
    return mmio_read32(dev->base + VIRTIO_MMIO_CONFIG + off);
}

uint64_t virtio_cfg_read64(struct virtio_dev *dev, uintptr_t off) {
    uint64_t lo = mmio_read32(dev->base + VIRTIO_MMIO_CONFIG + off);
    uint64_t hi = mmio_read32(dev->base + VIRTIO_MMIO_CONFIG + off + 4UL);
    return lo | (hi << 32);
}

void virtio_probe_all(void) {
    memset(devs, 0, sizeof(devs));
    num_devs = 0;

    for (uint32_t i = 0; i < QEMU_VIRTIO_COUNT && num_devs < VIRTIO_MAX_DEVS; i++) {
        uint64_t pa = QEMU_VIRTIO_BASE + (uint64_t)i * QEMU_VIRTIO_STRIDE;
        uintptr_t va = PHYS_TO_VIRT(pa);

        uint32_t magic = mmio_read32(va + VIRTIO_MMIO_MAGIC_VALUE);
        if (magic != VIRTIO_MMIO_MAGIC) {
            continue;
        }
        uint32_t ver = mmio_read32(va + VIRTIO_MMIO_VERSION);
        uint32_t did = mmio_read32(va + VIRTIO_MMIO_DEVICE_ID);
        if ((ver != 1U && ver != 2U) || did == 0U) {
            continue;
        }

        struct virtio_dev *d = &devs[num_devs++];
        d->base      = va;
        d->phys_base = pa;
        d->irq       = QEMU_VIRTIO_IRQ0 + i;
        d->version   = ver;
        d->device_id = did;
        d->vendor_id = mmio_read32(va + VIRTIO_MMIO_VENDOR_ID);
        d->claimed   = false;
    }

    if (num_devs > 0) {
        kprintf("[virtio] discovered %u MMIO device(s)\n", num_devs);
    }
}

struct virtio_dev *virtio_find_device(uint32_t device_id) {
    for (uint32_t i = 0; i < num_devs; i++) {
        if (!devs[i].claimed && devs[i].device_id == device_id) {
            devs[i].claimed = true;
            return &devs[i];
        }
    }
    return NULL;
}

void virtio_register_irq(struct virtio_dev *dev, virtio_irq_fn fn, void *ctx) {
    if (!dev) {
        return;
    }
    dev->irq_handler = fn;
    dev->irq_ctx = ctx;
    if (dev->irq > 0) {
        gic_enable_irq(dev->irq);
    }
}

bool virtio_handle_irq(uint32_t irq) {
    for (uint32_t i = 0; i < num_devs; i++) {
        if (devs[i].irq == irq) {
            uint32_t isr = virtio_read32(&devs[i], VIRTIO_MMIO_INTERRUPT_STATUS);
            if (isr != 0) {
                virtio_write32(&devs[i], VIRTIO_MMIO_INTERRUPT_ACK, isr);
            }
            if (devs[i].irq_handler) {
                devs[i].irq_handler(devs[i].irq_ctx);
            }
            return true;
        }
    }
    return false;
}

int virtio_dev_reset_and_negotiate(struct virtio_dev *dev, uint64_t req_features,
                                   uint64_t *accepted_out) {
    if (!dev) {
        return -EINVAL;
    }

    /* Reset device */
    virtio_write32(dev, VIRTIO_MMIO_STATUS, 0);
    mb();

    uint32_t status = VIRTIO_STATUS_ACKNOWLEDGE;
    virtio_write32(dev, VIRTIO_MMIO_STATUS, status);
    status |= VIRTIO_STATUS_DRIVER;
    virtio_write32(dev, VIRTIO_MMIO_STATUS, status);

    if (dev->version == 1U) {
        /* Legacy v1: 32-bit feature word + guest page size */
        uint32_t host_feat = virtio_read32(dev, VIRTIO_MMIO_DEVICE_FEATURES);
        uint32_t acc = host_feat & (uint32_t)req_features;
        virtio_write32(dev, VIRTIO_MMIO_DRIVER_FEATURES, acc);
        virtio_write32(dev, VIRTIO_MMIO_GUEST_PAGE_SIZE, PAGE_SIZE);
        if (accepted_out) {
            *accepted_out = (uint64_t)acc;
        }
        return 0;
    }

    /* Modern v2: 64-bit feature negotiation + VIRTIO_F_VERSION_1 (bit 32) */
    virtio_write32(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    uint64_t lo = virtio_read32(dev, VIRTIO_MMIO_DEVICE_FEATURES);
    virtio_write32(dev, VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    uint64_t hi = virtio_read32(dev, VIRTIO_MMIO_DEVICE_FEATURES);
    uint64_t host_feat = lo | (hi << 32);

    uint64_t want = (req_features | (1UL << 32)) & host_feat;
    virtio_write32(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    virtio_write32(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)(want & 0xFFFFFFFFUL));
    virtio_write32(dev, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    virtio_write32(dev, VIRTIO_MMIO_DRIVER_FEATURES, (uint32_t)(want >> 32));

    status |= VIRTIO_STATUS_FEATURES_OK;
    virtio_write32(dev, VIRTIO_MMIO_STATUS, status);
    mb();

    if (!(virtio_read32(dev, VIRTIO_MMIO_STATUS) & VIRTIO_STATUS_FEATURES_OK)) {
        virtio_write32(dev, VIRTIO_MMIO_STATUS, VIRTIO_STATUS_FAILED);
        return -EIO;
    }

    if (accepted_out) {
        *accepted_out = want;
    }
    return 0;
}

void virtio_dev_set_driver_ok(struct virtio_dev *dev) {
    uint32_t status = virtio_read32(dev, VIRTIO_MMIO_STATUS);
    virtio_write32(dev, VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_DRIVER_OK);
    mb();
}

int virtio_queue_init(struct virtio_dev *dev, struct virtqueue *vq, uint32_t qidx) {
    memset(vq, 0, sizeof(*vq));
    vq->qidx = qidx;

    virtio_write32(dev, VIRTIO_MMIO_QUEUE_SEL, qidx);
    uint32_t max_q = virtio_read32(dev, VIRTIO_MMIO_QUEUE_NUM_MAX);
    if (max_q == 0U) {
        return -ENOENT;
    }
    vq->size = (max_q < VIRTQ_SIZE) ? max_q : VIRTQ_SIZE;

    /* Allocate 2 contiguous zeroed pages: page 0 = desc + avail, page 1 = used */
    void *mem = palloc_contiguous(2);
    if (!mem) {
        return -ENOMEM;
    }
    memset(mem, 0, 2UL * PAGE_SIZE);

    vq->mem   = mem;
    vq->desc  = (struct virtq_desc *)mem;
    vq->avail = (struct virtq_avail *)((uint8_t *)mem + vq->size * sizeof(struct virtq_desc));
    vq->used  = (struct virtq_used *)((uint8_t *)mem + PAGE_SIZE);
    vq->last_used_idx = 0;
    vq->num_free = (uint16_t)vq->size;

    virtio_write32(dev, VIRTIO_MMIO_QUEUE_NUM, vq->size);

    if (dev->version == 1U) {
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_ALIGN, PAGE_SIZE);
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_PFN, (uint32_t)(VIRT_TO_PHYS(mem) >> PAGE_SHIFT));
    } else {
        uint64_t desc_pa  = VIRT_TO_PHYS(vq->desc);
        uint64_t avail_pa = VIRT_TO_PHYS(vq->avail);
        uint64_t used_pa  = VIRT_TO_PHYS(vq->used);

        virtio_write32(dev, VIRTIO_MMIO_QUEUE_DESC_LOW,    (uint32_t)(desc_pa & 0xFFFFFFFFUL));
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_DESC_HIGH,   (uint32_t)(desc_pa >> 32));
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_DRIVER_LOW,  (uint32_t)(avail_pa & 0xFFFFFFFFUL));
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_DRIVER_HIGH, (uint32_t)(avail_pa >> 32));
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_DEVICE_LOW,  (uint32_t)(used_pa & 0xFFFFFFFFUL));
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_DEVICE_HIGH, (uint32_t)(used_pa >> 32));
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_READY, 1U);
    }
    mb();
    return 0;
}

int virtq_alloc_desc(struct virtqueue *vq) {
    for (uint32_t i = 0; i < vq->size; i++) {
        if (!vq->in_use[i]) {
            vq->in_use[i] = true;
            vq->num_free--;
            vq->desc[i].addr  = 0;
            vq->desc[i].len   = 0;
            vq->desc[i].flags = 0;
            vq->desc[i].next  = 0;
            return (int)i;
        }
    }
    return -1;
}

void virtq_free_chain(struct virtqueue *vq, uint16_t head) {
    uint16_t idx = head;
    for (uint32_t guard = 0; guard < vq->size; guard++) {
        if (idx >= vq->size || !vq->in_use[idx]) {
            break;
        }
        uint16_t flags = vq->desc[idx].flags;
        uint16_t next  = vq->desc[idx].next;
        vq->in_use[idx] = false;
        vq->num_free++;
        if (!(flags & VIRTQ_DESC_F_NEXT)) {
            break;
        }
        idx = next;
    }
}

void virtq_submit(struct virtio_dev *dev, struct virtqueue *vq, uint16_t head) {
    uint16_t slot = vq->avail->idx % (uint16_t)vq->size;
    vq->avail->ring[slot] = head;
    mb();
    vq->avail->idx++;
    mb();
    virtio_write32(dev, VIRTIO_MMIO_QUEUE_NOTIFY, vq->qidx);
}

bool virtq_poll_used(struct virtqueue *vq, uint16_t *id_out, uint32_t *len_out) {
    mb();
    if (vq->last_used_idx == vq->used->idx) {
        return false;
    }
    uint16_t slot = vq->last_used_idx % (uint16_t)vq->size;
    struct virtq_used_elem e = vq->used->ring[slot];
    vq->last_used_idx++;
    if (id_out) {
        *id_out = (uint16_t)e.id;
    }
    if (len_out) {
        *len_out = e.len;
    }
    return true;
}
