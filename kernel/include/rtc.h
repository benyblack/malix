#ifndef MALIX_RTC_H
#define MALIX_RTC_H

#include <malix/types.h>

/* The clock of the machine, the one that keeps the time while no kernel
 * runs (kernel/drivers/rtc.c).  The wall clock is read from it where the
 * machine has one, and written to it whenever the time is set, so that a
 * reboot finds it again. */

void rtc_init(void);
bool rtc_present(void);
/* The seconds since the epoch that the clock says now: false where the
 * machine has no clock the kernel knows */
bool rtc_read(uint32_t *seconds);
/* What the clock is to say now, to the second: false where it cannot */
bool rtc_write(uint32_t seconds);

#endif /* MALIX_RTC_H */
