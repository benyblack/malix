#include "gic.h"
#include "arch.h"
#include "board.h"
#include "kprintf.h"

static uintptr_t gicd_base;
static uintptr_t gicc_base;

#define GICD_CTLR          (gicd_base + 0x000UL)
#define GICD_TYPER         (gicd_base + 0x004UL)
#define GICD_ISENABLER(n)  (gicd_base + 0x100UL + 4UL * (n))
#define GICD_ICENABLER(n)  (gicd_base + 0x180UL + 4UL * (n))
#define GICD_ICPENDR(n)    (gicd_base + 0x280UL + 4UL * (n))
#define GICD_IPRIORITYR(n) (gicd_base + 0x400UL + 4UL * (n))
#define GICD_ITARGETSR(n)  (gicd_base + 0x800UL + 4UL * (n))
#define GICD_SGIR          (gicd_base + 0xF00UL)

#define GICC_CTLR          (gicc_base + 0x000UL)
#define GICC_PMR           (gicc_base + 0x004UL)
#define GICC_IAR           (gicc_base + 0x00CUL)
#define GICC_EOIR          (gicc_base + 0x010UL)

static void gicv2_init_cpu(void) {
    /* Banked per-CPU registers for SGIs (0..15) and PPIs (16..31) */
    mmio_write32(GICD_ICENABLER(0), 0xFFFFFFFFU);
    mmio_write32(GICD_ICPENDR(0), 0xFFFFFFFFU);

    for (uint32_t i = 0; i < 8U; i++) {
        mmio_write32(GICD_IPRIORITYR(i), 0xA0A0A0A0U);
    }

    /* Enable SGI 0 (wakeup) and timer PPI for this CPU */
    uint32_t mask = (1U << IRQ_SGI_WAKEUP);
    if (g_board.timer_irq < 32U) {
        mask |= (1U << g_board.timer_irq);
    }
    mmio_write32(GICD_ISENABLER(0), mask);

    /* Configure CPU interface: allow all priorities and enable */
    mmio_write32(GICC_PMR, 0xFFU);
    mmio_write32(GICC_CTLR, 1U);
}

static void gicv2_init(void) {
    gicd_base = PHYS_TO_VIRT(g_board.gicd_pa);
    gicc_base = PHYS_TO_VIRT(g_board.gicc_pa);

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
    gicv2_init_cpu();
}

static void gicv2_enable_irq(uint32_t irq) {
    uint32_t reg = irq / 32U;
    uint32_t bit = irq % 32U;
    mmio_write32(GICD_ISENABLER(reg), 1U << bit);
}

static void gicv2_send_sgi_others(uint32_t sgi) {
    __asm__ volatile("dsb ishst" ::: "memory");
    mmio_write32(GICD_SGIR, (1U << 24) | (sgi & 0xFU));
}

static uint32_t gicv2_ack_irq(void) {
    return mmio_read32(GICC_IAR);
}

static void gicv2_eoi_irq(uint32_t iar) {
    mmio_write32(GICC_EOIR, iar);
}

static const struct gic_ops gicv2_ops = {
    .name            = "GICv2",
    .init            = gicv2_init,
    .init_cpu        = gicv2_init_cpu,
    .enable_irq      = gicv2_enable_irq,
    .send_sgi_others = gicv2_send_sgi_others,
    .ack_irq         = gicv2_ack_irq,
    .eoi_irq         = gicv2_eoi_irq,
};

static const struct gic_ops *active_gic;

void gic_init(void) {
    if (g_board.gic_version != 2U) {
        kpanic("gic: unsupported GIC version %u (only GICv2 is supported)",
               g_board.gic_version);
    }
    if (g_board.gicd_pa == 0 || g_board.gicc_pa == 0) {
        kpanic("gic: missing GICD/GICC base address (d=0x%lx, c=0x%lx)",
               g_board.gicd_pa, g_board.gicc_pa);
    }
    active_gic = &gicv2_ops;
    active_gic->init();
}

void gic_init_cpu(void) {
    active_gic->init_cpu();
}

void gic_enable_irq(uint32_t irq) {
    active_gic->enable_irq(irq);
}

void gic_send_sgi_others(uint32_t sgi) {
    active_gic->send_sgi_others(sgi);
}

uint32_t gic_ack_irq(void) {
    return active_gic->ack_irq();
}

void gic_eoi_irq(uint32_t iar) {
    active_gic->eoi_irq(iar);
}
