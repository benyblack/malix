#ifndef MALIX_TIMER_H
#define MALIX_TIMER_H

#include <malix/types.h>

#define TIMER_HZ 100U

void     timer_init(void);
void     timer_init_cpu(void);
void     timer_handle_irq(void);
uint64_t timer_ticks(void);
uint64_t timer_uptime_ms(void);

/* Nanosecond monotonic clock from cntpct_el0/cntfrq_el0 */
uint64_t timer_mono_ns(void);
/* Wall-clock time: BUILD_EPOCH + uptime (kernel-chosen epoch).  The seconds
 * are the nanoseconds cut: one clock for a file's time and for the time of
 * day, so that the two agree and neither runs backwards at the turn of a
 * second */
uint64_t timer_walltime_ns(void);
uint64_t timer_walltime_s(void);

/* Fast non-blocking PRNG (xorshift64, seeded from cntpct_el0) */
uint64_t rand64(void);
void     rand_bytes(void *buf, size_t n);

#endif /* MALIX_TIMER_H */
