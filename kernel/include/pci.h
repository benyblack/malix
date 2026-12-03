#ifndef MALIX_PCI_H
#define MALIX_PCI_H

#include <malix/types.h>

/* PCI bus 0 (type 0 config cycles) only; ECAM bus 0 occupies the first MiB */
#define PCI_MAX_DEVICES 32U

/* ECAM bus 0: each device/function slot is 8 KiB (dev << 15) */
#define PCI_ECAM_DEV_OFFSET(dev) (((uintptr_t)(dev)) << 15)

/* Standard type-0 config space offsets used by the driver */
#define PCI_REG_VENDOR_DEVICE 0x00U
#define PCI_REG_COMMAND       0x04U
#define PCI_REG_STATUS        0x06U
#define PCI_REG_SUBSYSTEM     0x2CU
#define PCI_REG_BAR0          0x10U
#define PCI_REG_CAP_PTR       0x34U

#define PCI_CMD_IO_ENABLE     (1U << 0)
#define PCI_CMD_MEM_ENABLE    (1U << 1)
#define PCI_CMD_BUS_MASTER    (1U << 2)
#define PCI_STATUS_CAP_LIST   (1U << 4)

#define PCI_CAP_ID_VENDOR     0x09U

/* VirtIO PCI vendor & modern/transitional device ID ranges (Spec 4.1.2.1) */
#define PCI_VIRTIO_VENDOR_ID     0x1AF4U
#define PCI_VIRTIO_DID_MOD_BASE  0x1040U /* device id = did - 0x1040 */
#define PCI_VIRTIO_DID_TRANS_MIN 0x1000U /* subsystem device id = virtio id */
#define PCI_VIRTIO_DID_TRANS_MAX 0x103FU

/* VirtIO PCI vendor capability cfg_type values */
#define VIRTIO_PCI_CAP_COMMON_CFG 1U
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2U
#define VIRTIO_PCI_CAP_ISR_CFG    3U
#define VIRTIO_PCI_CAP_DEVICE_CFG 4U

/* VirtIO-PCI common configuration register offsets (Spec 4.1.4.3) */
#define VPAC_COMMON_DFSELECT      0x00U
#define VPAC_COMMON_DF            0x04U
#define VPAC_COMMON_GFSELECT      0x08U
#define VPAC_COMMON_GF            0x0CU
#define VPAC_COMMON_MSIX_CONFIG   0x10U
#define VPAC_COMMON_NUM_QUEUES    0x12U
#define VPAC_COMMON_DEVICE_STATUS 0x14U
#define VPAC_COMMON_Q_SELECT      0x16U
#define VPAC_COMMON_Q_SIZE        0x18U
#define VPAC_COMMON_Q_MSIX_VECTOR 0x1AU
#define VPAC_COMMON_Q_ENABLE      0x1CU
#define VPAC_COMMON_Q_NOTIFY_OFF  0x1EU
#define VPAC_COMMON_Q_DESC_LO     0x20U
#define VPAC_COMMON_Q_DESC_HI     0x24U
#define VPAC_COMMON_Q_AVAIL_LO    0x28U
#define VPAC_COMMON_Q_AVAIL_HI    0x2CU
#define VPAC_COMMON_Q_USED_LO     0x30U
#define VPAC_COMMON_Q_USED_HI     0x34U

#define VIRTIO_PCI_MSI_NO_VECTOR  0xFFFFU

/* VirtIO vendor capability set discovered for one PCI device */
struct virtio_pci_caps {
    uintptr_t common_cfg;   /* Kernel VA of COMMON_CFG region */
    uintptr_t notify_base;  /* Kernel VA of NOTIFY_CFG region base */
    uintptr_t isr_cfg;      /* Kernel VA of ISR_CFG region */
    uintptr_t device_cfg;   /* Kernel VA of DEVICE_CFG region (0 if absent) */
    uint32_t  notify_mult;  /* notify_off_multiplier */
};

/* ECAM config space access (bus 0, function 0) */
uint8_t  pci_cfg_read8(uintptr_t cfg, uint32_t off);
uint16_t pci_cfg_read16(uintptr_t cfg, uint32_t off);
uint32_t pci_cfg_read32(uintptr_t cfg, uint32_t off);
void     pci_cfg_write16(uintptr_t cfg, uint32_t off, uint16_t val);
void     pci_cfg_write32(uintptr_t cfg, uint32_t off, uint32_t val);

/* Allocate from the board PCI MMIO32/MMIO64 windows (shared across drivers so
 * early virtio-console BAR assignment and later bus scans never overlap). */
uint64_t pci_mmio32_alloc(uint64_t size);
uint64_t pci_mmio64_alloc(uint64_t size);

/* Returns true when the board has an ECAM window mapped in kernel direct-map */
bool pci_has_ecam(void);

/* Size and assign all memory BARs of the device at cfg.
 * bar_pa_out[6] receives assigned physical addresses; bar_sz_out[6] (optional,
 * may be NULL) receives BAR sizes in bytes. */
void pci_assign_bars(uintptr_t cfg, uint64_t bar_pa_out[6], uint64_t bar_sz_out[6]);

/* Enable Memory space + Bus Master decode (INTx left enabled) */
void pci_enable_mem_busmaster(uintptr_t cfg);

/* Walk the vendor capability list; fills caps_out from the assigned BAR map.
 * Returns 0 when COMMON_CFG, NOTIFY_CFG and ISR_CFG were all found. */
int pci_collect_virtio_caps(uintptr_t cfg, const uint64_t bar_pa[6],
                            struct virtio_pci_caps *caps_out);

/* GIC INTID for INTA of PCI bus-0 device `dev`, from the live FDT
 * interrupt-map (fallback: 64 + dev). */
uint32_t pci_irq_for_dev(uint32_t dev);

#endif /* MALIX_PCI_H */
