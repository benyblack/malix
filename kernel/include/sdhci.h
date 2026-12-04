#ifndef MALIX_SDHCI_H
#define MALIX_SDHCI_H

/*
 * SDHCI (Standard Host Controller) front-end for the BCM2711 SD/MMC
 * controllers: the Arasan "EMMC" SDHCI at 0xFE300000 (VC 0x7E300000) and
 * EMMC2 at 0xFE340000, both TYPE_SYSBUS_SDHCI in QEMU's raspi4b machine.
 *
 * The driver is PIO-only (the QEMU controllers advertise no SDMA/ADMA in
 * capareg 0x52134b4) with polling loops and bounded timeouts; GIC interrupts
 * are not required.  Card protocol commands run through the generic SD core
 * (kernel/sd.c).
 *
 * Register offsets and bit layouts follow the QEMU v10 hw/sd/sdhci.c model
 * (which itself follows the SD Host Controller Standard Specification):
 * note QEMU's SDHC_CARD_PRESENT (0x10000) deviates from the spec's
 * Card-Inserted bit 12, so both are accepted when probing for a card.
 */

#include <malix/types.h>

/* --- Register offsets --- */
#define SDHCI_REG_SYSAD        0x00
#define SDHCI_REG_BLKSIZE      0x04 /* [11:0] block size, [31:16] blocks count */
#define SDHCI_REG_ARGUMENT     0x08
#define SDHCI_REG_TRNMOD       0x0C /* [15:0] transfer mode, [31:16] cmd reg */
#define SDHCI_REG_CMDREG       0x0E
#define SDHCI_REG_RSP0         0x10
#define SDHCI_REG_RSP1         0x14
#define SDHCI_REG_RSP2         0x18
#define SDHCI_REG_RSP3         0x1C
#define SDHCI_REG_BDATA        0x20 /* Buffer Data Port (PIO) */
#define SDHCI_REG_PRNSTS       0x24
#define SDHCI_REG_HOSTCTL      0x28
#define SDHCI_REG_PWRCON       0x29
#define SDHCI_REG_CLKCON       0x2C
#define SDHCI_REG_TIMEOUTCON   0x2E
#define SDHCI_REG_SWRST        0x2F
#define SDHCI_REG_NORINTSTS    0x30 /* [15:0] normal, [31:16] error status */
#define SDHCI_REG_NORINTSTSEN  0x34 /* status enable (err enable in [31:16]) */
#define SDHCI_REG_NORINTSIGEN  0x38 /* signal enable (interrupt mask) */
#define SDHCI_REG_CAPAB        0x40 /* 64-bit */
#define SDHCI_REG_MAXCURR      0x48 /* 64-bit */
#define SDHCI_REG_HCVER        0xFE

/* --- Transfer mode (TRNMOD) --- */
#define SDHCI_TRNS_DMA         0x0001 /* not used: capareg has no SDMA/ADMA */
#define SDHCI_TRNS_BLK_CNT_EN  0x0002
#define SDHCI_TRNS_ACMD12      0x0004
#define SDHCI_TRNS_READ        0x0010
#define SDHCI_TRNS_MULTI       0x0020
#define SDHCI_TRNMOD_MASK      0x0037

/* --- Command register --- */
#define SDHCI_CMDRSP_NONE      0x0000
#define SDHCI_CMDRSP_136       0x0001
#define SDHCI_CMDRSP_48        0x0002
#define SDHCI_CMDRSP_48_BUSY   0x0003
#define SDHCI_CMD_DATA_PRESENT 0x0020
#define SDHCI_CMD_IDX_SHIFT    8

/* --- Present state (PRNSTS) --- */
#define SDHCI_CMD_INHIBIT      0x00000001u
#define SDHCI_DATA_INHIBIT     0x00000002u
#define SDHCI_DAT_LINE_ACTIVE  0x00000004u
#define SDHCI_DOING_WRITE      0x00000100u
#define SDHCI_DOING_READ       0x00000200u
#define SDHCI_SPACE_AVAILABLE  0x00000400u
#define SDHCI_DATA_AVAILABLE   0x00000800u
/* Card Inserted: SDHCI spec bit 12; QEMU models it at bit 16 (0x10000). */
#define SDHCI_CARD_INSERTED    0x00001000u
#define SDHCI_CARD_PRESENT     0x00010000u /* QEMU layout */
#define SDHCI_WRITE_PROTECT    0x00080000u

/* --- Host control / power / clock --- */
#define SDHCI_HOSTCTL_4BIT     0x02
#define SDHCI_HOSTCTL_HIGHSPD  0x04
#define SDHCI_PWR_V33          (0x5 << 1) /* bus voltage select: 3.3 V */
#define SDHCI_POWER_ON         0x01
#define SDHCI_CLOCK_INT_EN     0x0001
#define SDHCI_CLOCK_INT_STABLE 0x0002
#define SDHCI_CLOCK_SDCLK_EN   0x0004
#define SDHCI_CLOCK_ALL        (SDHCI_CLOCK_INT_EN | SDHCI_CLOCK_INT_STABLE | \
                                SDHCI_CLOCK_SDCLK_EN)
#define SDHCI_RESET_ALL        0x01
#define SDHCI_RESET_CMD        0x02
#define SDHCI_RESET_DATA       0x04

/* --- Normal interrupt status bits --- */
#define SDHCI_NIS_CMDCMP       0x0001
#define SDHCI_NIS_TRSCMP       0x0002
#define SDHCI_NIS_WBUFRDY      0x0010
#define SDHCI_NIS_RBUFRDY      0x0020
#define SDHCI_NIS_INSERT       0x0040
#define SDHCI_NIS_REMOVE       0x0080
#define SDHCI_NIS_ERR          0x8000
#define SDHCI_NISEN_CMDCMP     0x0001
#define SDHCI_NISEN_TRSCMP     0x0002
#define SDHCI_NISEN_RBUFRDY    0x0020
#define SDHCI_NISEN_INSERT     0x0040
#define SDHCI_EISEN_CMDTIMEOUT 0x0001

#include "spinlock.h"

struct sdhci_host {
    uint64_t base_pa;            /* physical base of the register window */
    uint32_t irq;                /* GIC INTID (informational; driver polls) */
    const char *name;            /* "emmc" / "emmc2" for logs */
    uint16_t hcver;              /* host controller version register */
    uint64_t capareg;            /* capabilities (no DMA, PIO-only) */
    uint32_t rca;                /* card relative address (CMD3) */
    uint64_t capacity_sectors;   /* total 512-byte sectors (from CSD) */
    bool     sdhc;               /* CCS: block addressing (vs SDSC byte) */
    bool     present;            /* identified and selected */
    struct spinlock io_lock;     /* serialises command+PIO sequences */
};

/* Probe the given controller: reset it, enable the clock, detect a card and
 * run the SD identification sequence.  Returns 0 and fills *h on success;
 * negative errno when the controller is absent, times out, or no card is
 * present (boot must continue either way). */
int sdhci_probe_controller(struct sdhci_host *h, uint64_t base_pa,
                           uint32_t irq, const char *name);

/* Board bring-up (raspi4b only): probe both BCM2711 controllers, identify a
 * card on whichever has one.  Never hangs; safe with no card attached. */
void sdhci_early_probe(void);

/* Block I/O on an identified card (512-byte sectors, translated to byte
 * addresses for SDSC cards internally). */
int sdhci_blk_read(struct sdhci_host *h, uint64_t sector, uint32_t count,
                   void *buf);
int sdhci_blk_write(struct sdhci_host *h, uint64_t sector, uint32_t count,
                    const void *buf);

uint64_t sdhci_capacity_sectors(const struct sdhci_host *h);
bool     sdhci_card_is_sdhc(const struct sdhci_host *h);
bool     sdhci_card_present(const struct sdhci_host *h);

#endif /* MALIX_SDHCI_H */
