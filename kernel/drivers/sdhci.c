/*
 * SDHCI front-end (PIO, polling) for the BCM2711 SD controllers.
 *
 * Behaviour matches QEMU's hw/sd/sdhci.c model exactly:
 *  - SDHC_CMD_INHIBIT is never set by the QEMU model on issue, so command
 *    completion is polled via the Normal Interrupt Status Command-Complete
 *    bit (enable + write-1-to-clear), not via the Present State bits.
 *  - The controllers have pending-insert-quirk: the card-insert status bit
 *    only latches once Card Insertion Status Enable is written to 0x34; a
 *    card present at reset already shows in PRNSTS.
 *  - All data moves through the Buffer Data Port (0x20) as sequential 32-bit
 *    accesses; the model refills/flushes its FIFO synchronously.
 */
#include "arch.h"
#include "board.h"
#include "kprintf.h"
#include "kstring.h"
#include "sdhci.h"

#define POLL_MAX_ITERS 1000000u

static inline uintptr_t sdhci_va(const struct sdhci_host *h, uint32_t off) {
    return PHYS_TO_VIRT(h->base_pa + off);
}

static uint32_t sdhci_rd(const struct sdhci_host *h, uint32_t off) {
    return mmio_read32(sdhci_va(h, off));
}

static void sdhci_wr(const struct sdhci_host *h, uint32_t off, uint32_t val) {
    mmio_write32(sdhci_va(h, off), val);
}

static uint8_t sdhci_rd8(const struct sdhci_host *h, uint32_t off) {
    return mmio_read8(sdhci_va(h, off));
}

static uint16_t sdhci_rd16(const struct sdhci_host *h, uint32_t off) {
    return mmio_read16(sdhci_va(h, off));
}

static void sdhci_wr16(const struct sdhci_host *h, uint32_t off, uint16_t val) {
    mmio_write16(sdhci_va(h, off), val);
}

static void sdhci_wr8(const struct sdhci_host *h, uint32_t off, uint8_t val) {
    mmio_write8(sdhci_va(h, off), val);
}

#define SDHCI_ETIMEDOUT 110

/* Wait until (prnsts & mask) == 0 (bits clear) with a bounded poll. */
static int sdhci_wait_idle(const struct sdhci_host *h) {
    for (uint32_t i = 0; i < POLL_MAX_ITERS; i++) {
        if ((sdhci_rd(h, SDHCI_REG_PRNSTS) & (SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT)) == 0) {
            return 0;
        }
    }
    return -SDHCI_ETIMEDOUT;
}

/* Wait until a normal-interrupt-status bit (or error) latches; clears it. */
static int sdhci_wait_nis(const struct sdhci_host *h, uint16_t bit,
                          uint16_t *err_out) {
    for (uint32_t i = 0; i < POLL_MAX_ITERS; i++) {
        uint32_t sts = sdhci_rd(h, SDHCI_REG_NORINTSTS);
        if (sts & SDHCI_NIS_ERR) {
            if (err_out) {
                *err_out = (uint16_t)(sts >> 16);
            }
            sdhci_wr16(h, SDHCI_REG_NORINTSTS, SDHCI_NIS_ERR);
            return -EIO;
        }
        if (sts & bit) {
            sdhci_wr16(h, SDHCI_REG_NORINTSTS, bit);
            return 0;
        }
    }
    return -SDHCI_ETIMEDOUT;
}

bool sdhci_card_present(const struct sdhci_host *h) {
    uint32_t prnsts = sdhci_rd(h, SDHCI_REG_PRNSTS);
    return (prnsts & (SDHCI_CARD_PRESENT | SDHCI_CARD_INSERTED)) != 0;
}

/* ------------------------------------------------------------------ */
/* Probe / identification (milestone 1: bring-up + diagnostics)        */
/* ------------------------------------------------------------------ */

int sdhci_probe_controller(struct sdhci_host *h, uint64_t base_pa,
                           uint32_t irq, const char *name) {
    memset(h, 0, sizeof(*h));
    h->base_pa = base_pa;
    h->irq = irq;
    h->name = name;

    uint32_t ver = sdhci_rd16(h, SDHCI_REG_HCVER);
    uint64_t cap = sdhci_rd(h, SDHCI_REG_CAPAB) |
                   ((uint64_t)sdhci_rd(h, SDHCI_REG_CAPAB + 4) << 32);
    uint32_t prnsts = sdhci_rd(h, SDHCI_REG_PRNSTS);
    kprintf("[sdhci] %s base=0x%llx irq=%u hcver=0x%x capareg=0x%llx prnsts=0x%x\n",
            name, (unsigned long long)base_pa, irq, ver,
            (unsigned long long)cap, prnsts);

    if (!sdhci_card_present(h)) {
        kprintf("[sdhci] %s: no card present\n", name);
        return -ENODEV;
    }

    /* Software reset (write via the byte lane of SWRST at 0x2F). */
    sdhci_wr8(h, SDHCI_REG_SWRST, SDHCI_RESET_ALL);
    for (uint32_t i = 0; i < POLL_MAX_ITERS; i++) {
        if ((sdhci_rd8(h, SDHCI_REG_SWRST) & SDHCI_RESET_ALL) == 0) {
            break;
        }
    }
    /* Clock: internal oscillator on, wait stable, then gate the SD bus. */
    sdhci_wr16(h, SDHCI_REG_CLKCON, SDHCI_CLOCK_INT_EN);
    for (uint32_t i = 0; i < POLL_MAX_ITERS; i++) {
        if (sdhci_rd16(h, SDHCI_REG_CLKCON) & SDHCI_CLOCK_INT_STABLE) {
            break;
        }
    }
    sdhci_wr16(h, SDHCI_REG_CLKCON, SDHCI_CLOCK_ALL);
    /* Bus voltage 3.3 V + power on. */
    sdhci_wr8(h, SDHCI_REG_PWRCON, SDHCI_PWR_V33 | SDHCI_POWER_ON);
    /* Status enables: command/transfer complete + (for the quirk) insert. */
    sdhci_wr(h, SDHCI_REG_NORINTSTSEN,
               SDHCI_NISEN_CMDCMP | SDHCI_NISEN_TRSCMP | SDHCI_NISEN_RBUFRDY |
                   SDHCI_NISEN_INSERT | ((uint32_t)SDHCI_EISEN_CMDTIMEOUT << 16));
    sdhci_wr16(h, SDHCI_REG_NORINTSTS, 0xFFFF); /* clear latched status */
    prnsts = sdhci_rd(h, SDHCI_REG_PRNSTS);
    kprintf("[sdhci] %s: reset ok, clk on, prnsts=0x%x norintsts=0x%x\n",
            name, prnsts, sdhci_rd16(h, SDHCI_REG_NORINTSTS));

    h->present = true;
    return 0;
}

void sdhci_identify_probe(struct sdhci_host *h) {
    /* CMD0: GO_IDLE_STATE, no response. */
    if (sdhci_wait_idle(h) < 0) {
        kprintf("[sdhci] %s: CMD0 busy timeout\n", h->name);
        return;
    }
    sdhci_wr(h, SDHCI_REG_ARGUMENT, 0);
    sdhci_wr(h, SDHCI_REG_TRNMOD, 0); /* cmdreg[15:0] = 0: no response */
    int rc = sdhci_wait_nis(h, SDHCI_NIS_CMDCMP, NULL);
    kprintf("[sdhci] %s: CMD0 rc=%d\n", h->name, rc);

    /* CMD8: SEND_IF_COND, R7 (arg 0x1AA echoed back on v2.00+ cards). */
    if (sdhci_wait_idle(h) < 0) {
        return;
    }
    sdhci_wr(h, SDHCI_REG_ARGUMENT, 0x1AAu);
    sdhci_wr(h, SDHCI_REG_TRNMOD,
             ((8u << SDHCI_CMD_IDX_SHIFT) | SDHCI_CMDRSP_48) << 16);
    rc = sdhci_wait_nis(h, SDHCI_NIS_CMDCMP, NULL);
    kprintf("[sdhci] %s: CMD8 rc=%d rsp0=0x%x\n", h->name, rc,
            rc == 0 ? sdhci_rd(h, SDHCI_REG_RSP0) : 0);

    /* ACMD41 loop: CMD55 + SD_SEND_OP_COND with HCS, poll the OCR busy bit. */
    uint32_t ocr = 0;
    bool ready = false;
    for (uint32_t attempt = 0; attempt < 64; attempt++) {
        if (sdhci_wait_idle(h) < 0) {
            kprintf("[sdhci] %s: CMD55 busy timeout\n", h->name);
            return;
        }
        sdhci_wr(h, SDHCI_REG_ARGUMENT, 0);
        sdhci_wr(h, SDHCI_REG_TRNMOD,
                 ((55u << SDHCI_CMD_IDX_SHIFT) | SDHCI_CMDRSP_48) << 16);
        if (sdhci_wait_nis(h, SDHCI_NIS_CMDCMP, NULL) < 0) {
            kprintf("[sdhci] %s: CMD55 failed\n", h->name);
            return;
        }

        if (sdhci_wait_idle(h) < 0) {
            kprintf("[sdhci] %s: ACMD41 busy timeout\n", h->name);
            return;
        }
        sdhci_wr(h, SDHCI_REG_ARGUMENT, 0x40FF8000u); /* HCS | window */
        sdhci_wr(h, SDHCI_REG_TRNMOD,
                 ((41u << SDHCI_CMD_IDX_SHIFT) | SDHCI_CMDRSP_48) << 16);
        if (sdhci_wait_nis(h, SDHCI_NIS_CMDCMP, NULL) < 0) {
            kprintf("[sdhci] %s: ACMD41 failed\n", h->name);
            return;
        }
        ocr = sdhci_rd(h, SDHCI_REG_RSP0);
        if (ocr & 0x80000000u) {
            ready = true;
            break;
        }
    }
    kprintf("[sdhci] %s: ACMD41 ready=%d ocr=0x%x (%s)\n", h->name, ready, ocr,
            (ocr & 0x40000000u) ? "SDHC" : "SDSC");
}

/* Board bring-up: probe the two BCM2711 controllers in order and run the
 * SD identification sequence on whichever one has a card.  Only the
 * raspi4b board has these controllers; other boards never probe them. */
void sdhci_early_probe(void) {
#if defined(BOARD_RASPI4B)
    static struct sdhci_host hosts[2];

    static const struct {
        uint64_t    pa;
        uint32_t    irq;
        const char *name;
    } slots[2] = {
        { BOARD_SDHCI0_PA, BOARD_SDHCI0_IRQ, "emmc" },
        { BOARD_SDHCI1_PA, BOARD_SDHCI1_IRQ, "emmc2" },
    };

    for (size_t i = 0; i < 2; i++) {
        int rc = sdhci_probe_controller(&hosts[i], slots[i].pa, slots[i].irq,
                                        slots[i].name);
        if (rc == 0) {
            sdhci_identify_probe(&hosts[i]);
        }
    }
#else
    /* Not a BCM2711 board: nothing to probe. */
#endif
}
