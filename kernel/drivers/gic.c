#include "gic.h"
#include "arch.h"
#include "board.h"
#include "kprintf.h"
#include "smp.h"

static uintptr_t gicd_base;
static uintptr_t gicc_base;
static uintptr_t gicr_base;
static uintptr_t gicr_cpu_base[MAX_CPUS];
static uint64_t  gicv3_boot_aff;

#define GICD_CTLR          (gicd_base + 0x000UL)
#define GICD_TYPER         (gicd_base + 0x004UL)
#define GICD_IGROUPR(n)    (gicd_base + 0x080UL + 4UL * (n))
#define GICD_ISENABLER(n)  (gicd_base + 0x100UL + 4UL * (n))
#define GICD_ICENABLER(n)  (gicd_base + 0x180UL + 4UL * (n))
#define GICD_ICPENDR(n)    (gicd_base + 0x280UL + 4UL * (n))
#define GICD_ICACTIVER(n)  (gicd_base + 0x380UL + 4UL * (n))
#define GICD_IPRIORITYR(n) (gicd_base + 0x400UL + 4UL * (n))
#define GICD_ITARGETSR(n)  (gicd_base + 0x800UL + 4UL * (n))
#define GICD_SGIR          (gicd_base + 0xF00UL)
#define GICD_IROUTER(irq)  (gicd_base + 0x6000UL + 8UL * (irq))

#define GICD_CTLR_ENABLE_G1NS (1U << 1)
#define GICD_CTLR_ARE_NS      (1U << 4)
#define GICD_CTLR_RWP         (1U << 31)

#define GICC_CTLR          (gicc_base + 0x000UL)
#define GICC_PMR           (gicc_base + 0x004UL)
#define GICC_IAR           (gicc_base + 0x00CUL)
#define GICC_EOIR          (gicc_base + 0x010UL)

#define GICR_STRIDE        0x20000UL
#define GICR_SGI_OFF       0x10000UL
#define GICR_TYPER         0x0008UL
#define GICR_WAKER         0x0014UL
#define GICR_IGROUPR0      0x0080UL
#define GICR_ISENABLER0    0x0100UL
#define GICR_ICENABLER0    0x0180UL
#define GICR_ICPENDR0      0x0280UL
#define GICR_ICACTIVER0    0x0380UL
#define GICR_IPRIORITYR(n) (0x0400UL + 4UL * (n))
#define GICR_IGRPMODR0     0x0D00UL

#define GICR_TYPER_LAST    (1UL << 4)
#define GICR_WAKER_PSLEEP  (1U << 1)
#define GICR_WAKER_CASLEEP (1U << 2)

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

/* --- GICv3 backend (system-register CPU interface + per-CPU redistributors) --- */

static inline uint64_t read_mpidr_el1(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(v));
    return v;
}

static inline uint64_t gicv3_read_sre(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, S3_0_C12_C12_5" : "=r"(v));
    return v;
}

static inline void gicv3_write_sre(uint64_t v) {
    __asm__ volatile("msr S3_0_C12_C12_5, %0\n\tisb" :: "r"(v) : "memory");
}

static inline void gicv3_write_pmr(uint64_t v) {
    __asm__ volatile("msr S3_0_C4_C6_0, %0" :: "r"(v) : "memory");
}

static inline void gicv3_write_bpr1(uint64_t v) {
    __asm__ volatile("msr S3_0_C12_C12_3, %0" :: "r"(v) : "memory");
}

static inline void gicv3_write_ctlr(uint64_t v) {
    __asm__ volatile("msr S3_0_C12_C12_4, %0" :: "r"(v) : "memory");
}

static inline void gicv3_write_igrpen1(uint64_t v) {
    __asm__ volatile("msr S3_0_C12_C12_7, %0\n\tisb" :: "r"(v) : "memory");
}

static void gicv3_wait_rwp(void) {
    for (uint32_t spin = 0; spin < 1000000U; spin++) {
        if ((mmio_read32(GICD_CTLR) & GICD_CTLR_RWP) == 0U) {
            return;
        }
    }
}

static uintptr_t gicv3_find_rd(void) {
    uint64_t mpidr = read_mpidr_el1();
    uint32_t aff = (uint32_t)((mpidr & 0x00FFFFFFUL) | ((mpidr >> 8) & 0xFF000000UL));

    for (uint32_t i = 0; i < 64U; i++) {
        uintptr_t rd = gicr_base + (uintptr_t)i * GICR_STRIDE;
        uint64_t typer = mmio_read64(rd + GICR_TYPER);
        if ((uint32_t)(typer >> 32) == aff) {
            return rd;
        }
        if ((typer & GICR_TYPER_LAST) != 0UL) {
            break;
        }
    }
    return gicr_base + (uintptr_t)smp_cpu_id() * GICR_STRIDE;
}

static uintptr_t gicv3_current_rd(void) {
    uint32_t cpu = smp_cpu_id();
    if (cpu < MAX_CPUS && gicr_cpu_base[cpu] != 0) {
        return gicr_cpu_base[cpu];
    }
    uintptr_t rd = gicv3_find_rd();
    if (cpu < MAX_CPUS) {
        gicr_cpu_base[cpu] = rd;
    }
    return rd;
}

static void gicv3_init_cpu(void) {
    uintptr_t rd = gicv3_find_rd();
    uint32_t cpu = smp_cpu_id();
    if (cpu < MAX_CPUS) {
        gicr_cpu_base[cpu] = rd;
    }

    /* Wake this CPU's redistributor */
    uint32_t waker = mmio_read32(rd + GICR_WAKER);
    waker &= ~GICR_WAKER_PSLEEP;
    mmio_write32(rd + GICR_WAKER, waker);
    for (uint32_t spin = 0; spin < 1000000U; spin++) {
        if ((mmio_read32(rd + GICR_WAKER) & GICR_WAKER_CASLEEP) == 0U) {
            break;
        }
    }

    /* Configure banked SGIs (0..15) and PPIs (16..31) in Group 1 NS */
    uintptr_t sgi = rd + GICR_SGI_OFF;
    mmio_write32(sgi + GICR_IGROUPR0, 0xFFFFFFFFU);
    mmio_write32(sgi + GICR_IGRPMODR0, 0U);
    mmio_write32(sgi + GICR_ICENABLER0, 0xFFFFFFFFU);
    mmio_write32(sgi + GICR_ICPENDR0, 0xFFFFFFFFU);
    mmio_write32(sgi + GICR_ICACTIVER0, 0xFFFFFFFFU);

    for (uint32_t i = 0; i < 8U; i++) {
        mmio_write32(sgi + GICR_IPRIORITYR(i), 0xA0A0A0A0U);
    }

    uint32_t mask = (1U << IRQ_SGI_WAKEUP);
    if (g_board.timer_irq < 32U) {
        mask |= (1U << g_board.timer_irq);
    }
    mmio_write32(sgi + GICR_ISENABLER0, mask);

    /* Enable GICv3 system-register CPU interface */
    gicv3_write_sre(gicv3_read_sre() | 1UL);
    gicv3_write_pmr(0xFFUL);
    gicv3_write_bpr1(0UL);
    gicv3_write_ctlr(0UL);
    gicv3_write_igrpen1(1UL);
}

static void gicv3_init(void) {
    gicd_base = PHYS_TO_VIRT(g_board.gicd_pa);
    gicr_base = PHYS_TO_VIRT(g_board.gicr_pa != 0 ? g_board.gicr_pa : g_board.gicc_pa);

    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        gicr_cpu_base[i] = 0;
    }

    uint64_t mpidr = read_mpidr_el1();
    gicv3_boot_aff = (mpidr & 0x00FFFFFFUL) | (mpidr & 0xFF00000000UL);

    /* Disable distributor while configuring SPIs */
    mmio_write32(GICD_CTLR, 0U);
    gicv3_wait_rwp();

    uint32_t typer = mmio_read32(GICD_TYPER);
    uint32_t max_lines = 32U * ((typer & 0x1FU) + 1U);
    if (max_lines > 1020U) {
        max_lines = 1020U;
    }

    for (uint32_t i = 1U; i < max_lines / 32U; i++) {
        mmio_write32(GICD_ICENABLER(i), 0xFFFFFFFFU);
        mmio_write32(GICD_ICPENDR(i), 0xFFFFFFFFU);
        mmio_write32(GICD_ICACTIVER(i), 0xFFFFFFFFU);
        mmio_write32(GICD_IGROUPR(i), 0xFFFFFFFFU);
    }

    for (uint32_t i = 8U; i < max_lines / 4U; i++) {
        mmio_write32(GICD_IPRIORITYR(i), 0xA0A0A0A0U);
    }

    /* Enable affinity routing before programming GICD_IROUTER */
    mmio_write32(GICD_CTLR, GICD_CTLR_ARE_NS);
    gicv3_wait_rwp();

    for (uint32_t irq = 32U; irq < max_lines; irq++) {
        mmio_write64(GICD_IROUTER(irq), gicv3_boot_aff);
    }

    /* Enable Group 1 Non-secure SPI delivery */
    mmio_write32(GICD_CTLR, GICD_CTLR_ARE_NS | GICD_CTLR_ENABLE_G1NS);
    gicv3_wait_rwp();

    /* Configure boot CPU redistributor and system-register CPU interface */
    gicv3_init_cpu();
}

static void gicv3_enable_irq(uint32_t irq) {
    if (irq < 32U) {
        uintptr_t sgi = gicv3_current_rd() + GICR_SGI_OFF;
        uint32_t grp = mmio_read32(sgi + GICR_IGROUPR0);
        mmio_write32(sgi + GICR_IGROUPR0, grp | (1U << irq));
        mmio_write32(sgi + GICR_ISENABLER0, 1U << irq);
    } else {
        uint32_t reg = irq / 32U;
        uint32_t bit = irq % 32U;
        uint32_t grp = mmio_read32(GICD_IGROUPR(reg));
        mmio_write32(GICD_IGROUPR(reg), grp | (1U << bit));
        mmio_write64(GICD_IROUTER(irq), gicv3_boot_aff);
        mmio_write32(GICD_ISENABLER(reg), 1U << bit);
    }
}

static void gicv3_send_sgi_others(uint32_t sgi) {
    /* IRM=1 (bit 40): all PEs except self; INTID in bits [27:24] */
    uint64_t val = (1UL << 40) | ((uint64_t)(sgi & 0xFU) << 24);
    __asm__ volatile(
        "dsb ishst\n\t"
        "msr S3_0_C12_C11_5, %0\n\t"
        "isb"
        :: "r"(val) : "memory"
    );
}

static uint32_t gicv3_ack_irq(void) {
    uint64_t iar;
    __asm__ volatile("mrs %0, S3_0_C12_C12_0\n\tdsb sy" : "=r"(iar) :: "memory");
    return (uint32_t)iar;
}

static void gicv3_eoi_irq(uint32_t iar) {
    uint64_t v = (uint64_t)iar;
    __asm__ volatile("msr S3_0_C12_C12_1, %0\n\tisb" :: "r"(v) : "memory");
}

static const struct gic_ops gicv3_ops = {
    .name            = "GICv3",
    .init            = gicv3_init,
    .init_cpu        = gicv3_init_cpu,
    .enable_irq      = gicv3_enable_irq,
    .send_sgi_others = gicv3_send_sgi_others,
    .ack_irq         = gicv3_ack_irq,
    .eoi_irq         = gicv3_eoi_irq,
};

static const struct gic_ops *active_gic;

void gic_init(void) {
    if (g_board.gic_version == 2U) {
        if (g_board.gicd_pa == 0 || g_board.gicc_pa == 0) {
            kpanic("gic: missing GICD/GICC base address (d=0x%lx, c=0x%lx)",
                   g_board.gicd_pa, g_board.gicc_pa);
        }
        active_gic = &gicv2_ops;
    } else if (g_board.gic_version == 3U) {
        uint64_t rpa = g_board.gicr_pa != 0 ? g_board.gicr_pa : g_board.gicc_pa;
        if (g_board.gicd_pa == 0 || rpa == 0) {
            kpanic("gic: missing GICD/GICR base address (d=0x%lx, r=0x%lx)",
                   g_board.gicd_pa, rpa);
        }
        active_gic = &gicv3_ops;
    } else {
        kpanic("gic: unsupported GIC version %u", g_board.gic_version);
    }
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
