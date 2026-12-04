#include "pci.h"
#include "arch.h"
#include "board.h"
#include "kstring.h"

static uint64_t pci_mmio32_cur;
static uint64_t pci_mmio64_cur;
static bool     pci_cursors_inited;

static inline void pci_mb(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}

static void pci_ensure_cursors(void) {
    if (!pci_cursors_inited) {
        pci_mmio32_cur = (g_board.pci_mmio32_pa != 0) ? g_board.pci_mmio32_pa : 0x50000000UL;
        pci_mmio64_cur = (g_board.pci_mmio64_pa != 0) ? g_board.pci_mmio64_pa : 0x100000000UL;
        pci_cursors_inited = true;
    }
}

bool pci_has_ecam(void) {
    /* Only trust ECAMs inside windows the early page tables map as device
     * memory (boot.S): the 32-bit windows on every board, Apple's MMIO64
     * window (L1[4]), and QEMU virt's high PCI window (L1[16]).  An ECAM
     * outside them would fault on first access. */
    uint64_t ecam = g_board.pci_ecam_pa;
    if (ecam == 0UL) {
        return false;
    }
    return ecam < 0x140000000UL ||
           (ecam >= 0x4000000000UL && ecam < 0x4400000000UL);
}

uint32_t pci_cfg_read32(uintptr_t cfg, uint32_t off) {
    return mmio_read32(cfg + (off & ~3U));
}

void pci_cfg_write32(uintptr_t cfg, uint32_t off, uint32_t val) {
    mmio_write32(cfg + (off & ~3U), val);
}

void pci_cfg_write16(uintptr_t cfg, uint32_t off, uint16_t val) {
    /* 32-bit read-modify-write: narrow ECAM writes are not universally safe */
    uint32_t aligned = off & ~3U;
    uint32_t shift   = (off & 2U) * 8U;
    uint32_t word    = pci_cfg_read32(cfg, aligned);
    word = (word & ~(0xFFFFU << shift)) | ((uint32_t)val << shift);
    mmio_write32(cfg + aligned, word);
}

uint16_t pci_cfg_read16(uintptr_t cfg, uint32_t off) {
    uint32_t v = pci_cfg_read32(cfg, off);
    return (uint16_t)((v >> ((off & 2U) * 8U)) & 0xFFFFU);
}

uint8_t pci_cfg_read8(uintptr_t cfg, uint32_t off) {
    uint32_t v = pci_cfg_read32(cfg, off);
    return (uint8_t)((v >> ((off & 3U) * 8U)) & 0xFFU);
}

uint64_t pci_mmio32_alloc(uint64_t size) {
    pci_ensure_cursors();
    if (size < PAGE_SIZE) {
        size = PAGE_SIZE;
    }
    uint64_t addr = ALIGN_UP(pci_mmio32_cur, size);
    pci_mmio32_cur = addr + size;
    return addr;
}

uint64_t pci_mmio64_alloc(uint64_t size) {
    pci_ensure_cursors();
    if (size < PAGE_SIZE) {
        size = PAGE_SIZE;
    }
    uint64_t addr = ALIGN_UP(pci_mmio64_cur, size);
    pci_mmio64_cur = addr + size;
    return addr;
}

void pci_assign_bars(uintptr_t cfg, uint64_t bar_pa_out[6], uint64_t bar_sz_out[6]) {
    pci_ensure_cursors();
    memset(bar_pa_out, 0, 6U * sizeof(uint64_t));
    if (bar_sz_out) {
        memset(bar_sz_out, 0, 6U * sizeof(uint64_t));
    }

    /* Disable decode while sizing and assigning BARs */
    pci_cfg_write32(cfg, PCI_REG_COMMAND, 0U);
    pci_mb();

    for (uint32_t bar = 0; bar < 6U; bar++) {
        uint32_t off = PCI_REG_BAR0 + bar * 4U;
        uint32_t orig_lo = pci_cfg_read32(cfg, off);
        if ((orig_lo & 1U) != 0U) {
            /* Ignore PIO BARs */
            continue;
        }
        uint32_t mem_type = (orig_lo >> 1) & 3U;

        pci_cfg_write32(cfg, off, 0xFFFFFFFFU);
        uint32_t mask_lo = pci_cfg_read32(cfg, off);

        if (mem_type == 2U && bar < 5U) {
            pci_cfg_write32(cfg, off + 4U, 0xFFFFFFFFU);
            uint32_t mask_hi = pci_cfg_read32(cfg, off + 4U);
            uint64_t mask = ((uint64_t)mask_hi << 32) | (uint64_t)(mask_lo & ~0xFU);
            if (mask == 0UL) {
                pci_cfg_write32(cfg, off, 0U);
                pci_cfg_write32(cfg, off + 4U, 0U);
                bar++;
                continue;
            }
            uint64_t size = (~mask) + 1UL;
            uint64_t addr = pci_mmio64_alloc(size);
            pci_cfg_write32(cfg, off, (uint32_t)(addr & 0xFFFFFFFFUL));
            pci_cfg_write32(cfg, off + 4U, (uint32_t)(addr >> 32));
            bar_pa_out[bar] = addr;
            if (bar_sz_out) {
                bar_sz_out[bar] = size;
            }
            bar++;
        } else {
            uint32_t mask = mask_lo & ~0xFU;
            if (mask == 0U) {
                pci_cfg_write32(cfg, off, 0U);
                continue;
            }
            uint64_t size = (uint64_t)(~mask) + 1UL;
            uint64_t addr = pci_mmio32_alloc(size);
            pci_cfg_write32(cfg, off, (uint32_t)addr);
            bar_pa_out[bar] = addr;
            if (bar_sz_out) {
                bar_sz_out[bar] = size;
            }
        }
    }
}

void pci_enable_mem_busmaster(uintptr_t cfg) {
    pci_cfg_write32(cfg, PCI_REG_COMMAND, PCI_CMD_MEM_ENABLE | PCI_CMD_BUS_MASTER);
    pci_mb();
}

int pci_collect_virtio_caps(uintptr_t cfg, const uint64_t bar_pa[6],
                            struct virtio_pci_caps *caps_out) {
    memset(caps_out, 0, sizeof(*caps_out));

    uint16_t status = pci_cfg_read16(cfg, PCI_REG_STATUS);
    if ((status & PCI_STATUS_CAP_LIST) == 0U) {
        return -ENOENT;
    }

    uint8_t cap = pci_cfg_read8(cfg, PCI_REG_CAP_PTR) & (uint8_t)~3U;
    for (uint32_t guard = 0; guard < 48U && cap >= 0x40U; guard++) {
        uint8_t vndr = pci_cfg_read8(cfg, cap);
        uint8_t next = pci_cfg_read8(cfg, cap + 1U) & (uint8_t)~3U;
        if (vndr == PCI_CAP_ID_VENDOR) {
            uint8_t cfg_type = pci_cfg_read8(cfg, cap + 3U);
            uint8_t bar      = pci_cfg_read8(cfg, cap + 4U);
            uint32_t offset  = pci_cfg_read32(cfg, cap + 8U);
            if (bar < 6U && bar_pa[bar] != 0UL) {
                uintptr_t va = PHYS_TO_VIRT(bar_pa[bar] + (uint64_t)offset);
                if (cfg_type == VIRTIO_PCI_CAP_COMMON_CFG && caps_out->common_cfg == 0) {
                    caps_out->common_cfg = va;
                } else if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG && caps_out->notify_base == 0) {
                    caps_out->notify_base = va;
                    caps_out->notify_mult = pci_cfg_read32(cfg, cap + 16U);
                } else if (cfg_type == VIRTIO_PCI_CAP_ISR_CFG && caps_out->isr_cfg == 0) {
                    caps_out->isr_cfg = va;
                } else if (cfg_type == VIRTIO_PCI_CAP_DEVICE_CFG && caps_out->device_cfg == 0) {
                    caps_out->device_cfg = va;
                }
            }
        }
        cap = next;
    }

    if (caps_out->common_cfg == 0 || caps_out->notify_base == 0 || caps_out->isr_cfg == 0) {
        return -ENOENT;
    }
    return 0;
}

uint32_t pci_irq_for_dev(uint32_t dev) {
    if (dev < PCI_MAX_DEVICES && g_board.pci_irq_map[dev] != 0U) {
        return g_board.pci_irq_map[dev];
    }
    return 64U + dev;
}
