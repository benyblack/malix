#ifndef MALIX_GIC_H
#define MALIX_GIC_H

#include <malix/types.h>

/* Backend ops table allowing GICv2 and future GICv3 drivers to plug in cleanly */
struct gic_ops {
    const char *name;
    void     (*init)(void);
    void     (*init_cpu)(void);
    void     (*enable_irq)(uint32_t irq);
    void     (*send_sgi_others)(uint32_t sgi);
    uint32_t (*ack_irq)(void);
    void     (*eoi_irq)(uint32_t iar);
};

void     gic_init(void);
void     gic_init_cpu(void);
void     gic_enable_irq(uint32_t irq);
void     gic_send_sgi_others(uint32_t sgi);
uint32_t gic_ack_irq(void);
void     gic_eoi_irq(uint32_t iar);

#endif /* MALIX_GIC_H */
