#include "rtc.h"
#include "arch.h"
#include "board.h"
#include "kprintf.h"

/* The real-time clock the device tree names: an ARM PL031, which QEMU's virt
 * machine has and whose time is the host's.  It counts the seconds since the
 * epoch in one register, and one register is written to set it.  The ID
 * registers of the AMBA peripheral are read before it is believed, and a
 * place that does not answer them is no clock.  The interrupt it can raise
 * at a match is left alone: nothing here waits for one. */

#define RTC_DR    0x00U /* the time now, seconds since the epoch */
#define RTC_LR    0x08U /* written: the time from now, to the second */
#define RTC_CR    0x0CU /* bit 0 starts the counter */
#define RTC_CR_EN 0x01U
#define RTC_PID   0xFE0U /* the peripheral's ID, four bytes */
#define RTC_CID   0xFF0U /* the PrimeCell's ID, four bytes */

static const uint32_t pl031_pid[4] = { 0x31U, 0x10U, 0x14U, 0x00U };
static const uint32_t pl031_cid[4] = { 0x0DU, 0xF0U, 0x05U, 0xB1U };

static uintptr_t rtc_base; /* where the clock answers, 0 where there is none */

static bool reads(uintptr_t base, uint32_t reg, const uint32_t *want) {
    for (uint32_t i = 0; i < 4U; i++) {
        if (mmio_read32(base + reg + 4U * i) != want[i]) {
            return false;
        }
    }
    return true;
}

void rtc_init(void) {
    rtc_base = 0;
    if (g_board.rtc_pa == 0) {
        return;
    }
    uintptr_t base = (uintptr_t)PHYS_TO_VIRT(g_board.rtc_pa);
    if (!reads(base, RTC_PID, pl031_pid) || !reads(base, RTC_CID, pl031_cid)) {
        kprintf("[rtc] the device tree names a clock at %lx that is not a PL031\n",
                (unsigned long)g_board.rtc_pa);
        return;
    }
    mmio_write32(base + RTC_CR, RTC_CR_EN);
    rtc_base = base;
}

bool rtc_present(void) {
    return rtc_base != 0;
}

bool rtc_read(uint32_t *seconds) {
    if (rtc_base == 0 || seconds == NULL) {
        return false;
    }
    *seconds = mmio_read32(rtc_base + RTC_DR);
    return true;
}

bool rtc_write(uint32_t seconds) {
    if (rtc_base == 0) {
        return false;
    }
    mmio_write32(rtc_base + RTC_LR, seconds);
    return true;
}
