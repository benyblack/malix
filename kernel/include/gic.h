#ifndef MALIX_GIC_H
#define MALIX_GIC_H

#include <malix/types.h>

void     gic_init(void);
void     gic_enable_irq(uint32_t irq);
uint32_t gic_ack_irq(void);
void     gic_eoi_irq(uint32_t iar);

#endif /* MALIX_GIC_H */
