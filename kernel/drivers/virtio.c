#include "virtio.h"
#include "arch.h"
#include "board.h"
#include "gic.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "pci.h"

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
    if (dev->transport == VIRTIO_TRANSPORT_PCI) {
        if (dev->device_cfg == 0) {
            return 0;
        }
        return mmio_read8(dev->device_cfg + off);
    }
    return mmio_read8(dev->base + VIRTIO_MMIO_CONFIG + off);
}

uint16_t virtio_cfg_read16(struct virtio_dev *dev, uintptr_t off) {
    if (dev->transport == VIRTIO_TRANSPORT_PCI) {
        if (dev->device_cfg == 0) {
            return 0;
        }
        return mmio_read16(dev->device_cfg + off);
    }
    return mmio_read16(dev->base + VIRTIO_MMIO_CONFIG + off);
}

uint32_t virtio_cfg_read32(struct virtio_dev *dev, uintptr_t off) {
    if (dev->transport == VIRTIO_TRANSPORT_PCI) {
        if (dev->device_cfg == 0) {
            return 0;
        }
        return mmio_read32(dev->device_cfg + off);
    }
    return mmio_read32(dev->base + VIRTIO_MMIO_CONFIG + off);
}

uint64_t virtio_cfg_read64(struct virtio_dev *dev, uintptr_t off) {
    uintptr_t cfg_base = (dev->transport == VIRTIO_TRANSPORT_PCI)
                             ? dev->device_cfg
                             : (dev->base + VIRTIO_MMIO_CONFIG);
    if (cfg_base == 0) {
        return 0;
    }
    uint64_t lo = mmio_read32(cfg_base + off);
    uint64_t hi = mmio_read32(cfg_base + off + 4UL);
    return lo | (hi << 32);
}

uint32_t virtio_ack_irq(struct virtio_dev *dev) {
    if (!dev) {
        return 0;
    }
    if (dev->transport == VIRTIO_TRANSPORT_PCI) {
        if (dev->isr_cfg == 0) {
            return 0;
        }
        return (uint32_t)mmio_read8(dev->isr_cfg);
    }
    uint32_t isr = virtio_read32(dev, VIRTIO_MMIO_INTERRUPT_STATUS);
    if (isr != 0) {
        virtio_write32(dev, VIRTIO_MMIO_INTERRUPT_ACK, isr);
    }
    return isr;
}

static uint32_t probe_pci_devices(void) {
    if (!pci_has_ecam()) {
        return 0;
    }
    uintptr_t ecam = PHYS_TO_VIRT(g_board.pci_ecam_pa);
    uint32_t pci_found = 0;

    for (uint32_t dev = 0; dev < PCI_MAX_DEVICES && num_devs < VIRTIO_MAX_DEVS; dev++) {
        uintptr_t cfg = ecam + PCI_ECAM_DEV_OFFSET(dev);
        uint32_t id = pci_cfg_read32(cfg, PCI_REG_VENDOR_DEVICE);
        uint16_t vid = (uint16_t)(id & 0xFFFFU);
        uint16_t did = (uint16_t)(id >> 16);
        if (vid != PCI_VIRTIO_VENDOR_ID) {
            continue;
        }

        uint32_t virtio_did = 0;
        if (did >= PCI_VIRTIO_DID_MOD_BASE) {
            virtio_did = (uint32_t)(did - PCI_VIRTIO_DID_MOD_BASE);
        } else if (did >= PCI_VIRTIO_DID_TRANS_MIN && did <= PCI_VIRTIO_DID_TRANS_MAX) {
            virtio_did = (uint32_t)pci_cfg_read16(cfg, PCI_REG_SUBSYSTEM + 2U);
        } else {
            continue;
        }

        /* Console is claimed early by virtio_console_init() before mm_init() */
        if (virtio_did == 0U || virtio_did == VIRTIO_DEV_CONSOLE) {
            continue;
        }

        uint64_t bar_pa[6];
        uint64_t bar_sz[6];
        pci_assign_bars(cfg, bar_pa, bar_sz);
        pci_enable_mem_busmaster(cfg);

        struct virtio_pci_caps caps;
        if (pci_collect_virtio_caps(cfg, bar_pa, &caps) < 0) {
            continue;
        }

        struct virtio_dev *d = &devs[num_devs++];
        d->transport   = VIRTIO_TRANSPORT_PCI;
        d->base        = caps.common_cfg;
        d->phys_base   = VIRT_TO_PHYS(caps.common_cfg);
        d->irq         = pci_irq_for_dev(dev);
        d->version     = 2U;
        d->device_id   = virtio_did;
        d->vendor_id   = vid;
        d->pci_dev     = dev;
        d->common_cfg  = caps.common_cfg;
        d->notify_base = caps.notify_base;
        d->notify_mult = caps.notify_mult;
        d->isr_cfg     = caps.isr_cfg;
        d->device_cfg  = caps.device_cfg;
        d->claimed     = false;
        pci_found++;

        /* Pick primary BAR for concise boot log */
        uint64_t log_bar = 0, log_sz = 0;
        for (uint32_t b = 0; b < 6U; b++) {
            if (bar_pa[b] != 0UL) {
                log_bar = bar_pa[b];
                log_sz  = bar_sz[b];
                break;
            }
        }
        kprintf("[virtio] pci 0:%02u did=0x%04x dev=%u irq=%u bar=0x%lx+0x%lx\n",
                dev, did, virtio_did, d->irq, log_bar, log_sz);
    }

    return pci_found;
}

void virtio_probe_all(void) {
    memset(devs, 0, sizeof(devs));
    num_devs = 0;

    uint32_t mmio_found = 0;
    for (uint32_t i = 0; i < g_board.num_virtio && num_devs < VIRTIO_MAX_DEVS; i++) {
        uint64_t pa = g_board.virtio[i].base;
        if (pa == 0) {
            continue;
        }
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
        d->transport = VIRTIO_TRANSPORT_MMIO;
        d->base      = va;
        d->phys_base = pa;
        d->irq       = g_board.virtio[i].irq;
        d->version   = ver;
        d->device_id = did;
        d->vendor_id = mmio_read32(va + VIRTIO_MMIO_VENDOR_ID);
        d->claimed   = false;
        mmio_found++;
    }

    uint32_t pci_found = probe_pci_devices();

    if (mmio_found > 0 && pci_found > 0) {
        kprintf("[virtio] discovered %u MMIO + %u PCI device(s)\n", mmio_found, pci_found);
    } else if (mmio_found > 0) {
        kprintf("[virtio] discovered %u MMIO device(s)\n", mmio_found);
    } else if (pci_found > 0) {
        kprintf("[virtio] discovered %u PCI device(s)\n", pci_found);
    } else {
        kprintf("[virtio] no VirtIO devices found\n");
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
    bool handled = false;
    for (uint32_t i = 0; i < num_devs; i++) {
        if (devs[i].irq == irq) {
            (void)virtio_ack_irq(&devs[i]);
            if (devs[i].irq_handler) {
                devs[i].irq_handler(devs[i].irq_ctx);
            }
            handled = true;
        }
    }
    return handled;
}

int virtio_dev_reset_and_negotiate(struct virtio_dev *dev, uint64_t req_features,
                                   uint64_t *accepted_out) {
    if (!dev) {
        return -EINVAL;
    }

    if (dev->transport == VIRTIO_TRANSPORT_PCI) {
        uintptr_t cc = dev->common_cfg;
        mmio_write8(cc + VPAC_COMMON_DEVICE_STATUS, 0U);
        mb();
        for (uint32_t spin = 0; spin < 100000U; spin++) {
            if (mmio_read8(cc + VPAC_COMMON_DEVICE_STATUS) == 0U) {
                break;
            }
        }

        uint8_t status = VIRTIO_STATUS_ACKNOWLEDGE;
        mmio_write8(cc + VPAC_COMMON_DEVICE_STATUS, status);
        status |= VIRTIO_STATUS_DRIVER;
        mmio_write8(cc + VPAC_COMMON_DEVICE_STATUS, status);
        mb();

        mmio_write32(cc + VPAC_COMMON_DFSELECT, 0U);
        uint64_t lo = mmio_read32(cc + VPAC_COMMON_DF);
        mmio_write32(cc + VPAC_COMMON_DFSELECT, 1U);
        uint64_t hi = mmio_read32(cc + VPAC_COMMON_DF);
        uint64_t host_feat = lo | (hi << 32);

        uint64_t want = (req_features | (1UL << 32)) & host_feat;
        mmio_write32(cc + VPAC_COMMON_GFSELECT, 0U);
        mmio_write32(cc + VPAC_COMMON_GF, (uint32_t)(want & 0xFFFFFFFFUL));
        mmio_write32(cc + VPAC_COMMON_GFSELECT, 1U);
        mmio_write32(cc + VPAC_COMMON_GF, (uint32_t)(want >> 32));

        status |= VIRTIO_STATUS_FEATURES_OK;
        mmio_write8(cc + VPAC_COMMON_DEVICE_STATUS, status);
        mb();

        if ((mmio_read8(cc + VPAC_COMMON_DEVICE_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0U) {
            kprintf("[virtio] pci dev %u: FEATURES_OK rejected (host=0x%lx, want=0x%lx)\n",
                    dev->pci_dev, host_feat, want);
            mmio_write8(cc + VPAC_COMMON_DEVICE_STATUS, VIRTIO_STATUS_FAILED);
            return -EIO;
        }

        mmio_write16(cc + VPAC_COMMON_MSIX_CONFIG, VIRTIO_PCI_MSI_NO_VECTOR);
        mb();

        if (accepted_out) {
            *accepted_out = want;
        }
        return 0;
    }

    /* VirtIO-MMIO path (v1 legacy and v2 modern) */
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
    if (dev->transport == VIRTIO_TRANSPORT_PCI) {
        uintptr_t cc = dev->common_cfg;
        uint8_t status = mmio_read8(cc + VPAC_COMMON_DEVICE_STATUS);
        mmio_write8(cc + VPAC_COMMON_DEVICE_STATUS, (uint8_t)(status | VIRTIO_STATUS_DRIVER_OK));
        mb();
        return;
    }
    uint32_t status = virtio_read32(dev, VIRTIO_MMIO_STATUS);
    virtio_write32(dev, VIRTIO_MMIO_STATUS, status | VIRTIO_STATUS_DRIVER_OK);
    mb();
}

int virtio_queue_init(struct virtio_dev *dev, struct virtqueue *vq, uint32_t qidx) {
    if (!dev || !vq || qidx >= VIRTIO_MAX_QUEUES) {
        return -EINVAL;
    }

    memset(vq, 0, sizeof(*vq));
    vq->qidx = qidx;

    uint32_t max_q = 0;
    if (dev->transport == VIRTIO_TRANSPORT_PCI) {
        mmio_write16(dev->common_cfg + VPAC_COMMON_Q_SELECT, (uint16_t)qidx);
        mb();
        max_q = mmio_read16(dev->common_cfg + VPAC_COMMON_Q_SIZE);
    } else {
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_SEL, qidx);
        max_q = virtio_read32(dev, VIRTIO_MMIO_QUEUE_NUM_MAX);
    }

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

    uint64_t desc_pa  = VIRT_TO_PHYS(vq->desc);
    uint64_t avail_pa = VIRT_TO_PHYS(vq->avail);
    uint64_t used_pa  = VIRT_TO_PHYS(vq->used);

    if (dev->transport == VIRTIO_TRANSPORT_PCI) {
        uintptr_t cc = dev->common_cfg;
        mmio_write16(cc + VPAC_COMMON_Q_SIZE, (uint16_t)vq->size);
        mmio_write16(cc + VPAC_COMMON_Q_MSIX_VECTOR, VIRTIO_PCI_MSI_NO_VECTOR);
        mmio_write32(cc + VPAC_COMMON_Q_DESC_LO,  (uint32_t)(desc_pa & 0xFFFFFFFFUL));
        mmio_write32(cc + VPAC_COMMON_Q_DESC_HI,  (uint32_t)(desc_pa >> 32));
        mmio_write32(cc + VPAC_COMMON_Q_AVAIL_LO, (uint32_t)(avail_pa & 0xFFFFFFFFUL));
        mmio_write32(cc + VPAC_COMMON_Q_AVAIL_HI, (uint32_t)(avail_pa >> 32));
        mmio_write32(cc + VPAC_COMMON_Q_USED_LO,  (uint32_t)(used_pa & 0xFFFFFFFFUL));
        mmio_write32(cc + VPAC_COMMON_Q_USED_HI,  (uint32_t)(used_pa >> 32));

        uint16_t notify_off = mmio_read16(cc + VPAC_COMMON_Q_NOTIFY_OFF);
        dev->queue_notify[qidx] = dev->notify_base +
                                  (uintptr_t)notify_off * (uintptr_t)dev->notify_mult;
        mb();
        mmio_write16(cc + VPAC_COMMON_Q_ENABLE, 1U);
        mb();
        return 0;
    }

    virtio_write32(dev, VIRTIO_MMIO_QUEUE_NUM, vq->size);

    if (dev->version == 1U) {
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_ALIGN, PAGE_SIZE);
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_PFN, (uint32_t)(VIRT_TO_PHYS(mem) >> PAGE_SHIFT));
    } else {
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
    uint16_t cur_idx = *(const volatile uint16_t *)&vq->avail->idx;
    uint16_t slot = cur_idx % (uint16_t)vq->size;
    vq->avail->ring[slot] = head;
    mb();
    *(volatile uint16_t *)&vq->avail->idx = (uint16_t)(cur_idx + 1U);
    mb();
    if (dev->transport == VIRTIO_TRANSPORT_PCI) {
        mmio_write16(dev->queue_notify[vq->qidx], (uint16_t)vq->qidx);
    } else {
        virtio_write32(dev, VIRTIO_MMIO_QUEUE_NOTIFY, vq->qidx);
    }
}

bool virtq_poll_used(struct virtqueue *vq, uint16_t *id_out, uint32_t *len_out) {
    mb();
    uint16_t used_idx = *(const volatile uint16_t *)&vq->used->idx;
    if (vq->last_used_idx == used_idx) {
        return false;
    }
    mb();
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
