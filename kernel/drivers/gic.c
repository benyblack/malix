#include "gic.h"
#include "arch.h"

#define GICD_CTLR          (GICD_BASE + 0x000UL)
#define GICD_TYPER         (GICD_BASE + 0x004UL)
#define GICD_ISENABLER(n)  (GICD_BASE + 0x100UL + 4UL * (n))
#define GICD_ICENABLER(n)  (GICD_BASE + 0x180UL + 4UL * (n))
#define GICD_ICPENDR(n)    (GICD_BASE + 0x280UL + 4UL * (n))
#define GICD_IPRIORITYR(n) (GICD_BASE + 0x400UL + 4UL * (n))
#define GICD_ITARGETSR(n)  (GICD_BASE + 0x800UL + 4UL * (n))
#define GICD_SGIR          (GICD_BASE + 0xF00UL)

#define GICC_CTLR          (GICC_BASE + 0x000UL)
#define GICC_PMR           (GICC_BASE + 0x004UL)
#define GICC_IAR           (GICC_BASE + 0x00CUL)
#define GICC_EOIR          (GICC_BASE + 0x010UL)

void gic_init_cpu(void) {
    /* Banked per-CPU registers for SGIs (0..15) and PPIs (16..31) */
    mmio_write32(GICD_ICENABLER(0), 0xFFFFFFFFU);
    mmio_write32(GICD_ICPENDR(0), 0xFFFFFFFFU);

    for (uint32_t i = 0; i < 8U; i++) {
        mmio_write32(GICD_IPRIORITYR(i), 0xA0A0A0A0U);
    }

    /* Enable SGI 0 (wakeup) and PPI 30 (EL1 physical timer) for this CPU */
    mmio_write32(GICD_ISENABLER(0), (1U << IRQ_SGI_WAKEUP) | (1U << IRQ_TIMER_PHYS));

    /* Configure CPU interface: allow all priorities and enable */
    mmio_write32(GICC_PMR, 0xFFU);
    mmio_write32(GICC_CTLR, 1U);
}

void gic_init(void) {
    /* Disable distributor while configuring */
    mmio_write32(GICD_CTLR, 0);

    uint32_t typer = mmio_read32(GICD_TYPER);
    uint32_t max_lines = 32U * ((typer & 0x1FU) + 1U);
    if (max_lines > 1020U) {
        max_lines = 1020U;
    }

    for (uint32_t i = 0; i < max_lines / 32U; i++) {
        mmio_write32(GICD_ICENABLER(i), 0xFFFFFFFFU);
        mmio_write32(GICD_ICPENDR(i), 0xFFFFFFFFU);
    }

    /* Set default priority (0xA0) for all IRQs */
    for (uint32_t i = 0; i < max_lines / 4U; i++) {
        mmio_write32(GICD_IPRIORITYR(i), 0xA0A0A0A0U);
    }

    /* Route all SPIs (IRQ >= 32) to CPU 0 */
    for (uint32_t i = 8; i < max_lines / 4U; i++) {
        mmio_write32(GICD_ITARGETSR(i), 0x01010101U);
    }

    /* Enable distributor */
    mmio_write32(GICD_CTLR, 1U);

    /* Configure boot CPU interface and banked SGI/PPIs */
    gic_init_cpu();
}

void gic_enable_irq(uint32_t irq) {
    uint32_t reg = irq / 32U;
    uint32_t bit = irq % 32U;
    mmio_write32(GICD_ISENABLER(reg), 1U << bit);
}

void gic_send_sgi_others(uint32_t sgi) {
    __asm__ volatile("dsb ishst" ::: "memory");
    mmio_write32(GICD_SGIR, (1U << 24) | (sgi & 0xFU));
}

uint32_t gic_ack_irq(void) {
    return mmio_read32(GICC_IAR);
}

void gic_eoi_irq(uint32_t iar) {
    mmio_write32(GICC_EOIR, iar);
}
