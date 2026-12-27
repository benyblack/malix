#ifndef MALIX_FDT_H
#define MALIX_FDT_H

#include <malix/types.h>

#define FDT_MAX_VIRTIO 32
#define FDT_MAX_CPUS   16
#define FDT_MAX_SDHCI  2

#define FDT_PSCI_NONE  0U
#define FDT_PSCI_HVC   1U
#define FDT_PSCI_SMC   2U

struct fdt_virtio_dev {
    uint64_t base;
    uint64_t size;
    uint32_t irq; /* GIC SPI + 32, or 0 if unknown */
};

struct fdt_board_info {
    bool     valid;
    uint64_t ram_base;
    uint64_t ram_size;
    uint64_t uart_base;
    uint32_t uart_irq;
    bool     uart_is_pl011;
    uint64_t rtc_base;                       /* ARM PL031, or 0 if the tree names none */
    uint64_t gicd_base;
    uint64_t gicc_base;
    uint32_t gic_version; /* 2 or 3 */
    uint32_t num_cpus;
    char     model[64];
    struct fdt_virtio_dev virtio[FDT_MAX_VIRTIO];
    uint32_t num_virtio;
    uint32_t timer_irq;                      /* Non-secure physical timer PPI, or 0 */
    uint32_t psci_method;                    /* FDT_PSCI_NONE / HVC / SMC */
    bool     has_spin_table;                 /* True if cpus use enable-method="spin-table" */
    uint64_t cpu_release_addr[FDT_MAX_CPUS]; /* Spin-table cpu-release-addr per CPU */
    uint64_t pci_ecam_base;                  /* Generic PCIe ECAM base, or 0 */
    uint64_t pci_mmio32_base;                /* PCI MMIO32 window base, or 0 */
    uint64_t pci_mmio64_base;                /* PCI MMIO64 window base, or 0 */
    uint32_t pci_irq_map[32];                /* PCI bus 0 dev 0..31 INTA -> GIC INTID, or 0 */
    /* SD host controllers (e.g. BCM2711 EMMC/EMMC2), in DTB order */
    uint64_t sdhci_base[FDT_MAX_SDHCI];
    uint32_t sdhci_irq[FDT_MAX_SDHCI];       /* GIC INTID, or 0 if unknown */
    uint32_t num_sdhci;
    /* /chosen bootargs, truncated at 255 characters ("" when absent) */
    char     bootargs[256];
};

bool     fdt_valid(const void *dtb);
uint32_t fdt_total_size(const void *dtb);
int      fdt_parse_board(const void *dtb, struct fdt_board_info *out);

#endif /* MALIX_FDT_H */
