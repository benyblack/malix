/*
 * SDHCI front-end (PIO, polling, bounded timeouts) plus the SD memory card
 * protocol core, for the BCM2711 SD controllers of the Raspberry Pi 4B:
 * the Arasan "EMMC" SDHCI at 0xFE300000 (where QEMU's raspi4b -sd card
 * lands) and EMMC2 at 0xFE340000 (the real hardware card slot).
 *
 * Protocol notes (matched against QEMU v10 hw/sd/sd.c and hw/sd/sdhci.c):
 *  - The model never sets Command-Inhibit on issue, so command completion
 *    is polled through the Normal Interrupt Status Command-Complete bit.
 *  - Error bits latch in the Error Interrupt Status register (0x32): a
 *    write of 1 there clears them.  Writing the Normal Interrupt Status
 *    register does not, and its Error Interrupt bit (bit 15) stays raised
 *    while any error bit is set, so a missed clear poisons every later
 *    command.
 *  - The controllers have pending-insert-quirk; a card present at reset
 *    already shows in PRNSTS.  Card detection is advisory only: the Pi 4
 *    slot has no card-detect switch, so identification is attempted even
 *    when the bit is clear (an empty controller fails with a timeout).
 *  - capareg 0x52134b4 advertises no SDMA/ADMA: all data moves through the
 *    Buffer Data Port as sequential 32-bit accesses.
 *  - Multi-block transfers are bracketed with CMD23 (SET_BLOCK_COUNT,
 *    supported by the model's spec-v3 card) so the card returns to
 *    transfer state by itself; a failed transfer is aborted with CMD12.
 *  - SDSC cards use byte addressing plus CMD16 block length; SDHC cards
 *    (CCS set in the ACMD41 OCR) use 512-byte block addressing.
 *  - Per the SD physical layer spec the bus runs at <= 400 kHz while the
 *    card is identified and at <= 25 MHz (default speed) for data.
 *
 * Boot must stay resilient: an absent controller, absent card or timeout
 * never hangs; every step is bounded.
 */
#include "arch.h"
#include "blkdev.h"
#include "board.h"
#include "kprintf.h"
#include "kstring.h"
#include "sdhci.h"
#include "spinlock.h"
#include "timer.h"

#define SDHCI_ETIMEDOUT 110

/* Poll budgets: TCG is slow but finite; these are generous yet bounded. */
#define POLL_MAX_ITERS   2000000u
#define ACMD41_ATTEMPTS  100u
#define XFER_MAX_BLOCKS  128u /* per blkdev chunk (blkcnt register is 16-bit) */

/* Bus speeds: f_OD (identification) and f_PP (default speed) of the SD
 * physical layer spec, in kHz. */
#define SD_CLK_IDENT_KHZ 400u
#define SD_CLK_DATA_KHZ  25000u
/* Base clock when the capabilities register reports 0 ("not supported");
 * BCM2711 EMMC2 is clocked at a fixed 50 MHz. */
#define SDHCI_BASE_KHZ_FALLBACK 50000u

/* --- Register access ---------------------------------------------------- */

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

/* --- Low-level waits ---------------------------------------------------- */

/* Wait for both command-inhibit bits clear, bounded. */
static int sdhci_wait_idle(const struct sdhci_host *h) {
    for (uint32_t i = 0; i < POLL_MAX_ITERS; i++) {
        if ((sdhci_rd(h, SDHCI_REG_PRNSTS) &
             (SDHCI_CMD_INHIBIT | SDHCI_DATA_INHIBIT)) == 0) {
            return 0;
        }
    }
    return -SDHCI_ETIMEDOUT;
}

/* Busy-wait ms milliseconds on the monotonic counter (bring-up only). */
static void sdhci_delay_ms(uint32_t ms) {
    uint64_t deadline = timer_mono_ns() + (uint64_t)ms * 1000000ull;
    while (timer_mono_ns() < deadline) {
        /* wait */
    }
}

/* Drop every latched status bit so a stale one cannot be mistaken for the
 * completion of the next command. */
static void sdhci_clear_status(const struct sdhci_host *h) {
    sdhci_wr16(h, SDHCI_REG_NORINTSTS, 0xFFFFu);
    sdhci_wr16(h, SDHCI_REG_ERRINTSTS, 0xFFFFu);
}

/* Wait until a normal-interrupt-status bit (or an error) latches, then
 * write 1 to clear it.  *err_out receives the error status when -EIO. */
static int sdhci_wait_nis(const struct sdhci_host *h, uint16_t bit,
                          uint16_t *err_out) {
    for (uint32_t i = 0; i < POLL_MAX_ITERS; i++) {
        uint32_t sts = sdhci_rd(h, SDHCI_REG_NORINTSTS);
        if (sts & SDHCI_NIS_ERR) {
            uint16_t errs = (uint16_t)(sts >> 16);
            if (errs == 0u) {
                errs = 0xFFFFu; /* raised without a cause: clear everything */
            }
            if (err_out) {
                *err_out = errs;
            }
            sdhci_wr16(h, SDHCI_REG_ERRINTSTS, errs);
            return -EIO;
        }
        if (sts & bit) {
            sdhci_wr16(h, SDHCI_REG_NORINTSTS, bit);
            return 0;
        }
    }
    return -SDHCI_ETIMEDOUT;
}

bool sdhci_card_inserted(const struct sdhci_host *h) {
    return (sdhci_rd(h, SDHCI_REG_PRNSTS) & SDHCI_CARD_INSERTED) != 0u;
}

/* --- Command layer ------------------------------------------------------ */

/* CMDREG response-type field */
#define RSP_NONE 0u
#define RSP_136  1u
#define RSP_48   2u
#define RSP_48B  3u

/* Issue a command (optionally with data present) and wait for completion.
 * On success *resp0 (if non-NULL) receives Response register 0, which for
 * 48-bit responses carries the 32-bit argument exactly as the card built
 * it (QEMU loads the first four response bytes big-endian). */
static int sd_cmd(struct sdhci_host *h, uint8_t idx, uint32_t arg,
                  uint32_t rsp, bool data, uint32_t trnmod,
                  uint32_t *resp0) {
    if (sdhci_wait_idle(h) < 0) {
        return -SDHCI_ETIMEDOUT;
    }
    sdhci_clear_status(h);
    sdhci_wr(h, SDHCI_REG_ARGUMENT, arg);
    uint32_t cmdreg = ((uint32_t)idx << SDHCI_CMD_IDX_SHIFT) | rsp |
                      (data ? SDHCI_CMD_DATA_PRESENT : 0u);
    /* A 32-bit write to TRNMOD (0x0C) sets transfer mode [15:0] and command
     * register [31:16]; writing the upper byte triggers the command. */
    sdhci_wr(h, SDHCI_REG_TRNMOD,
             (trnmod & SDHCI_TRNMOD_MASK) | (cmdreg << 16));
    int rc = sdhci_wait_nis(h, SDHCI_NIS_CMDCMP, NULL);
    if (rc == 0 && resp0 && rsp != RSP_NONE) {
        *resp0 = sdhci_rd(h, SDHCI_REG_RSP0);
    }
    return rc;
}

/* 136-bit response (R2: CID/CSD): QEMU packs the 16-byte payload into the
 * four response registers big-endian; rspreg[3] only holds bytes 0-2. */
static int sd_cmd_r2(struct sdhci_host *h, uint8_t idx, uint32_t arg,
                     uint8_t out[15]) {
    if (sdhci_wait_idle(h) < 0) {
        return -SDHCI_ETIMEDOUT;
    }
    sdhci_clear_status(h);
    sdhci_wr(h, SDHCI_REG_ARGUMENT, arg);
    uint32_t cmdreg = ((uint32_t)idx << SDHCI_CMD_IDX_SHIFT) | RSP_136;
    sdhci_wr(h, SDHCI_REG_TRNMOD, cmdreg << 16);
    int rc = sdhci_wait_nis(h, SDHCI_NIS_CMDCMP, NULL);
    if (rc < 0) {
        return rc;
    }
    uint32_t r0 = sdhci_rd(h, SDHCI_REG_RSP0);
    uint32_t r1 = sdhci_rd(h, SDHCI_REG_RSP1);
    uint32_t r2 = sdhci_rd(h, SDHCI_REG_RSP2);
    uint32_t r3 = sdhci_rd(h, SDHCI_REG_RSP3);
    /* out[0..2] = r3's 24 bits, out[3..6] = r2, out[7..10] = r1,
     * out[11..14] = r0 (each big-endian), byte 15 (CRC7) is not latched. */
    out[0]  = (uint8_t)(r3 >> 16);
    out[1]  = (uint8_t)(r3 >> 8);
    out[2]  = (uint8_t)r3;
    out[3]  = (uint8_t)(r2 >> 24);
    out[4]  = (uint8_t)(r2 >> 16);
    out[5]  = (uint8_t)(r2 >> 8);
    out[6]  = (uint8_t)r2;
    out[7]  = (uint8_t)(r1 >> 24);
    out[8]  = (uint8_t)(r1 >> 16);
    out[9]  = (uint8_t)(r1 >> 8);
    out[10] = (uint8_t)r1;
    out[11] = (uint8_t)(r0 >> 24);
    out[12] = (uint8_t)(r0 >> 16);
    out[13] = (uint8_t)(r0 >> 8);
    out[14] = (uint8_t)r0;
    return 0;
}

/* STOP_TRANSMISSION to resynchronise the card after a failed data transfer. */
static void sd_abort_transfer(struct sdhci_host *h) {
    uint32_t resp0 = 0;
    (void)sd_cmd(h, 12, 0, RSP_48B, false, 0, &resp0);
}

/* --- Controller bring-up ------------------------------------------------ */

/* Base clock in kHz from the capabilities register (bits 15:8 are MHz; 0
 * means "not supported"). */
static uint32_t sdhci_base_khz(const struct sdhci_host *h) {
    uint32_t mhz = (uint32_t)((h->capareg >> 8) & 0xFFu);
    return mhz != 0u ? mhz * 1000u : SDHCI_BASE_KHZ_FALLBACK;
}

/* Run the SD bus at or below khz_max.  SDHCI 3.00 divider: 0 = base clock,
 * otherwise base / (2 * div); the 10 bits sit in [15:8] with the top two in
 * [7:6].  The card clock is stopped while the divider changes. */
static void sdhci_set_sdclk(struct sdhci_host *h, uint32_t khz_max) {
    uint32_t base = sdhci_base_khz(h);
    uint32_t div  = (base + 2u * khz_max - 1u) / (2u * khz_max);
    if (div == 0u || div > 1023u) {
        div = 1u;
    }
    uint16_t clk =
        (uint16_t)(sdhci_rd16(h, SDHCI_REG_CLKCON) & ~SDHCI_CLOCK_SDCLK_EN);
    clk = (uint16_t)((clk & ~0xFFC0u) | (uint16_t)((div & 0xFFu) << 8) |
                     (uint16_t)((div >> 8) << 6));
    sdhci_wr16(h, SDHCI_REG_CLKCON, clk);
    sdhci_wr16(h, SDHCI_REG_CLKCON, clk | SDHCI_CLOCK_SDCLK_EN);
    sdhci_delay_ms(1);
}

/* Reset, power, clock and interrupt-status enables.  Returns 0 when the
 * controller registers read back plausibly. */
static int sdhci_controller_reset(struct sdhci_host *h) {
    uint32_t ver = sdhci_rd16(h, SDHCI_REG_HCVER);
    uint64_t cap = sdhci_rd(h, SDHCI_REG_CAPAB) |
                   ((uint64_t)sdhci_rd(h, SDHCI_REG_CAPAB + 4) << 32);
    if (ver == 0xFFFFFFFFu || cap == 0xFFFFFFFFFFFFFFFFull) {
        return -ENODEV; /* no register window (absent controller) */
    }
    h->hcver = (uint16_t)ver;
    h->capareg = cap;

    sdhci_wr8(h, SDHCI_REG_SWRST, SDHCI_RESET_ALL);
    for (uint32_t i = 0; i < POLL_MAX_ITERS; i++) {
        if ((sdhci_rd8(h, SDHCI_REG_SWRST) & SDHCI_RESET_ALL) == 0) {
            break;
        }
    }
    /* Internal clock on; the model latches INT_STABLE when INT_EN is set. */
    sdhci_wr16(h, SDHCI_REG_CLKCON, SDHCI_CLOCK_INT_EN);
    for (uint32_t i = 0; i < POLL_MAX_ITERS; i++) {
        if (sdhci_rd16(h, SDHCI_REG_CLKCON) & SDHCI_CLOCK_INT_STABLE) {
            break;
        }
    }
    /* Identification speed until the card is in transfer state. */
    sdhci_set_sdclk(h, SD_CLK_IDENT_KHZ);
    /* Bus voltage 3.3 V + power on (capareg supports V33/V18 windows). */
    sdhci_wr8(h, SDHCI_REG_PWRCON, SDHCI_PWR_V33 | SDHCI_POWER_ON);
    /* Completion status enables; SDHCI_EISEN_CMDTIMEOUT flags timeouts, and
     * the Card Insertion enable satisfies the pending-insert quirk. */
    sdhci_wr(h, SDHCI_REG_NORINTSTSEN,
             SDHCI_NISEN_CMDCMP | SDHCI_NISEN_TRSCMP | SDHCI_NISEN_RBUFRDY |
                 SDHCI_NISEN_INSERT | ((uint32_t)SDHCI_EISEN_CMDTIMEOUT << 16));
    sdhci_clear_status(h);
    /* SD physical layer: the card needs 1 ms after power-up and at least 74
     * clock cycles before the first command. */
    sdhci_delay_ms(2);
    return 0;
}

/* --- Card identification ------------------------------------------------ */

/* Parse CSD v1 (SDSC) or v2 (SDHC) into total sectors of 512 bytes. */
static int sd_capacity_from_csd(const uint8_t csd[15], uint64_t *sectors_out) {
    uint64_t bytes;
    if ((csd[0] & 0xC0u) == 0x40u) {
        /* CSD v2.0: device size = csd[7:9] 22 bits, unit 512 KiB */
        uint32_t csize = ((uint32_t)(csd[7] & 0x3Fu) << 16) |
                         ((uint32_t)csd[8] << 8) | csd[9];
        bytes = ((uint64_t)csize + 1u) * 512ull * 1024ull;
    } else {
        /* CSD v1.0: capacity = (csize+1) << (mult+2+read_bl_len) */
        uint32_t read_bl_len = csd[5] & 0x0Fu;
        uint32_t csize = ((uint32_t)(csd[6] & 0x03u) << 10) |
                         ((uint32_t)csd[7] << 2) | (csd[8] >> 6);
        uint32_t mult = (((uint32_t)csd[9] & 0x03u) << 1) | (csd[10] >> 7);
        if (read_bl_len > 11u) {
            return -EIO;
        }
        bytes = ((uint64_t)csize + 1u) << (mult + 2u + read_bl_len);
    }
    if (bytes < BLKDEV_SECTOR_SIZE) {
        return -EIO;
    }
    *sectors_out = bytes / BLKDEV_SECTOR_SIZE;
    return 0;
}

/* Full identification: CMD0, CMD8 (v2 voltage echo), ACMD41 loop with HCS,
 * CMD2 (CID), CMD3 (RCA), CMD9 (CSD), CMD7 (select), CMD16 for SDSC.
 * Returns 0 with h->present/capacity/sdhc filled in. */
static int sd_card_identify(struct sdhci_host *h) {
    uint32_t resp0 = 0;
    bool card_v2 = false;
    int rc;

    /* CMD0: GO_IDLE_STATE (no response). */
    rc = sd_cmd(h, 0, 0, RSP_NONE, false, 0, NULL);
    if (rc < 0) {
        kprintf("[sdhci] %s: CMD0 failed (%d)\n", h->name, rc);
        return rc;
    }

    /* CMD8: SEND_IF_COND -- SD v2 cards echo the check pattern back. */
    rc = sd_cmd(h, 8, 0x1AAu, RSP_48, false, 0, &resp0);
    if (rc == 0 && (resp0 & 0xFFu) == 0xAAu) {
        card_v2 = true;
    }

    /* ACMD41: SD_SEND_OP_COND with HCS (v2 only), poll power-up busy bit. */
    bool powered = false;
    uint32_t ocr = 0;
    for (uint32_t attempt = 0; attempt < ACMD41_ATTEMPTS; attempt++) {
        rc = sd_cmd(h, 55, 0, RSP_48, false, 0, NULL);
        if (rc < 0) {
            return rc; /* no card: the caller reports the outcome */
        }
        uint32_t acmd41_arg = 0x00FF8000u; /* voltage window 3.2-3.4 V + */
        if (card_v2) {
            acmd41_arg |= 0x40000000u;     /* HCS: host supports SDHC */
        }
        rc = sd_cmd(h, 41, acmd41_arg, RSP_48, false, 0, &resp0);
        if (rc < 0) {
            kprintf("[sdhci] %s: ACMD41 failed (%d)\n", h->name, rc);
            return rc;
        }
        ocr = resp0;
        if (ocr & 0x80000000u) {
            powered = true;
            break;
        }
    }
    if (!powered) {
        kprintf("[sdhci] %s: card never powered up (ocr=0x%x)\n", h->name, ocr);
        return -SDHCI_ETIMEDOUT;
    }
    h->sdhc = (ocr & 0x40000000u) != 0;

    /* CMD2: ALL_SEND_CID (R2). */
    uint8_t cid[15];
    rc = sd_cmd_r2(h, 2, 0, cid);
    if (rc < 0) {
        kprintf("[sdhci] %s: CMD2 failed (%d)\n", h->name, rc);
        return rc;
    }

    /* CMD3: SEND_RELATIVE_ADDR; the card picks its own RCA (upper half). */
    rc = sd_cmd(h, 3, 0, RSP_48, false, 0, &resp0);
    if (rc < 0) {
        kprintf("[sdhci] %s: CMD3 failed (%d)\n", h->name, rc);
        return rc;
    }
    h->rca = resp0 >> 16;

    /* CMD9: SEND_CSD (R2) -> capacity. */
    uint8_t csd[15];
    rc = sd_cmd_r2(h, 9, (uint32_t)h->rca << 16, csd);
    if (rc < 0) {
        kprintf("[sdhci] %s: CMD9 failed (%d)\n", h->name, rc);
        return rc;
    }
    uint64_t sectors = 0;
    rc = sd_capacity_from_csd(csd, &sectors);
    if (rc < 0 || sectors == 0) {
        kprintf("[sdhci] %s: bad CSD geometry\n", h->name);
        return -EIO;
    }
    h->capacity_sectors = sectors;

    /* CMD7: SELECT/DESELECT_CARD with the card's RCA -> transfer state. */
    rc = sd_cmd(h, 7, (uint32_t)h->rca << 16, RSP_48B, false, 0, &resp0);
    if (rc < 0) {
        kprintf("[sdhci] %s: CMD7 failed (%d)\n", h->name, rc);
        return rc;
    }

    /* CMD16: SET_BLOCKLEN 512 for SDSC byte-addressed cards (SDHC ignores
     * the block length and always uses 512-byte units). */
    if (!h->sdhc) {
        rc = sd_cmd(h, 16, BLKDEV_SECTOR_SIZE, RSP_48, false, 0, &resp0);
        if (rc < 0) {
            kprintf("[sdhci] %s: CMD16 failed (%d)\n", h->name, rc);
            return rc;
        }
    }

    /* The card is in transfer state: default speed is allowed from here. */
    sdhci_set_sdclk(h, SD_CLK_DATA_KHZ);
    h->present = true;
    return 0;
}

/* --- PIO data transfers -------------------------------------------------- */

/* Issue a block read/write of `count` sectors starting at `sector`
 * (512-byte units).  CMD23 + CMD18/25 keep the card in sync. */
static int sd_transfer_blocks(struct sdhci_host *h, uint64_t sector,
                              uint32_t count, uint8_t *buf, bool is_read) {
    if (count == 0 || count > XFER_MAX_BLOCKS) {
        return -EINVAL;
    }

    uint64_t addr = h->sdhc ? sector : sector * BLKDEV_SECTOR_SIZE;

    /* CMD23: SET_BLOCK_COUNT (spec v3.01+; the model's card supports it). */
    int rc = sd_cmd(h, 23, count, RSP_48, false, 0, NULL);
    if (rc < 0) {
        return rc;
    }

    /* Program block size (512) and count, then issue the data command:
     * the model starts the PIO transfer synchronously inside the command. */
    sdhci_wr(h, SDHCI_REG_BLKSIZE,
             ((uint32_t)count << 16) | BLKDEV_SECTOR_SIZE);
    uint32_t trnmod = SDHCI_TRNS_BLK_CNT_EN;
    if (count > 1u) {
        trnmod |= SDHCI_TRNS_MULTI;
    }
    if (is_read) {
        trnmod |= SDHCI_TRNS_READ;
    }
    rc = sd_cmd(h, is_read ? 18u : 25u, (uint32_t)addr, RSP_48, true, trnmod,
                NULL);
    if (rc < 0) {
        sd_abort_transfer(h);
        return rc;
    }

    uint32_t *words = (uint32_t *)(void *)buf;
    for (uint32_t blk = 0; blk < count; blk++) {
        uint16_t ready_bit = is_read ? SDHCI_DATA_AVAILABLE
                                     : SDHCI_SPACE_AVAILABLE;
        uint32_t i;
        for (i = 0; i < POLL_MAX_ITERS; i++) {
            if (sdhci_rd(h, SDHCI_REG_PRNSTS) & ready_bit) {
                break;
            }
        }
        if (i == POLL_MAX_ITERS) {
            kprintf("[sdhci] %s: %s timeout (block %u/%u)\n", h->name,
                    is_read ? "read" : "write", blk + 1u, count);
            sd_abort_transfer(h);
            return -SDHCI_ETIMEDOUT;
        }
        for (uint32_t w = 0; w < BLKDEV_SECTOR_SIZE / 4u; w++) {
            if (is_read) {
                words[(size_t)blk * (BLKDEV_SECTOR_SIZE / 4u) + w] =
                    sdhci_rd(h, SDHCI_REG_BDATA);
            } else {
                sdhci_wr(h, SDHCI_REG_BDATA,
                         words[(size_t)blk * (BLKDEV_SECTOR_SIZE / 4u) + w]);
            }
        }
    }

    /* Transfer-complete status (end transfer latches it for reads and
     * writes alike). */
    rc = sdhci_wait_nis(h, SDHCI_NIS_TRSCMP, NULL);
    if (rc < 0) {
        sd_abort_transfer(h);
        return rc;
    }
    return 0;
}

/* --- blkdev front ------------------------------------------------------- */

static int sd_bd_read(void *priv, uint64_t sector, uint32_t count, void *buf) {
    struct sdhci_host *h = (struct sdhci_host *)priv;
    if (!h || !h->present || !buf) {
        return -EINVAL;
    }
    uint8_t *dst = (uint8_t *)buf;
    while (count > 0) {
        uint32_t chunk = count > XFER_MAX_BLOCKS ? XFER_MAX_BLOCKS : count;
        uint64_t daif = spin_lock_irqsave(&h->io_lock);
        int rc = sd_transfer_blocks(h, sector, chunk, dst, true);
        spin_unlock_irqrestore(&h->io_lock, daif);
        if (rc < 0) {
            return rc;
        }
        sector += chunk;
        count -= chunk;
        dst += (size_t)chunk * BLKDEV_SECTOR_SIZE;
    }
    return 0;
}

static int sd_bd_write(void *priv, uint64_t sector, uint32_t count,
                       const void *buf) {
    struct sdhci_host *h = (struct sdhci_host *)priv;
    if (!h || !h->present || !buf) {
        return -EINVAL;
    }
    const uint8_t *src = (const uint8_t *)buf;
    while (count > 0) {
        uint32_t chunk = count > XFER_MAX_BLOCKS ? XFER_MAX_BLOCKS : count;
        uint64_t daif = spin_lock_irqsave(&h->io_lock);
        int rc = sd_transfer_blocks(h, sector, chunk, (uint8_t *)(void *)src,
                                    false);
        spin_unlock_irqrestore(&h->io_lock, daif);
        if (rc < 0) {
            return rc;
        }
        sector += chunk;
        count -= chunk;
        src += (size_t)chunk * BLKDEV_SECTOR_SIZE;
    }
    return 0;
}

/* --- Board bring-up ----------------------------------------------------- */

int sdhci_probe_controller(struct sdhci_host *h, uint64_t base_pa,
                           uint32_t irq, const char *name) {
    memset(h, 0, sizeof(*h));
    spin_init(&h->io_lock);
    h->base_pa = base_pa;
    h->irq = irq;
    h->name = name;

    int rc = sdhci_controller_reset(h);
    if (rc < 0) {
        return rc;
    }
    bool card_inserted = sdhci_card_inserted(h);

    rc = sd_card_identify(h);
    if (rc < 0) {
        if (!card_inserted) {
            kprintf("[sdhci] %s at 0x%llx (irq %u): no card present\n", name,
                    (unsigned long long)base_pa, irq);
        } else {
            kprintf("[sdhci] %s: card identification failed (%d)\n", h->name,
                    rc);
        }
        /* Nothing latched may survive a failed sequence: Error Interrupt
         * Status bit 15 masks every later completion. */
        uint16_t errs = sdhci_rd16(h, SDHCI_REG_ERRINTSTS);
        if (errs != 0u) {
            kprintf("[sdhci] %s: error status left latched (0x%04x)\n",
                    h->name, errs);
            sdhci_wr16(h, SDHCI_REG_ERRINTSTS, 0xFFFFu);
        }
        return rc;
    }

    uint64_t mib = (h->capacity_sectors * BLKDEV_SECTOR_SIZE) / (1024u * 1024u);
    kprintf("[sdhci] %s at 0x%llx (irq %u): SD card ready: %lu sectors "
            "(%lu MiB, %s)\n",
            name, (unsigned long long)base_pa, irq,
            (unsigned long)h->capacity_sectors, (unsigned long)mib,
            h->sdhc ? "SDHC block-addressed" : "SDSC byte-addressed");
    return 0;
}

/* Register an identified card as a blkdev and scan its MBR. */
static void sdhci_register_blkdev(struct sdhci_host *h) {
    struct blkdev *bd = blkdev_register("sd0", h->capacity_sectors,
                                        sd_bd_read, sd_bd_write, h);
    if (bd) {
        blkdev_scan_partitions(bd);
    }
}

/* Probe the BCM2711 controllers in order (QEMU wires the card onto the
 * Arasan EMMC at 0xFE300000, real hardware has the slot on EMMC2 at
 * 0xFE340000) and attach the first card found to the block layer. */
void sdhci_early_probe(void) {
#if defined(BOARD_RASPI4B)
    static struct sdhci_host hosts[2];

    for (uint32_t i = 0; i < BOARD_SDHCI_MAX; i++) {
        uint64_t base = g_board.sdhci_base[i];
        uint32_t irq = g_board.sdhci_irq[i];
        if (base == 0) {
            continue;
        }
        int rc = sdhci_probe_controller(&hosts[i], base, irq,
                                        i == 0 ? "emmc" : "emmc2");
        if (rc == 0 && !blkdev_find("sd0")) {
            sdhci_register_blkdev(&hosts[i]);
        }
    }
#else
    /* Not a BCM2711 board: nothing to probe. */
#endif
}
