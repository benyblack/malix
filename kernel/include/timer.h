#ifndef MALIX_TIMER_H
#define MALIX_TIMER_H

#include <malix/types.h>

#define TIMER_HZ 100U

void     timer_init(void);
void     timer_init_cpu(void);
void     timer_handle_irq(void);
uint64_t timer_ticks(void);
uint64_t timer_uptime_ms(void);

#endif /* MALIX_TIMER_H */
