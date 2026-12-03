#include "virtio_console.h"
#include "arch.h"
#include "board.h"
#include "kstring.h"
#include "pci.h"
#include "virtio.h"

/* VirtIO console PCI device IDs (modern 0x1043, transitional 0x1003) */
#define VIRTIO_PCI_DEV_CONSOLE_MOD   0x1043U
#define VIRTIO_PCI_DEV_CONSOLE_TRANS 0x1003U

#define VIRTQ_AVAIL_F_NO_IRQ   1U

/* Static queue & buffer sizes (uart_init runs before mm_init) */
#define VC_QSIZE               16U
#define VC_RX_BUF_SIZE         64U
#define VC_TX_BUF_SIZE         512U

struct vc_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct vc_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[VC_QSIZE];
    uint16_t used_event;
} __attribute__((packed));

struct vc_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct vc_used {
    uint16_t flags;
    uint16_t idx;
    struct vc_used_elem ring[VC_QSIZE];
    uint16_t avail_event;
} __attribute__((packed));

/* Statically allocated DMA rings and buffers in kernel BSS */
static struct vc_desc  vc_rx_desc[VC_QSIZE]  __attribute__((aligned(4096)));
static struct vc_avail vc_rx_avail           __attribute__((aligned(64)));
static struct vc_used  vc_rx_used            __attribute__((aligned(64)));
static uint8_t         vc_rx_bufs[VC_QSIZE][VC_RX_BUF_SIZE] __attribute__((aligned(64)));

static struct vc_desc  vc_tx_desc[VC_QSIZE]  __attribute__((aligned(4096)));
static struct vc_avail vc_tx_avail           __attribute__((aligned(64)));
static struct vc_used  vc_tx_used            __attribute__((aligned(64)));
static uint8_t         vc_tx_buf[VC_TX_BUF_SIZE] __attribute__((aligned(64)));

static uint8_t         vc_tx_stage[256];
static size_t          vc_tx_stage_len;

static bool            vc_active;
static uintptr_t       vc_common_cfg;
static uintptr_t       vc_isr_cfg;
static uintptr_t       vc_rx_notify_addr;
static uintptr_t       vc_tx_notify_addr;
static uint16_t        vc_rx_qsize;
static uint16_t        vc_tx_qsize;
static uint16_t        vc_rx_avail_idx;
static uint16_t        vc_rx_last_used;
static uint16_t        vc_tx_avail_idx;
static uint16_t        vc_tx_last_used;

static inline void mb(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint64_t read_cntpct(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static inline uint64_t read_cntfrq(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static void delay_ms(uint32_t ms) {
    uint64_t freq = read_cntfrq();
    if (freq > 0) {
        uint64_t wait_ticks = (freq / 1000UL) * (uint64_t)ms;
        uint64_t start = read_cntpct();
        while ((read_cntpct() - start) < wait_ticks) {
            __asm__ volatile("yield" ::: "memory");
        }
    } else {
        for (volatile uint32_t i = 0; i < ms * 100000U; i++) {
            __asm__ volatile("yield" ::: "memory");
        }
    }
}

static inline uint16_t read_used_idx(const struct vc_used *u) {
    return *(const volatile uint16_t *)&u->idx;
}

static inline void write_avail_idx(struct vc_avail *a, uint16_t val) {
    *(volatile uint16_t *)&a->idx = val;
}

static int vc_setup_queue(uint16_t qidx, struct vc_desc *desc, struct vc_avail *avail,
                          struct vc_used *used, uintptr_t notify_base, uint32_t notify_mult,
                          uint16_t *qsize_out, uintptr_t *notify_addr_out) {
    mmio_write16(vc_common_cfg + VPAC_COMMON_Q_SELECT, qidx);
    mb();

    uint16_t max_q = mmio_read16(vc_common_cfg + VPAC_COMMON_Q_SIZE);
    if (max_q == 0U) {
        return -ENOENT;
    }

    uint16_t qsize = (max_q < VC_QSIZE) ? max_q : VC_QSIZE;
    mmio_write16(vc_common_cfg + VPAC_COMMON_Q_SIZE, qsize);
    mmio_write16(vc_common_cfg + VPAC_COMMON_Q_MSIX_VECTOR, VIRTIO_PCI_MSI_NO_VECTOR);

    uint64_t desc_pa  = VIRT_TO_PHYS(desc);
    uint64_t avail_pa = VIRT_TO_PHYS(avail);
    uint64_t used_pa  = VIRT_TO_PHYS(used);

    mmio_write32(vc_common_cfg + VPAC_COMMON_Q_DESC_LO,  (uint32_t)(desc_pa & 0xFFFFFFFFUL));
    mmio_write32(vc_common_cfg + VPAC_COMMON_Q_DESC_HI,  (uint32_t)(desc_pa >> 32));
    mmio_write32(vc_common_cfg + VPAC_COMMON_Q_AVAIL_LO, (uint32_t)(avail_pa & 0xFFFFFFFFUL));
    mmio_write32(vc_common_cfg + VPAC_COMMON_Q_AVAIL_HI, (uint32_t)(avail_pa >> 32));
    mmio_write32(vc_common_cfg + VPAC_COMMON_Q_USED_LO,  (uint32_t)(used_pa & 0xFFFFFFFFUL));
    mmio_write32(vc_common_cfg + VPAC_COMMON_Q_USED_HI,  (uint32_t)(used_pa >> 32));

    uint16_t notify_off = mmio_read16(vc_common_cfg + VPAC_COMMON_Q_NOTIFY_OFF);
    *notify_addr_out = notify_base + (uintptr_t)notify_off * (uintptr_t)notify_mult;
    *qsize_out = qsize;

    mb();
    mmio_write16(vc_common_cfg + VPAC_COMMON_Q_ENABLE, 1U);
    mb();
    return 0;
}

int virtio_console_init(void) {
    vc_active = false;
    vc_tx_stage_len = 0;

    if (!pci_has_ecam()) {
        return -ENOENT;
    }

    uintptr_t ecam = PHYS_TO_VIRT(g_board.pci_ecam_pa);
    uint32_t found_dev = PCI_MAX_DEVICES;
    uintptr_t cfg = 0;

    for (uint32_t dev = 0; dev < PCI_MAX_DEVICES; dev++) {
        uintptr_t cand = ecam + PCI_ECAM_DEV_OFFSET(dev);
        uint32_t id = pci_cfg_read32(cand, PCI_REG_VENDOR_DEVICE);
        uint16_t vid = (uint16_t)(id & 0xFFFFU);
        uint16_t did = (uint16_t)(id >> 16);
        if (vid == PCI_VIRTIO_VENDOR_ID &&
            (did == VIRTIO_PCI_DEV_CONSOLE_MOD || did == VIRTIO_PCI_DEV_CONSOLE_TRANS)) {
            found_dev = dev;
            cfg = cand;
            break;
        }
    }

    if (found_dev >= PCI_MAX_DEVICES) {
        return -ENOENT;
    }

    uint64_t bar_pa[6];
    pci_assign_bars(cfg, bar_pa, NULL);
    pci_enable_mem_busmaster(cfg);

    struct virtio_pci_caps caps;
    if (pci_collect_virtio_caps(cfg, bar_pa, &caps) < 0) {
        return -ENOENT;
    }

    vc_common_cfg = caps.common_cfg;
    vc_isr_cfg    = caps.isr_cfg;

    /* VirtIO 1.x initialization sequence */
    mmio_write8(vc_common_cfg + VPAC_COMMON_DEVICE_STATUS, 0U);
    mb();
    for (uint32_t spin = 0; spin < 100000U; spin++) {
        if (mmio_read8(vc_common_cfg + VPAC_COMMON_DEVICE_STATUS) == 0U) {
            break;
        }
    }

    uint8_t dev_status = VIRTIO_STATUS_ACKNOWLEDGE;
    mmio_write8(vc_common_cfg + VPAC_COMMON_DEVICE_STATUS, dev_status);
    dev_status |= VIRTIO_STATUS_DRIVER;
    mmio_write8(vc_common_cfg + VPAC_COMMON_DEVICE_STATUS, dev_status);
    mb();

    /* Negotiate VIRTIO_F_VERSION_1 (bit 32) only (single-port console: q0=RX, q1=TX) */
    mmio_write32(vc_common_cfg + VPAC_COMMON_DFSELECT, 0U);
    (void)mmio_read32(vc_common_cfg + VPAC_COMMON_DF);
    mmio_write32(vc_common_cfg + VPAC_COMMON_DFSELECT, 1U);
    uint32_t df_hi = mmio_read32(vc_common_cfg + VPAC_COMMON_DF);

    mmio_write32(vc_common_cfg + VPAC_COMMON_GFSELECT, 0U);
    mmio_write32(vc_common_cfg + VPAC_COMMON_GF, 0U);
    mmio_write32(vc_common_cfg + VPAC_COMMON_GFSELECT, 1U);
    mmio_write32(vc_common_cfg + VPAC_COMMON_GF, df_hi & 1U);

    dev_status |= VIRTIO_STATUS_FEATURES_OK;
    mmio_write8(vc_common_cfg + VPAC_COMMON_DEVICE_STATUS, dev_status);
    mb();
    if ((mmio_read8(vc_common_cfg + VPAC_COMMON_DEVICE_STATUS) & VIRTIO_STATUS_FEATURES_OK) == 0U) {
        mmio_write8(vc_common_cfg + VPAC_COMMON_DEVICE_STATUS, VIRTIO_STATUS_FAILED);
        return -EIO;
    }

    mmio_write16(vc_common_cfg + VPAC_COMMON_MSIX_CONFIG, VIRTIO_PCI_MSI_NO_VECTOR);

    /* Zero static rings */
    memset(vc_rx_desc, 0, sizeof(vc_rx_desc));
    memset(&vc_rx_avail, 0, sizeof(vc_rx_avail));
    memset(&vc_rx_used, 0, sizeof(vc_rx_used));
    memset(vc_tx_desc, 0, sizeof(vc_tx_desc));
    memset(&vc_tx_avail, 0, sizeof(vc_tx_avail));
    memset(&vc_tx_used, 0, sizeof(vc_tx_used));

    /* TX is polled synchronously; suppress TX completion interrupts */
    vc_tx_avail.flags = VIRTQ_AVAIL_F_NO_IRQ;

    vc_rx_avail_idx = 0;
    vc_rx_last_used = 0;
    vc_tx_avail_idx = 0;
    vc_tx_last_used = 0;

    if (vc_setup_queue(0U, vc_rx_desc, &vc_rx_avail, &vc_rx_used,
                       caps.notify_base, caps.notify_mult, &vc_rx_qsize, &vc_rx_notify_addr) < 0) {
        return -EIO;
    }
    if (vc_setup_queue(1U, vc_tx_desc, &vc_tx_avail, &vc_tx_used,
                       caps.notify_base, caps.notify_mult, &vc_tx_qsize, &vc_tx_notify_addr) < 0) {
        return -EIO;
    }

    dev_status |= VIRTIO_STATUS_DRIVER_OK;
    mmio_write8(vc_common_cfg + VPAC_COMMON_DEVICE_STATUS, dev_status);
    mb();

    /* Prime RX queue with all static buffers */
    for (uint16_t i = 0; i < vc_rx_qsize; i++) {
        vc_rx_desc[i].addr  = VIRT_TO_PHYS(&vc_rx_bufs[i][0]);
        vc_rx_desc[i].len   = VC_RX_BUF_SIZE;
        vc_rx_desc[i].flags = VIRTQ_DESC_F_WRITE;
        vc_rx_desc[i].next  = 0;
        vc_rx_avail.ring[i] = i;
    }
    mb();
    vc_rx_avail_idx = vc_rx_qsize;
    write_avail_idx(&vc_rx_avail, vc_rx_avail_idx);
    mb();
    mmio_write16(vc_rx_notify_addr, 0U);
    mb();

    /* Brief settle delay so host console backend finishes attaching before first TX */
    delay_ms(5U);

    g_board.uart_pa  = VIRT_TO_PHYS(caps.common_cfg);
    g_board.uart_irq = pci_irq_for_dev(found_dev);
    vc_active = true;
    return 0;
}

bool virtio_console_active(void) {
    return vc_active;
}

static void vc_tx_submit(const uint8_t *data, size_t len) {
    if (!vc_active || len == 0) {
        return;
    }
    if (len > VC_TX_BUF_SIZE) {
        len = VC_TX_BUF_SIZE;
    }

    memcpy(vc_tx_buf, data, len);

    vc_tx_desc[0].addr  = VIRT_TO_PHYS(vc_tx_buf);
    vc_tx_desc[0].len   = (uint32_t)len;
    vc_tx_desc[0].flags = 0U;
    vc_tx_desc[0].next  = 0U;

    uint16_t slot = vc_tx_avail_idx % vc_tx_qsize;
    vc_tx_avail.ring[slot] = 0U;
    mb();
    vc_tx_avail_idx++;
    write_avail_idx(&vc_tx_avail, vc_tx_avail_idx);
    mb();

    mmio_write16(vc_tx_notify_addr, 1U);

    /* Wait for host to complete TX descriptor (bounded so disconnect cannot deadlock) */
    uint64_t freq = read_cntfrq();
    if (freq > 0) {
        uint64_t timeout = freq / 5UL; /* 200 ms */
        uint64_t start = read_cntpct();
        while (read_used_idx(&vc_tx_used) == vc_tx_last_used) {
            if ((read_cntpct() - start) >= timeout) {
                break;
            }
            __asm__ volatile("yield" ::: "memory");
        }
    } else {
        for (uint32_t spin = 0; spin < 5000000U; spin++) {
            if (read_used_idx(&vc_tx_used) != vc_tx_last_used) {
                break;
            }
            __asm__ volatile("yield" ::: "memory");
        }
    }
    mb();
    vc_tx_last_used = read_used_idx(&vc_tx_used);
}

void virtio_console_flush(void) {
    if (!vc_active || vc_tx_stage_len == 0) {
        return;
    }
    size_t n = vc_tx_stage_len;
    vc_tx_stage_len = 0;
    vc_tx_submit(vc_tx_stage, n);
}

void virtio_console_putc_raw(char c) {
    if (!vc_active) {
        return;
    }
    if (c == '\n') {
        if (vc_tx_stage_len + 2U > sizeof(vc_tx_stage)) {
            virtio_console_flush();
        }
        vc_tx_stage[vc_tx_stage_len++] = '\r';
        vc_tx_stage[vc_tx_stage_len++] = '\n';
        virtio_console_flush();
        return;
    }
    if (vc_tx_stage_len + 1U > sizeof(vc_tx_stage)) {
        virtio_console_flush();
    }
    vc_tx_stage[vc_tx_stage_len++] = (uint8_t)c;
    if (vc_tx_stage_len >= sizeof(vc_tx_stage)) {
        virtio_console_flush();
    }
}

void virtio_console_write_raw(const char *buf, size_t len) {
    if (!vc_active || !buf || len == 0) {
        return;
    }
    for (size_t i = 0; i < len; i++) {
        char c = buf[i];
        if (c == '\n') {
            if (vc_tx_stage_len + 2U > sizeof(vc_tx_stage)) {
                virtio_console_flush();
            }
            vc_tx_stage[vc_tx_stage_len++] = '\r';
            vc_tx_stage[vc_tx_stage_len++] = '\n';
        } else {
            if (vc_tx_stage_len + 1U > sizeof(vc_tx_stage)) {
                virtio_console_flush();
            }
            vc_tx_stage[vc_tx_stage_len++] = (uint8_t)c;
        }
    }
    virtio_console_flush();
}

void virtio_console_ack_isr(void) {
    if (vc_active && vc_isr_cfg != 0) {
        (void)mmio_read8(vc_isr_cfg);
    }
}

bool virtio_console_has_rx(void) {
    if (!vc_active) {
        return false;
    }
    return read_used_idx(&vc_rx_used) != vc_rx_last_used;
}

bool virtio_console_drain_rx(virtio_console_rx_cb cb, void *ctx) {
    if (!vc_active) {
        return false;
    }

    bool got = false;
    bool reposted = false;

    for (;;) {
        uint16_t used_idx = read_used_idx(&vc_rx_used);
        if (used_idx == vc_rx_last_used) {
            break;
        }
        mb();
        uint16_t slot = vc_rx_last_used % vc_rx_qsize;
        uint32_t id   = vc_rx_used.ring[slot].id;
        uint32_t len  = vc_rx_used.ring[slot].len;
        vc_rx_last_used++;

        if (id < vc_rx_qsize) {
            if (len > VC_RX_BUF_SIZE) {
                len = VC_RX_BUF_SIZE;
            }
            for (uint32_t i = 0; i < len; i++) {
                if (cb) {
                    cb((char)vc_rx_bufs[id][i], ctx);
                }
                got = true;
            }

            /* Immediately re-post consumed RX buffer back to avail ring */
            vc_rx_desc[id].addr  = VIRT_TO_PHYS(&vc_rx_bufs[id][0]);
            vc_rx_desc[id].len   = VC_RX_BUF_SIZE;
            vc_rx_desc[id].flags = VIRTQ_DESC_F_WRITE;
            vc_rx_desc[id].next  = 0U;

            uint16_t aslot = vc_rx_avail_idx % vc_rx_qsize;
            vc_rx_avail.ring[aslot] = (uint16_t)id;
            vc_rx_avail_idx++;
            reposted = true;
        }
    }

    if (reposted) {
        mb();
        write_avail_idx(&vc_rx_avail, vc_rx_avail_idx);
        mb();
        mmio_write16(vc_rx_notify_addr, 0U);
    }

    return got;
}
