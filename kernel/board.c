#include "board.h"
#include "kstring.h"

struct board g_board;

void board_init_defaults(struct board *b) {
    memset(b, 0, sizeof(*b));
    strncpy(b->model, BOARD_DEFAULT_MODEL, sizeof(b->model) - 1);
    b->from_fdt      = false;
    b->ram_base      = (uint64_t)BOARD_RAM_BASE;
    b->ram_size      = (uint64_t)BOARD_RAM_SIZE;
    b->uart_pa       = (uint64_t)BOARD_UART_PA;
    b->uart_irq      = (uint32_t)BOARD_UART_IRQ;
    b->uart_is_pl011 = (BOARD_UART_IS_PL011 != 0);
    b->gicd_pa       = (uint64_t)BOARD_GICD_PA;
    b->gicc_pa       = (uint64_t)BOARD_GICC_PA;
    b->gicr_pa       = (uint64_t)BOARD_GICR_PA;
    b->gic_version   = (uint32_t)BOARD_GIC_VERSION;
    b->timer_irq     = (uint32_t)BOARD_TIMER_IRQ;
    b->num_cpus      = (uint32_t)BOARD_DEFAULT_CPUS;
    b->pci_ecam_pa   = (uint64_t)BOARD_PCI_ECAM_PA;
    b->pci_mmio32_pa = (uint64_t)BOARD_PCI_MMIO32_PA;
    b->pci_mmio64_pa = (uint64_t)BOARD_PCI_MMIO64_PA;

#if BOARD_DEFAULT_PSCI == 1
    b->psci_method = PSCI_METHOD_HVC;
    b->smp_method  = SMP_METHOD_PSCI;
#elif BOARD_DEFAULT_PSCI == 2
    b->psci_method = PSCI_METHOD_SMC;
    b->smp_method  = SMP_METHOD_PSCI;
#else
    b->psci_method = PSCI_METHOD_NONE;
#if BOARD_DEFAULT_SPIN_TBL
    b->smp_method  = SMP_METHOD_SPIN_TABLE;
    for (uint32_t i = 0; i < BOARD_MAX_CPUS; i++) {
        b->cpu_release_addr[i] = (uint64_t)BOARD_SPIN_TABLE_BASE + (uint64_t)i * 8UL;
    }
#else
    b->smp_method  = SMP_METHOD_NONE;
#endif
#endif

#if BOARD_HAS_DEF_VIRTIO
    b->num_virtio = BOARD_VIRTIO_COUNT;
    for (uint32_t i = 0; i < BOARD_VIRTIO_COUNT && i < FDT_MAX_VIRTIO; i++) {
        b->virtio[i].base = (uint64_t)BOARD_VIRTIO_BASE + (uint64_t)i * (uint64_t)BOARD_VIRTIO_STRIDE;
        b->virtio[i].size = (uint64_t)BOARD_VIRTIO_STRIDE;
        b->virtio[i].irq  = (uint32_t)BOARD_VIRTIO_IRQ0 + i;
    }
#else
    b->num_virtio = 0;
#endif

#if defined(BOARD_RASPI4B)
    /* BCM2711 SD host controllers; a live DTB (board_apply_fdt) overrides. */
    b->sdhci_base[0] = (uint64_t)BOARD_SDHCI0_PA;
    b->sdhci_irq[0]  = (uint32_t)BOARD_SDHCI0_IRQ;
    b->sdhci_base[1] = (uint64_t)BOARD_SDHCI1_PA;
    b->sdhci_irq[1]  = (uint32_t)BOARD_SDHCI1_IRQ;
    b->num_sdhci     = 2;
#endif
}

void board_apply_fdt(struct board *b, const struct fdt_board_info *bi) {
    if (!b || !bi || !bi->valid) {
        return;
    }

    b->from_fdt = true;

    if (bi->model[0] != '\0') {
        strncpy(b->model, bi->model, sizeof(b->model) - 1);
        b->model[sizeof(b->model) - 1] = '\0';
    }
    if (bi->ram_size > 0) {
        b->ram_base = bi->ram_base;
        b->ram_size = bi->ram_size;
    }
    if (bi->uart_base != 0) {
        b->uart_pa       = bi->uart_base;
        b->uart_irq      = bi->uart_irq;
        b->uart_is_pl011 = bi->uart_is_pl011;
    } else if (!BOARD_UART_IS_PL011) {
        b->uart_pa       = 0;
        b->uart_irq      = 0;
        b->uart_is_pl011 = false;
    }
    if (bi->rtc_base != 0) {
        b->rtc_pa = bi->rtc_base;
    }
    if (bi->gicd_base != 0) {
        b->gicd_pa     = bi->gicd_base;
        b->gicc_pa     = bi->gicc_base;
        b->gicr_pa     = (bi->gic_version == 3U) ? bi->gicc_base : 0;
        b->gic_version = bi->gic_version;
    }
    if (bi->pci_ecam_base != 0) {
        b->pci_ecam_pa = bi->pci_ecam_base;
    }
    if (bi->pci_mmio32_base != 0) {
        b->pci_mmio32_pa = bi->pci_mmio32_base;
    }
    if (bi->pci_mmio64_base != 0) {
        b->pci_mmio64_pa = bi->pci_mmio64_base;
    }
    for (uint32_t i = 0; i < 32U; i++) {
        b->pci_irq_map[i] = bi->pci_irq_map[i];
    }
    if (bi->bootargs[0] != '\0') {
        strncpy(b->cmdline, bi->bootargs, sizeof(b->cmdline) - 1);
        b->cmdline[sizeof(b->cmdline) - 1] = '\0';
    }
    if (bi->timer_irq != 0) {
        b->timer_irq = bi->timer_irq;
    }
    if (bi->num_cpus > 0) {
        b->num_cpus = bi->num_cpus;
    }

    if (bi->psci_method == FDT_PSCI_HVC) {
        b->psci_method = PSCI_METHOD_HVC;
        b->smp_method  = SMP_METHOD_PSCI;
    } else if (bi->psci_method == FDT_PSCI_SMC) {
        b->psci_method = PSCI_METHOD_SMC;
        b->smp_method  = SMP_METHOD_PSCI;
    } else if (bi->has_spin_table) {
        b->psci_method = PSCI_METHOD_NONE;
        b->smp_method  = SMP_METHOD_SPIN_TABLE;
        for (uint32_t i = 0; i < BOARD_MAX_CPUS && i < FDT_MAX_CPUS; i++) {
            b->cpu_release_addr[i] = bi->cpu_release_addr[i];
        }
    } else {
        b->psci_method = PSCI_METHOD_NONE;
    }

    /* Use FDT-enumerated virtio-mmio slots (may be 0 on non-virt boards) */
    b->num_virtio = bi->num_virtio;
    if (b->num_virtio > FDT_MAX_VIRTIO) {
        b->num_virtio = FDT_MAX_VIRTIO;
    }
    for (uint32_t i = 0; i < b->num_virtio; i++) {
        b->virtio[i].base = bi->virtio[i].base;
        b->virtio[i].size = bi->virtio[i].size;
        b->virtio[i].irq  = bi->virtio[i].irq;
    }

    /* SD host controllers: a live DTB overrides the board defaults. */
    if (bi->num_sdhci > 0) {
        b->num_sdhci = bi->num_sdhci;
        if (b->num_sdhci > BOARD_SDHCI_MAX) {
            b->num_sdhci = BOARD_SDHCI_MAX;
        }
        for (uint32_t i = 0; i < b->num_sdhci; i++) {
            b->sdhci_base[i] = bi->sdhci_base[i];
            b->sdhci_irq[i]  = bi->sdhci_irq[i];
        }
    }
}

bool cmdline_value(const char *name, char *out, size_t max) {
    const char *s = g_board.cmdline;
    size_t nlen = strlen(name);
    while (*s != '\0') {
        while (*s == ' ') {
            s++;
        }
        const char *start = s;
        while (*s != '\0' && *s != ' ') {
            s++;
        }
        if ((size_t)(s - start) > nlen && strncmp(start, name, nlen) == 0) {
            size_t len = (size_t)(s - start) - nlen;
            if (len >= max) {
                return false;
            }
            memcpy(out, start + nlen, len);
            out[len] = '\0';
            return true;
        }
    }
    return false;
}
