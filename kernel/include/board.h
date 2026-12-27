#ifndef MALIX_BOARD_H
#define MALIX_BOARD_H

/*
 * Compile-time board defaults (selected via -DBOARD_VIRT, -DBOARD_RASPI4B, or -DBOARD_APPLEVZ).
 * Safe to include from both assembly (boot.S) and C code.
 * At runtime, kmain() overrides these fields from the live FDT when present.
 */

#if !defined(BOARD_VIRT) && !defined(BOARD_RASPI4B) && !defined(BOARD_APPLEVZ)
#define BOARD_VIRT 1
#endif

#if defined(BOARD_RASPI4B)

#define BOARD_NAME              "raspi4b"
#define BOARD_DEFAULT_MODEL     "Raspberry Pi 4 Model B"
#define BOARD_RAM_BASE          0x00000000
#define BOARD_RAM_SIZE          0x3C000000
#define BOARD_KERNEL_BASE       0x00080000
#define BOARD_UART_PA           0xFE201000
#define BOARD_UART_IRQ          153
#define BOARD_UART_IS_PL011     1
#define BOARD_GICD_PA           0xFF841000
#define BOARD_GICC_PA           0xFF842000
#define BOARD_GICR_PA           0
#define BOARD_GIC_VERSION       2
#define BOARD_TIMER_IRQ         30
#define BOARD_DEFAULT_CPUS      4
#define BOARD_DEFAULT_PSCI      0
#define BOARD_DEFAULT_SPIN_TBL  1
#define BOARD_SPIN_TABLE_BASE   0x000000D8
#define BOARD_HAS_DEF_VIRTIO    0
#define BOARD_PCI_ECAM_PA       0
#define BOARD_PCI_MMIO32_PA     0
#define BOARD_PCI_MMIO64_PA     0

/*
 * SD/MMC host controllers.  QEMU's raspi4b wires the -sd card onto the
 * Arasan "EMMC" SDHCI at 0xFE300000 (GIC INTID 158, shared with EMMC2);
 * a real Pi 4 has its card slot on EMMC2 at 0xFE340000 (INTID 94).  The
 * driver probes both at runtime; the live DTB overrides these defaults.
 */
#define BOARD_SDHCI0_PA         0xFE300000
#define BOARD_SDHCI0_IRQ        158
#define BOARD_SDHCI1_PA         0xFE340000
#define BOARD_SDHCI1_IRQ        94

/* TTBR1 early 1 GiB block layout: L1[0..2]=Normal RAM, L1[3]=Device MMIO (0xFC000000..) */
#define BOARD_L1_0_IS_RAM       1
#define BOARD_L1_1_IS_RAM       1
#define BOARD_L1_2_IS_RAM       1
#define BOARD_L1_3_IS_RAM       0
#define BOARD_TTBR0_L1_SLOT     0

#elif defined(BOARD_APPLEVZ)

#define BOARD_NAME              "applevz"
#define BOARD_DEFAULT_MODEL     "Apple Virtualization.framework"
#define BOARD_RAM_BASE          0x70000000
#define BOARD_RAM_SIZE          (128 * 1024 * 1024)
#define BOARD_KERNEL_BASE       0x70000000
#define BOARD_UART_PA           0
#define BOARD_UART_IRQ          0
#define BOARD_UART_IS_PL011     0
#define BOARD_GICD_PA           0x10000000
#define BOARD_GICR_PA           0x10010000
#define BOARD_GICC_PA           BOARD_GICR_PA
#define BOARD_GIC_VERSION       3
#define BOARD_TIMER_IRQ         30
#define BOARD_DEFAULT_CPUS      2
#define BOARD_DEFAULT_PSCI      1 /* HVC */
#define BOARD_DEFAULT_SPIN_TBL  0
#define BOARD_HAS_DEF_VIRTIO    0
#define BOARD_PCI_ECAM_PA       0x40000000
#define BOARD_PCI_MMIO32_PA     0x50000000
#define BOARD_PCI_MMIO64_PA     0x100000000

/*
 * TTBR1 early layout on Apple Virtualization.framework:
 *   L1[0] (0x00000000..0x3FFFFFFF): Device MMIO (GICD, GICR, RTC, GPIO)
 *   L1[1] (0x40000000..0x7FFFFFFF): L2 table (0x40000000..0x6FFFFFFF Device PCI,
 *                                              0x70000000..0x7FFFFFFF Normal WB RAM)
 *   L1[2] (0x80000000..0xBFFFFFFF): Normal WB RAM (for --mem > 256 MiB)
 *   L1[3] (0xC0000000..0xFFFFFFFF): Device MMIO
 *   L1[4] (0x100000000..0x13FFFFFFF): Device MMIO (PCI MMIO64 window)
 */
#define BOARD_L1_0_IS_RAM       0
#define BOARD_L1_1_IS_RAM       1
#define BOARD_L1_2_IS_RAM       1
#define BOARD_L1_3_IS_RAM       0
#define BOARD_TTBR0_L1_SLOT     1

#else /* BOARD_VIRT (default) */

#define BOARD_NAME              "virt"
#define BOARD_DEFAULT_MODEL     "linux,dummy-virt"
#define BOARD_RAM_BASE          0x40000000
#define BOARD_RAM_SIZE          (128 * 1024 * 1024)
#define BOARD_KERNEL_BASE       0x40200000
#define BOARD_UART_PA           0x09000000
#define BOARD_UART_IRQ          33
#define BOARD_UART_IS_PL011     1
#define BOARD_GICD_PA           0x08000000
#define BOARD_GICC_PA           0x08010000
#define BOARD_GICR_PA           0
#define BOARD_GIC_VERSION       2
#define BOARD_TIMER_IRQ         30
#define BOARD_DEFAULT_CPUS      1
#define BOARD_DEFAULT_PSCI      1 /* HVC */
#define BOARD_DEFAULT_SPIN_TBL  0
#define BOARD_HAS_DEF_VIRTIO    1
#define BOARD_VIRTIO_BASE       0x0A000000
#define BOARD_VIRTIO_STRIDE     0x00000200
#define BOARD_VIRTIO_COUNT      32
#define BOARD_VIRTIO_IRQ0       48
#define BOARD_PCI_ECAM_PA       0
#define BOARD_PCI_MMIO32_PA     0
#define BOARD_PCI_MMIO64_PA     0

/* TTBR1 early 1 GiB block layout: L1[0]=Device, L1[1..2]=Normal RAM, L1[3]=Device */
#define BOARD_L1_0_IS_RAM       0
#define BOARD_L1_1_IS_RAM       1
#define BOARD_L1_2_IS_RAM       1
#define BOARD_L1_3_IS_RAM       0
#define BOARD_TTBR0_L1_SLOT     1

#endif

#ifndef __ASSEMBLER__

#include <malix/types.h>
#include "fdt.h"

#define BOARD_MAX_CPUS 4U
#define BOARD_SDHCI_MAX 2U

struct board_sdhci_slot {
    uint64_t base;
    uint32_t irq;
};

enum board_psci_method {
    PSCI_METHOD_NONE = 0,
    PSCI_METHOD_HVC  = 1,
    PSCI_METHOD_SMC  = 2,
};

enum board_smp_method {
    SMP_METHOD_NONE       = 0,
    SMP_METHOD_PSCI       = 1,
    SMP_METHOD_SPIN_TABLE = 2,
};

struct board_virtio_dev {
    uint64_t base;
    uint64_t size;
    uint32_t irq;
};

struct board {
    char                   model[64];
    bool                   from_fdt;
    uint64_t               ram_base;
    uint64_t               ram_size;
    uint64_t               uart_pa;
    uint32_t               uart_irq;
    bool                   uart_is_pl011;
    uint64_t               rtc_pa; /* the clock the device tree names, 0 where there is none */
    uint64_t               gicd_pa;
    uint64_t               gicc_pa; /* GICC on GICv2, GICR base on GICv3 */
    uint64_t               gicr_pa; /* GICR base on GICv3 (0 on GICv2) */
    uint32_t               gic_version;
    uint32_t               timer_irq;
    uint32_t               num_cpus;
    enum board_psci_method psci_method;
    enum board_smp_method  smp_method;
    uint64_t               cpu_release_addr[BOARD_MAX_CPUS];
    struct board_virtio_dev virtio[FDT_MAX_VIRTIO];
    uint32_t               num_virtio;
    uint64_t               sdhci_base[BOARD_SDHCI_MAX];
    uint32_t               sdhci_irq[BOARD_SDHCI_MAX];
    uint32_t               num_sdhci;
    uint64_t               pci_ecam_pa;
    uint64_t               pci_mmio32_pa;
    uint64_t               pci_mmio64_pa;
    uint32_t               pci_irq_map[32];
    char                   cmdline[256]; /* /chosen bootargs (/proc/cmdline) */
};

extern struct board g_board;

/* The value the boot command line gives a word, NAME=VALUE, with NAME the word
 * and its equals sign: copied into OUT as far as MAX holds it.  False where the
 * command line has no such word, or where MAX does not hold its value. */
bool cmdline_value(const char *name, char *out, size_t max);

void board_init_defaults(struct board *b);
void board_apply_fdt(struct board *b, const struct fdt_board_info *bi);

#endif /* !__ASSEMBLER__ */
#endif /* MALIX_BOARD_H */
