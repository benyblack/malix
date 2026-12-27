#include "xhci.h"
#include "arch.h"
#include "board.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "pci.h"
#include "spinlock.h"
#include "timer.h"

/* xHCI host controller (see xhci.h).  Written against the xHCI 1.1 spec:
 * chapters 4 (operational model), 5 (registers) and 6 (data structures).
 *
 * Polling model: USBCMD.INTE stays 0 and the interrupter's IMAN.IE is never
 * set, so the controller never raises an IRQ.  Completion events sit on the
 * event ring until xhci_poll() walks it.  One spinlock guards the rings and
 * the per-slot state; it is taken with interrupts masked because the tick
 * runs on CPU 0 in interrupt context.  Critical sections only ever copy one
 * report and write one TRB + doorbell, so they stay short. */

#define RING_TRBS     256U            /* one 4 KiB page of TRBs per ring */
#define RING_LINK_IDX (RING_TRBS - 1U)
#define XHCI_REPORT_MAX 64U           /* reports larger than this are truncated */
/* Slot context + 32 endpoint contexts, padded to an even number: the slots'
 * device contexts sit XHCI_NUM_CTXS * ctx_sz bytes apart, and the controller
 * requires each on a 64- or 128-byte boundary. */
#define XHCI_NUM_CTXS  34U

/* --- Capability registers (BAR0-relative) --- */
#define XHCI_CAP_CAPLENGTH  0x00U
#define XHCI_CAP_HCSPARAMS1 0x04U
#define XHCI_CAP_HCSPARAMS2 0x08U
#define XHCI_CAP_HCCPARAMS1 0x10U
#define XHCI_CAP_DBOFF      0x14U
#define XHCI_CAP_RTSOFF     0x18U

/* --- Operational registers (CAPLENGTH-relative) --- */
#define XHCI_OP_USBCMD   0x00U
#define XHCI_OP_USBSTS   0x04U
#define XHCI_OP_PAGESIZE 0x08U
#define XHCI_OP_CRCR     0x18U
#define XHCI_OP_DCBAAP   0x30U
#define XHCI_OP_CONFIG   0x38U
#define XHCI_OP_PORTSC   0x400U

/* USBCMD / USBSTS */
#define XHCI_CMD_RUN    (1U << 0)
#define XHCI_CMD_HCRST  (1U << 1)
#define XHCI_ST_HCHALT  (1U << 0)
#define XHCI_ST_CNR     (1U << 11)

/* PORTSC */
#define XHCI_PSC_CCS         (1U << 0)
#define XHCI_PSC_PED         (1U << 1)
#define XHCI_PSC_PR          (1U << 4)
#define XHCI_PSC_SPEED_SHIFT 10
#define XHCI_PSC_SPEED_MASK  0xFU
#define XHCI_PSC_W1C         (0x1FU << 17) /* CSC PEC WRC OCC PRC PLC CEC */

/* --- Runtime registers (interrupter 0) --- */
#define XHCI_RT_IR0       0x20U
#define XHCI_IR_ERSTSZ    0x08U
#define XHCI_IR_ERSTBA_LO 0x10U
#define XHCI_IR_ERSTBA_HI 0x14U
#define XHCI_IR_ERDP_LO   0x18U
#define XHCI_IR_ERDP_HI   0x1CU
#define XHCI_ERDP_EHB     (1U << 3)

/* TRB types (spec 6.4) */
#define XHCI_TRB_NORMAL      1U
#define XHCI_TRB_SETUP       2U
#define XHCI_TRB_DATA        3U
#define XHCI_TRB_STATUS      4U
#define XHCI_TRB_LINK        6U
#define XHCI_TRB_ADDRESS_DEV 11U  /* command */
#define XHCI_TRB_ENABLE_SLOT 9U   /* command */
#define XHCI_TRB_CONFIG_EP   12U  /* command */
#define XHCI_TRB_EVALUATE    13U  /* command */
#define XHCI_EV_TRANSFER     32U
#define XHCI_EV_CMD_COMPLETE 33U

/* TRB control-dword bits */
#define XHCI_TRB_CYCLE (1U << 0)
#define XHCI_TRB_TC    (1U << 1)   /* link TRB: toggle cycle on wrap */
#define XHCI_TRB_IOC   (1U << 5)
#define XHCI_TRB_IDT   (1U << 6)   /* setup stage: payload is inline */
#define XHCI_TRB_ISP   (1U << 2)   /* IN data stage: event on a short packet */
#define XHCI_TRB_TYPE(t)     ((uint32_t)(t) << 10)
#define XHCI_TRB_SLOT(s)     ((uint32_t)(s) << 24)
#define XHCI_TRB_DIR_IN      (1U << 16) /* data/status stage: 1 = IN */
#define XHCI_TRB_TRBTYPE(x)  (((x) >> 10) & 0x3FU)

/* Setup-stage transfer type (bits 17:16): 0 none, 2 OUT data, 3 IN data */
#define XHCI_TRT_NONE (0U << 16)
#define XHCI_TRT_OUT  (2U << 16)
#define XHCI_TRT_IN   (3U << 16)

/* Endpoint types (spec 6.2.3) */
#define XHCI_EP_CONTROL 4U
#define XHCI_EP_INT_IN  7U

/* Completion codes (spec 6.4.5) */
#define XHCI_CC_SUCCESS      1U
#define XHCI_CC_SHORT_PACKET 13U

/* Slot context (spec 6.2.2): DW0 = entries/speed/route, DW1 = MEL/port */
#define XHCI_SLOT_CTX_ENTRIES(e) ((uint32_t)(e) << 27)
#define XHCI_SLOT_SPEED(s)       ((uint32_t)(s) << 20)
#define XHCI_SLOT_ROOT_PORT(p)   ((uint32_t)(p) << 16)

/* Endpoint context (spec 6.2.3): Interval lives in DW0 bits 23:16; DW1
 * packs Max Packet Size 31:16, Max Burst 14:8, EP Type 5:3, Err Count 2:1 */
#define XHCI_EP_INTERVAL(i)   ((uint32_t)(i) << 16)
#define XHCI_EP_TYPE(t)       ((uint32_t)(t) << 3)
#define XHCI_EP_ERRCOUNT(n)   (((uint32_t)(n) & 3U) << 1)
#define XHCI_EP_MAX_PACKET(m) ((uint32_t)(m) << 16)
#define XHCI_EP_AVG_TRB(n)    ((uint32_t)(n))
/* Context index / doorbell endpoint id of IN endpoint #ep */
#define XHCI_EP_CTX(ep)       (2U * (ep) + 1U)

/* Input control context add-flags */
#define XHCI_ADD_SLOT  (1U << 0)
/* Input Control Context dword 2, bits 31:24: 1 for Address Device, Evaluate
 * Context and Configure Endpoint (ignored by QEMU, checked by other models) */
#define XHCI_ICTX_CONFIG_1 (1U << 24)
#define XHCI_ADD_CTX(i) (1U << (i))

/* Bounded waits.  Interrupts are masked until the scheduler starts, so
 * timer_ticks() is frozen during boot enumeration: every wait therefore also
 * carries a spin budget (like the VirtIO drivers' bounded loops), while the
 * tick deadline keeps waits short once interrupts run. */
#define XHCI_SPIN_BUDGET  2000000UL
#define XHCI_RESET_TICKS  50U /* 0.5 s at TIMER_HZ */
#define XHCI_CMD_TICKS    20U /* 0.2 s */
#define XHCI_PORT_TICKS   30U /* 0.3 s */

struct xhci_trb {
    uint32_t p0;
    uint32_t p1;
    uint32_t p2;
    uint32_t ctl;
};

/* Producer ring (command / transfer): link TRB at the end flips cycle */
struct xhci_ring {
    struct xhci_trb *trb;   /* kernel VA (direct map) */
    uint64_t         pa;    /* physical base */
    uint32_t         idx;   /* enqueue index, never the link slot */
    uint32_t         cycle; /* cycle bit of the next TRB */
};

struct xhci_slot {
    bool     present;
    uint8_t  id;
    uint8_t  port;
    uint8_t  speed;
    uint16_t mps0;
    uint64_t ictx;        /* input context page (VA) */
    struct xhci_ring ctl; /* EP0 control transfer ring */
    struct xhci_ring in;  /* interrupt-IN transfer ring */
    uint8_t  *in_buf;     /* DMA bounce buffer for reports */
    uint8_t   in_ep_id;   /* doorbell endpoint id of the interrupt-IN ep */
    uint16_t  in_mps;
    bool      in_armed;   /* one interrupt TRB outstanding */
    /* control transfer bookkeeping, read/written under xhc.lock */
    volatile bool     ctl_done;
    volatile uint8_t  ctl_cc;
    volatile uint16_t ctl_len;      /* requested data-stage length */
    volatile uint16_t ctl_got;      /* bytes actually transferred */
    volatile uint64_t ctl_status_pa;/* TRB pointer of the status stage */
};

struct xhci_state {
    bool     ready;
    uint32_t pci_dev;
    uint8_t  fn;
    uintptr_t op;  /* operational registers */
    uintptr_t rt;  /* runtime registers */
    uintptr_t db;  /* doorbell array */
    uint8_t   max_ports;
    uint8_t   slots_en; /* MaxSlotsEn, capped at XHCI_MAX_DEV_SLOTS */
    uint8_t   ctx_sz;   /* 32 or 64 bytes per context */
    uint8_t   n_scratch;
    struct spinlock lock;
    struct xhci_ring cmd;
    struct xhci_trb *ev;    /* event ring (VA, consumer ring, no link) */
    uint64_t  ev_pa;
    uint32_t  ev_idx;
    uint32_t  ev_cycle;
    uint64_t  dcbaa;        /* device context base address array (VA) */
    uint64_t  devctx;       /* controller-owned output contexts (VA) */
    struct xhci_slot slots[XHCI_MAX_DEV_SLOTS + 1]; /* indexed by slot id */
    struct xhci_usb_dev devs[XHCI_MAX_DEV_SLOTS];
    uint32_t  n_devs;
    /* command completion (one command in flight at a time, boot only) */
    volatile bool    cmd_done;
    volatile uint8_t cmd_cc;
    volatile uint8_t cmd_slot;
    xhci_report_fn report_fn;
    bool     polling;   /* a poller is walking the event ring: under lock */
};

static struct xhci_state xhc;

/* --- Register access --- */

static inline uint32_t op_read(uint32_t off) {
    return mmio_read32(xhc.op + off);
}

static inline void op_write(uint32_t off, uint32_t val) {
    mmio_write32(xhc.op + off, val);
}

static inline void rt_write(uint32_t off, uint32_t val) {
    mmio_write32(xhc.rt + XHCI_RT_IR0 + off, val);
}

static inline void db_ring(uint32_t slot, uint32_t target) {
    mmio_write32(xhc.db + 4U * slot, target);
}

/* --- Rings --- */

static void ring_init(struct xhci_ring *r, struct xhci_trb *trb, uint64_t pa) {
    r->trb   = trb;
    r->pa    = pa;
    r->idx   = 0;
    r->cycle = 1;
    /* Link TRB back to the segment start; TC flips the controller's expected
     * cycle when it crosses the link. */
    trb[RING_LINK_IDX].p0  = (uint32_t)pa;
    trb[RING_LINK_IDX].p1  = (uint32_t)(pa >> 32);
    trb[RING_LINK_IDX].p2  = 0;
    trb[RING_LINK_IDX].ctl = XHCI_TRB_TYPE(XHCI_TRB_LINK) | XHCI_TRB_TC |
                             XHCI_TRB_CYCLE;
}

static void ring_put(struct xhci_ring *r, const struct xhci_trb *t) {
    struct xhci_trb *dst = &r->trb[r->idx];
    uint32_t cyc = r->cycle ? XHCI_TRB_CYCLE : 0;
    dst->p0  = t->p0;
    dst->p1  = t->p1;
    dst->p2  = t->p2;
    dst->ctl = (t->ctl & ~XHCI_TRB_CYCLE) | cyc;
    __asm__ volatile("dsb sy" ::: "memory");
    r->idx++;
    if (r->idx == RING_LINK_IDX) {
        struct xhci_trb *link = &r->trb[r->idx];
        link->ctl = XHCI_TRB_TYPE(XHCI_TRB_LINK) | XHCI_TRB_TC | cyc;
        __asm__ volatile("dsb sy" ::: "memory");
        r->idx = 0;
        r->cycle ^= 1;
    }
}

/* Physical address of the TRB about to be written next */
static inline uint64_t ring_trb_pa(struct xhci_ring *r) {
    return r->pa + 16UL * r->idx;
}

/* --- Input context access --- */

static uint32_t *ictx_ctrl(uint64_t ictx) {
    return (uint32_t *)ictx;
}

static uint32_t *ictx_slot_ctx(uint64_t ictx) {
    return (uint32_t *)(ictx + xhc.ctx_sz);
}

static uint32_t *ictx_ep_ctx(uint64_t ictx, uint8_t ctx_idx) {
    return (uint32_t *)(ictx + (uint64_t)(1U + ctx_idx) * xhc.ctx_sz);
}

static void ep_ctx_fill(uint32_t *c, struct xhci_ring *r, uint8_t type,
                        uint16_t mps, uint8_t interval) {
    memset(c, 0, (size_t)xhc.ctx_sz);
    c[0] = XHCI_EP_INTERVAL(interval);
    c[1] = XHCI_EP_TYPE(type) | XHCI_EP_ERRCOUNT(3) | XHCI_EP_MAX_PACKET(mps);
    uint64_t pa = r->pa | (r->cycle & 1UL); /* DCS = current cycle */
    c[2] = (uint32_t)pa;
    c[3] = (uint32_t)(pa >> 32);
    c[4] = XHCI_EP_AVG_TRB(8);
}

/* --- Bounded waits (see comment above XHCI_SPIN_BUDGET) --- */

static bool wait_flag(volatile bool *flag, uint64_t ticks) {
    uint64_t dl = timer_ticks() + ticks;
    for (uint64_t spin = 0; spin < XHCI_SPIN_BUDGET; spin++) {
        xhci_poll();
        if (*flag) {
            return true;
        }
        if (timer_ticks() >= dl) {
            break;
        }
        __asm__ volatile("yield" ::: "memory");
    }
    return *flag;
}

static bool wait_reg32(uintptr_t reg, uint32_t mask, uint32_t expect,
                       uint64_t ticks) {
    uint64_t dl = timer_ticks() + ticks;
    for (uint64_t spin = 0; spin < XHCI_SPIN_BUDGET; spin++) {
        if ((mmio_read32(reg) & mask) == expect) {
            return true;
        }
        if (timer_ticks() >= dl) {
            break;
        }
        __asm__ volatile("yield" ::: "memory");
    }
    return (mmio_read32(reg) & mask) == expect;
}

/* --- Event ring (see xhci_poll below; commands and transfers wait on flags
 * that only poll sets, so all completion handling lives in one place) --- */

static void handle_transfer(uint64_t trb_pa, uint8_t slot_id, uint8_t ep_id,
                            uint8_t cc, uint32_t remaining) {
    if (slot_id == 0 || slot_id > XHCI_MAX_DEV_SLOTS) {
        return;
    }
    struct xhci_slot *s = &xhc.slots[slot_id];
    uint8_t report[XHCI_REPORT_MAX];
    bool have = false;

    /* The state update and the endpoint re-arm happen under xhc.lock, as
     * does all else that touches the slot and its ring, and only the
     * report delivery runs outside it: one poller walks the ring at a
     * time (xhci_poll), so the reports of a device reach the HID layer
     * one after the other, in the order of the ring. */
    uint64_t daif = spin_lock_irqsave(&xhc.lock);
    if (!s->present) {
        spin_unlock_irqrestore(&xhc.lock, daif);
        return;
    }

    if (ep_id == 1) { /* EP0 control: status event ends the transfer */
        if (trb_pa == s->ctl_status_pa) {
            s->ctl_cc = cc;
            if (cc == XHCI_CC_SUCCESS && s->ctl_len > s->ctl_got) {
                s->ctl_got = s->ctl_len;
            }
            s->ctl_done = true;
        } else if (cc == XHCI_CC_SHORT_PACKET) {
            /* data stage arrived short: event remaining = bytes NOT sent */
            uint32_t rem = remaining;
            if (rem <= s->ctl_len) {
                s->ctl_got = (uint16_t)(s->ctl_len - rem);
            }
        }
        spin_unlock_irqrestore(&xhc.lock, daif);
        return;
    }

    if (!s->in_armed || ep_id != s->in_ep_id) {
        spin_unlock_irqrestore(&xhc.lock, daif);
        return;
    }

    uint32_t got = (remaining <= s->in_mps) ? (s->in_mps - remaining) : 0;
    have = got > 0 && xhc.report_fn != NULL &&
           (cc == XHCI_CC_SUCCESS || cc == XHCI_CC_SHORT_PACKET);
    if (have) {
        memcpy(report, s->in_buf, got);
    }

    /* Re-arm the endpoint: one TRB outstanding at a time */
    struct xhci_trb t;
    memset(&t, 0, sizeof(t));
    t.p0  = (uint32_t)VIRT_TO_PHYS(s->in_buf);
    t.p1  = (uint32_t)(VIRT_TO_PHYS(s->in_buf) >> 32);
    t.p2  = s->in_mps;
    t.ctl = XHCI_TRB_TYPE(XHCI_TRB_NORMAL) | XHCI_TRB_IOC;
    ring_put(&s->in, &t);
    db_ring(slot_id, ep_id);
    spin_unlock_irqrestore(&xhc.lock, daif);

    if (have) {
        /* Runs outside every lock: the report was copied out under the
         * lock and the endpoint is armed again, and no other poller takes
         * an event until this one is handed on. */
        xhc.report_fn(slot_id, report, got);
    }
}

/* One poller walks the event ring at a time.  The poll is run from the tick
 * of CPU 0 and from every CPU that reads or polls /dev/input, and a poller
 * takes the lock for one event and hands that event's report to the HID
 * layer after letting go of it.  So two polls used to walk the ring at
 * once, each with an event of its own, and the HID layer got two reports
 * of one keyboard at once, or two in the other order than the device sent
 * them.  The layer keeps the keys of the report before, to say only what
 * changed, and a report that says the same again comes for every arrow
 * key under QEMU and from a keyboard for as long as a key is held: read
 * by two CPUs at once, each against the keys of neither, it pressed the
 * key twice, and the Up of the desktop suite recalled two commands for
 * one press.  A press read after its own release would leave the key
 * held.  So the first poller to the ring claims the walk, under the lock,
 * and any other lets go of the lock and returns at once: no poller waits
 * for another, and a tick that falls on the CPU walking must not wait for
 * itself.  The events on the ring when the others came are taken by the
 * one walking, in their order; what the device sends after that one has
 * looked is there for the next poll, as it was. */
void xhci_poll(void) {
    if (!xhc.ready) {
        return;
    }
    bool walking = false;
    for (uint32_t n = 0; n < 64U; n++) {
        uint8_t slot_id = 0, ep_id = 0, cc = 0, trb_type = 0;
        uint32_t remaining = 0;
        uint64_t trb_pa = 0;
        bool is_transfer = false;

        uint64_t daif = spin_lock_irqsave(&xhc.lock);
        if (!walking) {
            if (xhc.polling) {
                spin_unlock_irqrestore(&xhc.lock, daif);
                return;
            }
            xhc.polling = true;
            walking = true;
        }
        struct xhci_trb *e = &xhc.ev[xhc.ev_idx];
        if ((e->ctl & XHCI_TRB_CYCLE) != xhc.ev_cycle) {
            spin_unlock_irqrestore(&xhc.lock, daif);
            break;
        }
        trb_pa    = (uint64_t)e->p0 | ((uint64_t)e->p1 << 32);
        trb_type  = (uint8_t)XHCI_TRB_TRBTYPE(e->ctl);
        if (trb_type == XHCI_EV_TRANSFER) {
            is_transfer = true;
            remaining = e->p2 & 0xFFFFFFU;
            cc        = (uint8_t)(e->p2 >> 24);
            slot_id   = (uint8_t)(e->ctl >> 24);
            ep_id     = (uint8_t)((e->ctl >> 16) & 0x1FU);
        } else if (trb_type == XHCI_EV_CMD_COMPLETE) {
            xhc.cmd_cc   = (uint8_t)(e->p2 >> 24);
            xhc.cmd_slot = (uint8_t)(e->ctl >> 24);
            xhc.cmd_done = true;
        }

        xhc.ev_idx++;
        if (xhc.ev_idx == RING_TRBS) {
            xhc.ev_idx = 0;
            xhc.ev_cycle ^= 1;
        }
        /* Advance ERDP (with EHB) so the controller may reuse ring space */
        uint64_t next_pa = xhc.ev_pa + 16UL * xhc.ev_idx;
        rt_write(XHCI_IR_ERDP_LO, (uint32_t)((next_pa & ~0xFUL) | XHCI_ERDP_EHB));
        rt_write(XHCI_IR_ERDP_HI, (uint32_t)(next_pa >> 32));
        spin_unlock_irqrestore(&xhc.lock, daif);

        if (is_transfer) {
            handle_transfer(trb_pa, slot_id, ep_id, cc, remaining);
        }
    }
    uint64_t daif = spin_lock_irqsave(&xhc.lock);
    xhc.polling = false;
    spin_unlock_irqrestore(&xhc.lock, daif);
}

/* --- Commands (serialized: one in flight at boot) --- */

static int submit_cmd(const struct xhci_trb *t) {
    uint64_t daif = spin_lock_irqsave(&xhc.lock);
    xhc.cmd_done = false;
    ring_put(&xhc.cmd, t);
    db_ring(0, 0); /* doorbell 0 targets the command ring */
    spin_unlock_irqrestore(&xhc.lock, daif);
    if (!wait_flag(&xhc.cmd_done, XHCI_CMD_TICKS)) {
        return -EIO;
    }
    return 0;
}

static int cmd_enable_slot(uint8_t *slot_out) {
    struct xhci_trb t;
    memset(&t, 0, sizeof(t));
    t.ctl = XHCI_TRB_TYPE(XHCI_TRB_ENABLE_SLOT);
    if (submit_cmd(&t) < 0) {
        return -EIO;
    }
    if (xhc.cmd_cc != XHCI_CC_SUCCESS) {
        return -EIO;
    }
    *slot_out = xhc.cmd_slot;
    return 0;
}

/* Address Device / Configure Endpoint / Evaluate Context: the input context
 * pointer rides in the command TRB; DCBAA[slot] holds the controller's
 * output device context. */
static int cmd_ctx_op(uint8_t type, uint8_t slot_id, uint64_t ictx_pa) {
    struct xhci_trb t;
    memset(&t, 0, sizeof(t));
    t.p0  = (uint32_t)ictx_pa;
    t.p1  = (uint32_t)(ictx_pa >> 32);
    t.ctl = XHCI_TRB_TYPE(type) | XHCI_TRB_SLOT(slot_id);
    if (submit_cmd(&t) < 0) {
        return -EIO;
    }
    if (xhc.cmd_cc != XHCI_CC_SUCCESS) {
        return -EIO;
    }
    return 0;
}

/* --- Control transfers --- */

int xhci_control_transfer(uint8_t slot_id, const void *setup, void *data,
                          uint16_t len, uint16_t *got_out, bool data_in) {
    if (!xhc.ready || slot_id == 0 || slot_id > XHCI_MAX_DEV_SLOTS) {
        return -EINVAL;
    }
    struct xhci_slot *s = &xhc.slots[slot_id];
    if (!s->present) {
        return -EINVAL;
    }

    const struct usb_setup *su = (const struct usb_setup *)setup;
    uint32_t trt = (len > 0) ? (data_in ? XHCI_TRT_IN : XHCI_TRT_OUT)
                            : XHCI_TRT_NONE;

    uint64_t daif = spin_lock_irqsave(&xhc.lock);
    s->ctl_done = false;
    s->ctl_cc   = 0;
    s->ctl_len  = (uint16_t)(data_in ? len : 0);
    s->ctl_got  = 0;
    s->ctl_status_pa = 0;

    struct xhci_trb t;
    memset(&t, 0, sizeof(t));
    /* The stages form one transfer on their own and must not carry the Chain
     * bit: a controller walks setup -> data -> status itself, and Apple's
     * stops the VM on a chained Setup Stage TRB.  Only the status stage
     * raises an event; an IN data stage raises one just for a short packet. */
    /* Setup stage: 8-byte payload inline (IDT); TRT rides in the control
     * dword's bits 17:16 */
    t.p0  = (uint32_t)su->bmRequestType |
            ((uint32_t)su->bRequest << 8) |
            ((uint32_t)su->wValue << 16);
    t.p1  = (uint32_t)su->wIndex | ((uint32_t)su->wLength << 16);
    t.p2  = 8U;
    t.ctl = XHCI_TRB_TYPE(XHCI_TRB_SETUP) | trt | XHCI_TRB_IDT;
    ring_put(&s->ctl, &t);
    /* Data stage */
    if (len > 0) {
        uint64_t buf_pa = VIRT_TO_PHYS(data);
        t.p0  = (uint32_t)buf_pa;
        t.p1  = (uint32_t)(buf_pa >> 32);
        t.p2  = len;
        t.ctl = XHCI_TRB_TYPE(XHCI_TRB_DATA);
        if (data_in) {
            t.ctl |= XHCI_TRB_DIR_IN | XHCI_TRB_ISP;
        }
        ring_put(&s->ctl, &t);
    }
    /* Status stage: opposite in direction to the data stage, IN when there
     * was none; its IOC event is the one the waiter sees end the transfer. */
    t.p0  = 0;
    t.p1  = 0;
    t.p2  = 0;
    t.ctl = XHCI_TRB_TYPE(XHCI_TRB_STATUS) | XHCI_TRB_IOC;
    if (!(data_in && len > 0)) {
        t.ctl |= XHCI_TRB_DIR_IN;
    }
    s->ctl_status_pa = ring_trb_pa(&s->ctl);
    ring_put(&s->ctl, &t);
    db_ring(slot_id, 1); /* EP0 doorbell */
    spin_unlock_irqrestore(&xhc.lock, daif);

    if (!wait_flag(&s->ctl_done, XHCI_CMD_TICKS)) {
        kprintf("[usb] slot %u: control transfer failed (step=status, timeout)\n",
                slot_id);
        return -EIO;
    }
    if (s->ctl_cc != XHCI_CC_SUCCESS && s->ctl_cc != XHCI_CC_SHORT_PACKET) {
        kprintf("[usb] slot %u: control transfer failed (step=status, cc=%u)\n",
                slot_id, s->ctl_cc);
        return -EIO;
    }
    if (got_out) {
        *got_out = s->ctl_got;
    }
    return 0;
}

int xhci_evaluate_ep0(uint8_t slot_id, uint16_t mps) {
    if (!xhc.ready || slot_id == 0 || slot_id > XHCI_MAX_DEV_SLOTS) {
        return -EINVAL;
    }
    struct xhci_slot *s = &xhc.slots[slot_id];
    if (!s->present) {
        return -EINVAL;
    }
    uint32_t *ctrl = ictx_ctrl(s->ictx);
    uint32_t *slot_ctx = ictx_slot_ctx(s->ictx);
    uint32_t *ep0 = ictx_ep_ctx(s->ictx, 1);
    memset(ctrl, 0, (size_t)xhc.ctx_sz);
    memset(slot_ctx, 0, (size_t)xhc.ctx_sz);
    slot_ctx[0] = XHCI_SLOT_CTX_ENTRIES(1);
    ep_ctx_fill(ep0, &s->ctl, XHCI_EP_CONTROL, mps, 0);
    ctrl[1] = XHCI_ADD_SLOT | XHCI_ADD_CTX(1);
    ctrl[2] = XHCI_ICTX_CONFIG_1;
    s->mps0 = mps;
    return cmd_ctx_op(XHCI_TRB_EVALUATE, slot_id, VIRT_TO_PHYS(s->ictx));
}

/* --- Interrupt-IN endpoint --- */

int xhci_start_int_ep(uint8_t slot_id, uint8_t ep, uint16_t mps,
                      uint8_t binterval) {
    if (!xhc.ready || slot_id == 0 || slot_id > XHCI_MAX_DEV_SLOTS) {
        return -EINVAL;
    }
    struct xhci_slot *s = &xhc.slots[slot_id];
    if (!s->present) {
        return -EINVAL;
    }
    if (mps > XHCI_REPORT_MAX) {
        mps = XHCI_REPORT_MAX;
    }
    uint8_t ctx_idx = XHCI_EP_CTX(ep);

    uint8_t interval = 0;
    if (binterval > 0) {
        /* log2(bInterval), capped: only the device-side polling rate; we
         * consume reports at 100 Hz regardless. */
        interval = 0;
        uint8_t v = binterval;
        while (v > 1U && interval < 11U) {
            v >>= 1;
            interval++;
        }
    }

    uint32_t *ctrl = ictx_ctrl(s->ictx);
    uint32_t *slot_ctx = ictx_slot_ctx(s->ictx);
    uint32_t *epc = ictx_ep_ctx(s->ictx, ctx_idx);
    memset(ctrl, 0, (size_t)xhc.ctx_sz);
    memset(slot_ctx, 0, (size_t)xhc.ctx_sz);
    slot_ctx[0] = XHCI_SLOT_CTX_ENTRIES(ctx_idx);
    ep_ctx_fill(epc, &s->in, XHCI_EP_INT_IN, mps, interval);
    ctrl[1] = XHCI_ADD_SLOT | XHCI_ADD_CTX(ctx_idx);
    ctrl[2] = XHCI_ICTX_CONFIG_1;

    if (cmd_ctx_op(XHCI_TRB_CONFIG_EP, slot_id, VIRT_TO_PHYS(s->ictx)) < 0) {
        kprintf("[usb] slot %u: configure endpoint failed (cc=%u)\n",
                slot_id, xhc.cmd_cc);
        return -EIO;
    }

    uint64_t daif = spin_lock_irqsave(&xhc.lock);
    s->in_ep_id = ctx_idx;
    s->in_mps   = mps;
    struct xhci_trb t;
    memset(&t, 0, sizeof(t));
    t.p0  = (uint32_t)VIRT_TO_PHYS(s->in_buf);
    t.p1  = (uint32_t)(VIRT_TO_PHYS(s->in_buf) >> 32);
    t.p2  = mps;
    t.ctl = XHCI_TRB_TYPE(XHCI_TRB_NORMAL) | XHCI_TRB_IOC;
    ring_put(&s->in, &t);
    db_ring(slot_id, s->in_ep_id);
    s->in_armed = true;
    spin_unlock_irqrestore(&xhc.lock, daif);
    return 0;
}

void xhci_set_report_handler(xhci_report_fn fn) {
    uint64_t daif = spin_lock_irqsave(&xhc.lock);
    xhc.report_fn = fn;
    spin_unlock_irqrestore(&xhc.lock, daif);
}

/* --- Enumeration: one device on one root-hub port --- */

static void enumerate_port(uint8_t port, uint8_t speed) {
    uint8_t slot_id = 0;
    if (cmd_enable_slot(&slot_id) < 0) {
        kprintf("[usb] xhci @ 0:%02x.%d: enable slot port %u failed (cc=%u)\n",
                xhc.pci_dev, xhc.fn, port, xhc.cmd_cc);
        return;
    }
    if (slot_id == 0 || slot_id > XHCI_MAX_DEV_SLOTS) {
        return;
    }

    struct xhci_slot *s = &xhc.slots[slot_id];
    memset(s, 0, sizeof(*s));
    s->id    = slot_id;
    s->port  = port;
    s->speed = speed;
    /* EP0 max packet size until the device descriptor says otherwise: the
     * USB default for the port speed (8 for low speed, 64 for full and
     * high speed, 512 for SuperSpeed); the class layer corrects it via
     * Evaluate Context if the descriptor differs */
    s->mps0 = (speed == 4U) ? 512U : (speed == 2U ? 8U : 64U);

    void *ictx = palloc_zero();
    void *ctl_page = palloc_zero();
    void *in_page  = palloc_zero();
    void *buf_page = palloc_zero();
    if (!ictx || !ctl_page || !in_page || !buf_page) {
        kprintf("[usb] xhci @ 0:%02x.%d: out of memory for port %u\n",
                xhc.pci_dev, xhc.fn, port);
        return;
    }
    s->ictx = (uint64_t)(uintptr_t)ictx;
    s->in_buf = (uint8_t *)buf_page;
    ring_init(&s->ctl, (struct xhci_trb *)ctl_page, VIRT_TO_PHYS(ctl_page));
    ring_init(&s->in, (struct xhci_trb *)in_page, VIRT_TO_PHYS(in_page));

    /* DCBAA[slot] points at the controller's output device context (PA!) */
    uint64_t *dcbaa = (uint64_t *)PHYS_TO_VIRT(xhc.dcbaa);
    dcbaa[slot_id] = xhc.devctx + (uint64_t)slot_id * XHCI_NUM_CTXS * xhc.ctx_sz;
    __asm__ volatile("dsb sy" ::: "memory");

    /* Address Device: input context carries slot context (port, speed) and
     * the EP0 context (control ring) */
    uint32_t *ctrl = ictx_ctrl(s->ictx);
    uint32_t *slot_ctx = ictx_slot_ctx(s->ictx);
    uint32_t *ep0 = ictx_ep_ctx(s->ictx, 1);
    slot_ctx[0] = XHCI_SLOT_CTX_ENTRIES(1) | XHCI_SLOT_SPEED(speed);
    slot_ctx[1] = XHCI_SLOT_ROOT_PORT(port);
    ep_ctx_fill(ep0, &s->ctl, XHCI_EP_CONTROL, s->mps0, 0);
    ctrl[1] = XHCI_ADD_SLOT | XHCI_ADD_CTX(1);
    ctrl[2] = XHCI_ICTX_CONFIG_1;
    if (cmd_ctx_op(XHCI_TRB_ADDRESS_DEV, slot_id, VIRT_TO_PHYS(s->ictx)) < 0) {
        kprintf("[usb] xhci @ 0:%02x.%d: address device port %u failed (cc=%u)\n",
                xhc.pci_dev, xhc.fn, port, xhc.cmd_cc);
        return;
    }

    s->present = true;
    xhc.devs[xhc.n_devs].slot_id = slot_id;
    xhc.devs[xhc.n_devs].port    = port;
    xhc.devs[xhc.n_devs].speed   = speed;
    xhc.devs[xhc.n_devs].mps0    = s->mps0;
    xhc.devs[xhc.n_devs].vendor  = 0;
    xhc.devs[xhc.n_devs].product = 0;
    xhc.n_devs++;
}

/* --- Controller bring-up --- */

static int xhci_reset(void) {
    /* Stop, wait for HCHalted, then HCRST and wait for CNR to clear
     * (spec 4.6.1); every step bounded. */
    op_write(XHCI_OP_USBCMD, op_read(XHCI_OP_USBCMD) & ~(uint32_t)XHCI_CMD_RUN);
    if (!wait_reg32(xhc.op + XHCI_OP_USBSTS, XHCI_ST_HCHALT, XHCI_ST_HCHALT,
                    XHCI_RESET_TICKS)) {
        return -EIO;
    }
    op_write(XHCI_OP_USBCMD, op_read(XHCI_OP_USBCMD) | XHCI_CMD_HCRST);
    if (!wait_reg32(xhc.op + XHCI_OP_USBSTS, XHCI_ST_CNR, 0,
                    XHCI_RESET_TICKS)) {
        return -EIO;
    }
    if (op_read(XHCI_OP_USBCMD) & XHCI_CMD_HCRST) {
        return -EIO;
    }
    return 0;
}

uint32_t xhci_init(void) {
    if (!pci_has_ecam()) {
        return 0; /* board without PCIe: no-op */
    }

    /* Own PCI scan (the VirtIO probe only matches the VirtIO vendor): all
     * bus-0 device/function slots, class code 0x0C0330 = xHCI. */
    uintptr_t ecam = PHYS_TO_VIRT(g_board.pci_ecam_pa);
    uintptr_t cfg = 0;
    uint32_t pci_dev = 0;
    uint8_t fn = 0;
    for (uint32_t d = 0; d < PCI_MAX_DEVICES && cfg == 0; d++) {
        for (uint8_t f = 0; f < 8; f++) {
            uintptr_t c = ecam + PCI_ECAM_DEV_OFFSET(d) + ((uintptr_t)f << 12);
            if (pci_cfg_read16(c, PCI_REG_VENDOR_DEVICE) == 0xFFFFU) {
                continue;
            }
            uint32_t rev_class = pci_cfg_read32(c, 0x08U);
            if ((rev_class >> 8) == 0x0C0330U) {
                cfg = c;
                pci_dev = d;
                fn = f;
                break;
            }
        }
    }
    if (cfg == 0) {
        return 0;
    }

    uint16_t vid = pci_cfg_read16(cfg, PCI_REG_VENDOR_DEVICE);
    uint16_t did = pci_cfg_read16(cfg, PCI_REG_VENDOR_DEVICE + 2U);
    memset(&xhc, 0, sizeof(xhc));
    spin_init(&xhc.lock);
    xhc.pci_dev = pci_dev;
    xhc.fn = fn;

    /* Apple's Virtualization.framework exposes its own xHCI at 00:08.0
     * (0x106b:0x1a06, class 0x0C0330), measured on macOS 27.0.1 (26A434).
     * Its model is stricter than QEMU's, and every violation is fatal to the
     * whole VM ("Internal Virtualization error"): a 32-bit write to the
     * command register (hence the BAR path below), CONFIG after DCBAAP and
     * a control transfer whose stage TRBs are chained (see those sites).
     * Its virtual devices also take no HID class request and no SET_INTERFACE
     * (see usbhid.c). */
    bool apple_vz = (vid == 0x106bU);

    uint64_t bar_pa[6];
    uint64_t bar_sz[6];
    uint64_t bar0;
    uint64_t bar0_sz;
    if (apple_vz) {
        /* VZ owns this device's config space -- 32-bit writes to the
         * command/status register terminate the VM -- so the BARs are
         * programmed by hand (32-bit BAR0 from the MMIO32 window) and decode
         * is enabled with a narrow 16-bit command write. */
        kprintf("[usb] xhci @ 0:%02x.%d: %04x:%04x (Apple Virtualization xHCI)\n",
                pci_dev, fn, vid, did);
        memset(bar_pa, 0, sizeof(bar_pa));
        memset(bar_sz, 0, sizeof(bar_sz));
        bar0 = pci_mmio32_alloc(0x1000);
        bar0_sz = 0x1000;
        bar_pa[0] = bar0;
        bar_sz[0] = bar0_sz;
        mmio_write32(cfg + PCI_REG_BAR0, (uint32_t)bar0);
        mmio_write16(cfg + PCI_REG_COMMAND, PCI_CMD_MEM_ENABLE |
                                             PCI_CMD_BUS_MASTER);
    } else {
        pci_assign_bars(cfg, bar_pa, bar_sz);

        /* QEMU virt hands 64-bit BARs out of the 512 GiB MMIO64 window,
         * which is outside the kernel's 39-bit direct map entirely.
         * Re-house any BAR the direct map cannot reach into the 32-bit MMIO
         * window the FDT advertises (the kernel is the firmware here):
         * bounded to unreachable addresses only, from the shared window
         * allocator, logged on the console, and never for BARs already in
         * a reachable window. */
        for (uint32_t b = 0; b < 6U; b++) {
            uint64_t pa = bar_pa[b];
            if (pa == 0UL) {
                continue;
            }
            bool mapped = pa < 0x140000000UL ||
                          (pa >= 0x4000000000UL && pa < 0x4400000000UL);
            if (mapped) {
                continue;
            }
            uint32_t off = PCI_REG_BAR0 + b * 4U;
            uint32_t lo = pci_cfg_read32(cfg, off);
            uint64_t new_pa = pci_mmio32_alloc(bar_sz[b]);
            pci_cfg_write32(cfg, off, (uint32_t)new_pa);
            bar_pa[b] = new_pa;
            if (((lo >> 1) & 3U) == 2U && b < 5U) {
                pci_cfg_write32(cfg, off + 4U, 0U); /* 64-bit BAR upper */
                b++;
            }
            kprintf("[usb] xhci @ 0:%02x.%d: BAR%u re-housed 0x%lx -> 0x%lx\n",
                    pci_dev, fn, b, pa, new_pa);
        }

        bar0 = bar_pa[0];
        bar0_sz = bar_sz[0];
        if (bar0 == 0UL || bar0_sz < 0x1000UL) {
            kprintf("[usb] xhci @ 0:%02x.%d: no usable BAR0 (%04x:%04x)\n",
                    pci_dev, fn, vid, did);
            return 0;
        }
        pci_enable_mem_busmaster(cfg);
    }

    uintptr_t cap = PHYS_TO_VIRT(bar0);
    uint8_t caplen = mmio_read8(cap + XHCI_CAP_CAPLENGTH);
    xhc.op = cap + caplen;
    xhc.rt = cap + mmio_read32(cap + XHCI_CAP_RTSOFF);
    xhc.db = cap + mmio_read32(cap + XHCI_CAP_DBOFF);

    uint32_t hcs1 = mmio_read32(cap + XHCI_CAP_HCSPARAMS1);
    uint32_t hcs2 = mmio_read32(cap + XHCI_CAP_HCSPARAMS2);
    uint32_t hcc1 = mmio_read32(cap + XHCI_CAP_HCCPARAMS1);
    uint8_t max_slots_hw = (uint8_t)(hcs1 & 0xFFU);
    xhc.max_ports = (uint8_t)(hcs1 >> 24);
    xhc.n_scratch = (uint8_t)(((hcs2 >> 27) << 5) | ((hcs2 >> 21) & 0x1FU));
    xhc.ctx_sz    = (hcc1 & (1U << 2)) ? 64U : 32U;
    if (max_slots_hw == 0) {
        max_slots_hw = 1;
    }

    if (xhci_reset() < 0) {
        kprintf("[usb] xhci @ 0:%02x.%d: controller reset failed (%04x:%04x)\n",
                pci_dev, fn, vid, did);
        return 0;
    }
    if ((op_read(XHCI_OP_PAGESIZE) & 1U) == 0U) {
        kprintf("[usb] xhci @ 0:%02x.%d: no 4 KiB page support\n",
                pci_dev, fn);
        return 0;
    }

    /* Shared structures.  DCBAA and the output contexts are sized for the
     * hardware's slot count even though MaxSlotsEn is capped.  Each slot's
     * output device context is 33 contexts wide (slot + 32 endpoints) --
     * the regions must not overlap. */
    xhc.slots_en = (max_slots_hw < XHCI_MAX_DEV_SLOTS) ? max_slots_hw
                                                       : XHCI_MAX_DEV_SLOTS;
    size_t ctx_bytes = (size_t)(max_slots_hw + 1U) * XHCI_NUM_CTXS * xhc.ctx_sz;
    size_t ctx_pages = (ctx_bytes + PAGE_SIZE - 1UL) / PAGE_SIZE;

    void *dcbaa_p = palloc_contiguous(ctx_pages);
    void *devctx_p = palloc_contiguous(ctx_pages);
    void *cmd_page = palloc_zero();
    void *ev_page  = palloc_zero();
    void *erst_page = palloc_zero();
    void *scratch_p = (xhc.n_scratch > 0)
                          ? palloc_contiguous((size_t)xhc.n_scratch + 1U)
                          : NULL;
    if (!dcbaa_p || !devctx_p || !cmd_page || !ev_page || !erst_page ||
        (xhc.n_scratch > 0 && !scratch_p)) {
        kprintf("[usb] xhci @ 0:%02x.%d: out of memory for controller structures\n",
                pci_dev, fn);
        return 0;
    }
    xhc.dcbaa  = VIRT_TO_PHYS(dcbaa_p);  /* controller reads PAs, not VAs */
    xhc.devctx = VIRT_TO_PHYS(devctx_p);
    ring_init(&xhc.cmd, (struct xhci_trb *)cmd_page, VIRT_TO_PHYS(cmd_page));
    xhc.ev       = (struct xhci_trb *)ev_page;
    xhc.ev_pa    = VIRT_TO_PHYS(ev_page);
    xhc.ev_idx   = 0;
    xhc.ev_cycle = 1;

    memset(dcbaa_p, 0, ctx_pages * PAGE_SIZE);
    memset(devctx_p, 0, ctx_pages * PAGE_SIZE);
    uint64_t *dcbaa = (uint64_t *)dcbaa_p;
    if (xhc.n_scratch > 0) {
        /* DCBAA[0] points at the scratchpad buffer array */
        uint64_t arr  = VIRT_TO_PHYS(scratch_p);
        uint64_t bufs = arr + PAGE_SIZE;
        uint64_t *sp = (uint64_t *)scratch_p;
        for (uint8_t i = 0; i < xhc.n_scratch; i++) {
            sp[i] = bufs + (uint64_t)i * PAGE_SIZE;
        }
        dcbaa[0] = arr;
    }

    /* ERST: one segment of RING_TRBS events */
    uint64_t *erst = (uint64_t *)erst_page;
    memset(erst, 0, PAGE_SIZE);
    erst[0] = xhc.ev_pa;
    erst[1] = RING_TRBS;

    /* CONFIG goes before DCBAAP: Apple's controller takes its copy of the
     * device context array when DCBAAP is written, sized by the MaxSlotsEn
     * in force at that moment, and asserts on a slot beyond it. */
    op_write(XHCI_OP_CONFIG, xhc.slots_en);
    op_write(XHCI_OP_DCBAAP + 0, (uint32_t)xhc.dcbaa);
    op_write(XHCI_OP_DCBAAP + 4, (uint32_t)(xhc.dcbaa >> 32));
    {
        uint64_t cr = xhc.cmd.pa | 1UL; /* Ring Cycle State = 1 */
        op_write(XHCI_OP_CRCR + 0, (uint32_t)cr);
        op_write(XHCI_OP_CRCR + 4, (uint32_t)(cr >> 32));
    }

    rt_write(XHCI_IR_ERSTSZ, 1);
    {
        uint64_t ba = VIRT_TO_PHYS(erst_page);
        rt_write(XHCI_IR_ERSTBA_LO, (uint32_t)ba);
        rt_write(XHCI_IR_ERSTBA_HI, (uint32_t)(ba >> 32));
        uint64_t erdp = xhc.ev_pa;
        rt_write(XHCI_IR_ERDP_LO, (uint32_t)((erdp & ~0xFUL) | XHCI_ERDP_EHB));
        rt_write(XHCI_IR_ERDP_HI, (uint32_t)(erdp >> 32));
    }

    /* Run.  Interrupts stay off (INTE = 0): everything is poll-driven. */
    op_write(XHCI_OP_USBCMD, op_read(XHCI_OP_USBCMD) | XHCI_CMD_RUN);
    if (!wait_reg32(xhc.op + XHCI_OP_USBSTS, XHCI_ST_HCHALT, 0,
                    XHCI_RESET_TICKS)) {
        kprintf("[usb] xhci @ 0:%02x.%d: controller did not start\n",
                pci_dev, fn);
        return 0;
    }

    /* Polling active from here on: commands and transfers during port
     * enumeration complete through xhci_poll() inside the wait loops. */
    xhc.ready = true;

    for (uint8_t port = 1; port <= xhc.max_ports; port++) {
        uintptr_t psc_reg = xhc.op + XHCI_OP_PORTSC + (port - 1U) * 16U;
        uint32_t psc = mmio_read32(psc_reg);
        if ((psc & XHCI_PSC_CCS) == 0) {
            continue;
        }
        mmio_write32(psc_reg, (psc & ~XHCI_PSC_W1C) | XHCI_PSC_PR);
        if (!wait_reg32(psc_reg, XHCI_PSC_PR, 0, XHCI_PORT_TICKS)) {
            kprintf("[usb] xhci @ 0:%02x.%d: port %u reset timeout\n",
                    pci_dev, fn, port);
            continue;
        }
        psc = mmio_read32(psc_reg);
        if ((psc & XHCI_PSC_PED) == 0) {
            kprintf("[usb] xhci @ 0:%02x.%d: port %u not enabled after reset\n",
                    pci_dev, fn, port);
            continue;
        }
        uint8_t speed = (uint8_t)((psc >> XHCI_PSC_SPEED_SHIFT) &
                                  XHCI_PSC_SPEED_MASK);
        if (speed == 0) {
            speed = 1; /* full-speed default */
        }
        enumerate_port(port, speed);
    }

    kprintf("[usb] xhci @ 0:%02x.%d: %04x:%04x ready (slots %u, ports %u, csz %u, scratch %u, poll mode)\n",
            pci_dev, fn, vid, did, xhc.slots_en, xhc.max_ports, xhc.ctx_sz,
            xhc.n_scratch);
    return xhc.n_devs;
}

uint32_t xhci_dev_count(void) {
    return xhc.n_devs;
}

struct xhci_usb_dev *xhci_dev(uint32_t i) {
    if (i >= xhc.n_devs) {
        return NULL;
    }
    return &xhc.devs[i];
}
