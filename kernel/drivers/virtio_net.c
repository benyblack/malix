#include "virtio_net.h"
#include "arch.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "net.h"
#include "spinlock.h"
#include "virtio.h"

#define VIRTIO_NET_F_MTU    (1UL << 3)
#define VIRTIO_NET_F_MAC    (1UL << 5)
#define VIRTIO_NET_F_STATUS (1UL << 16)

#define NET_RX_SLOTS      32U
#define NET_BUF_STRIDE    2048U
#define NET_MAX_FRAME     1536U

/* VirtIO-Net header: 12 bytes in v2 (with num_buffers), 10 bytes in legacy v1 */
struct virtio_net_hdr_v1 {
    uint8_t  flags;
    uint8_t  gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
    uint16_t num_buffers;
} __attribute__((packed));

/* Each queue is one CPU's at a time.  The interrupts of the devices come to
 * CPU 0, whose handler polls the frames that came and acknowledges each
 * segment of TCP in it; a thread on another CPU sends, or polls for what it
 * waits for, at the same time, over the same descriptors and the same page.
 * So each waits here for the one inside to be done, as the block driver does.
 *
 * The order of the three locks is this one's receive lock, then net_lock,
 * then this one's transmit lock: a frame received is dealt with under
 * net_lock, and what answers it is sent under the transmit lock.  Nothing
 * takes an earlier one of them while it holds a later one, and so there is
 * no circle.  So the queue of frames is never polled with net_lock held: the
 * handler holds the receive lock while it waits for net_lock. */
static struct spinlock net_rx_lock = SPINLOCK_INIT;
static struct spinlock net_tx_lock = SPINLOCK_INIT;
static struct virtio_dev *net_dev;
static struct virtqueue   net_rxq;
static struct virtqueue   net_txq;
static uint8_t           *net_rx_pool; /* 16 contiguous pages -> 32 * 2048 B */
static uint8_t           *net_tx_buf;  /* 1 page */
static uint8_t            net_mac[6];
static uint32_t           net_hdr_len;
static bool               net_ready;

static inline uint64_t net_read_cntpct(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static inline uint64_t net_read_cntfrq(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static void net_rx_post(uint16_t desc_id) {
    if (desc_id >= NET_RX_SLOTS) {
        return;
    }
    uint8_t *slot = net_rx_pool + (size_t)desc_id * NET_BUF_STRIDE;
    net_rxq.desc[desc_id].addr  = VIRT_TO_PHYS(slot);
    net_rxq.desc[desc_id].len   = NET_BUF_STRIDE;
    net_rxq.desc[desc_id].flags = VIRTQ_DESC_F_WRITE;
    net_rxq.desc[desc_id].next  = 0;
    virtq_submit(net_dev, &net_rxq, desc_id);
}

void virtio_net_poll(void) {
    if (!net_ready) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&net_rx_lock);
    uint16_t id = 0;
    uint32_t len = 0;
    uint32_t guard = 0;
    while (virtq_poll_used(&net_rxq, &id, &len)) {
        if (id < NET_RX_SLOTS && len > net_hdr_len) {
            uint8_t *slot = net_rx_pool + (size_t)id * NET_BUF_STRIDE;
            net_rx_frame(slot + net_hdr_len, (size_t)(len - net_hdr_len));
        }
        if (id < NET_RX_SLOTS) {
            net_rx_post(id);
        }
        if (++guard >= 64U) {
            break;
        }
    }
    spin_unlock_irqrestore(&net_rx_lock, daif);
}

static void net_irq_handler(void *ctx) {
    (void)ctx;
    virtio_net_poll();
}

int virtio_net_init(void) {
    net_ready = false;
    net_dev = virtio_find_device(VIRTIO_DEV_NET);
    if (!net_dev) {
        return -ENOENT;
    }

    uint64_t req = VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS | VIRTIO_NET_F_MTU;
    uint64_t accepted = 0;
    if (virtio_dev_reset_and_negotiate(net_dev, req, &accepted) < 0) {
        kprintf("[net]  virtio-net feature negotiation failed\n");
        return -EIO;
    }

    net_hdr_len = (net_dev->version == 2U) ? 12U : 10U;

    if (accepted & VIRTIO_NET_F_MAC) {
        for (int i = 0; i < 6; i++) {
            net_mac[i] = virtio_cfg_read8(net_dev, (uintptr_t)i);
        }
    } else {
        net_mac[0] = 0x52; net_mac[1] = 0x54; net_mac[2] = 0x00;
        net_mac[3] = 0x12; net_mac[4] = 0x34; net_mac[5] = 0x56;
    }

    if (virtio_queue_init(net_dev, &net_rxq, 0) < 0 ||
        virtio_queue_init(net_dev, &net_txq, 1) < 0) {
        kprintf("[net]  virtio-net queue init failed\n");
        return -EIO;
    }

    size_t rx_pages = (NET_RX_SLOTS * NET_BUF_STRIDE + PAGE_SIZE - 1UL) / PAGE_SIZE;
    net_rx_pool = (uint8_t *)palloc_contiguous(rx_pages);
    net_tx_buf  = (uint8_t *)palloc_zero();
    if (!net_rx_pool || !net_tx_buf) {
        return -ENOMEM;
    }
    memset(net_rx_pool, 0, rx_pages * PAGE_SIZE);

    virtio_dev_set_driver_ok(net_dev);
    virtio_register_irq(net_dev, net_irq_handler, NULL);

    for (uint32_t i = 0; i < NET_RX_SLOTS; i++) {
        int d = virtq_alloc_desc(&net_rxq);
        if (d < 0) {
            break;
        }
        net_rx_post((uint16_t)d);
    }

    net_ready = true;
    kprintf("[net]  virtio-net ready MAC=%02x:%02x:%02x:%02x:%02x:%02x (IRQ %u, v%u)\n",
            net_mac[0], net_mac[1], net_mac[2], net_mac[3], net_mac[4], net_mac[5],
            net_dev->irq, net_dev->version);
    return 0;
}

bool virtio_net_present(void) {
    return net_ready;
}

void virtio_net_get_mac(uint8_t mac_out[6]) {
    memcpy(mac_out, net_mac, 6);
}

int virtio_net_tx(const void *frame, size_t len) {
    if (!net_ready || !frame || len == 0 || len > NET_MAX_FRAME) {
        return -EINVAL;
    }

    /* Held to the end, the wait for the completion included: a completion
     * that another CPU reaped would be waited for to the end of time */
    uint64_t daif = spin_lock_irqsave(&net_tx_lock);

    /* Reap any completed TX descriptors */
    uint16_t id = 0;
    uint32_t ulen = 0;
    while (virtq_poll_used(&net_txq, &id, &ulen)) {
        virtq_free_chain(&net_txq, id);
    }

    memset(net_tx_buf, 0, net_hdr_len);
    memcpy(net_tx_buf + net_hdr_len, frame, len);

    int d = virtq_alloc_desc(&net_txq);
    if (d < 0) {
        spin_unlock_irqrestore(&net_tx_lock, daif);
        return -EAGAIN;
    }

    net_txq.desc[d].addr  = VIRT_TO_PHYS(net_tx_buf);
    net_txq.desc[d].len   = (uint32_t)(net_hdr_len + len);
    net_txq.desc[d].flags = 0;
    net_txq.desc[d].next  = 0;

    virtq_submit(net_dev, &net_txq, (uint16_t)d);

    int rc = -EIO;
    uint64_t freq = net_read_cntfrq();
    if (freq > 0) {
        uint64_t timeout = freq / 2UL; /* 500 ms */
        uint64_t start = net_read_cntpct();
        while ((net_read_cntpct() - start) < timeout) {
            if (virtq_poll_used(&net_txq, &id, &ulen)) {
                virtq_free_chain(&net_txq, id);
                rc = 0;
                goto done;
            }
            __asm__ volatile("yield" ::: "memory");
        }
    } else {
        for (uint32_t spin = 0; spin < 5000000U; spin++) {
            if (virtq_poll_used(&net_txq, &id, &ulen)) {
                virtq_free_chain(&net_txq, id);
                rc = 0;
                goto done;
            }
            __asm__ volatile("yield" ::: "memory");
        }
    }

    virtq_free_chain(&net_txq, (uint16_t)d);

done:
    spin_unlock_irqrestore(&net_tx_lock, daif);
    return rc;
}
