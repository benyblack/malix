#include "mmu.h"
#include "arch.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"

/* AArch64 Stage-1 4 KiB granule descriptor bits */
#define PTE_VALID      (1UL << 0)
#define PTE_TABLE      (1UL << 1)
#define PTE_ATTR(idx)  (((uint64_t)(idx)) << 2)
#define PTE_AP_EL1_RW  (0UL << 6)
#define PTE_AP_EL0_RW  (1UL << 6)
#define PTE_AP_EL1_RO  (2UL << 6)
#define PTE_AP_EL0_RO  (3UL << 6)
#define PTE_SH_INNER   (3UL << 8)
#define PTE_AF         (1UL << 10)
#define PTE_PXN        (1UL << 53)
#define PTE_UXN        (1UL << 54)
#define PTE_ADDR_MASK  0x0000FFFFFFFFF000UL

#define ATTR_DEVICE    0U
#define ATTR_NORMAL    1U

#define L1_INDEX(va)   (((va) >> 30) & 0x1FFUL)
#define L2_INDEX(va)   (((va) >> 21) & 0x1FFUL)
#define L3_INDEX(va)   (((va) >> 12) & 0x1FFUL)

static uint64_t *kernel_l1;

static void init_kernel_entries(uint64_t *l1) {
    /* L1[0]: 0x0000_0000 - 0x3FFF_FFFF (1 GiB Device MMIO, EL1 RW only) */
    l1[0] = 0x00000000UL | PTE_VALID | PTE_ATTR(ATTR_DEVICE) |
            PTE_AP_EL1_RW | PTE_AF | PTE_PXN | PTE_UXN;

    /* L1[1]: 0x4000_0000 - 0x7FFF_FFFF (1 GiB Normal WB RAM, EL1 RWX, EL0 none) */
    l1[1] = 0x40000000UL | PTE_VALID | PTE_ATTR(ATTR_NORMAL) |
            PTE_AP_EL1_RW | PTE_SH_INNER | PTE_AF | PTE_UXN;
}

void mmu_init(void) {
    kernel_l1 = (uint64_t *)palloc_zero();
    if (!kernel_l1) {
        kpanic("mmu_init: out of memory");
    }
    init_kernel_entries(kernel_l1);

    /* Attr0 = Device-nGnRnE (0x00), Attr1 = Normal WB WA (0xFF) */
    uint64_t mair = (0xFFUL << 8) | 0x00UL;

    /* 39-bit VA (T0SZ=25), 4 KiB granule (TG0=0), WB WA, Inner Shareable,
     * TTBR1 disabled (EPD1=1), 40-bit PA (IPS=2) */
    uint64_t tcr = (25UL << 0) |
                   (1UL << 8)  |
                   (1UL << 10) |
                   (3UL << 12) |
                   (0UL << 14) |
                   (1UL << 23) |
                   (2UL << 32);

    __asm__ volatile(
        "msr mair_el1, %0\n\t"
        "msr tcr_el1, %1\n\t"
        "msr ttbr0_el1, %2\n\t"
        "isb\n\t"
        "tlbi vmalle1\n\t"
        "dsb ish\n\t"
        "isb\n\t"
        :: "r"(mair), "r"(tcr), "r"((uint64_t)kernel_l1) : "memory"
    );

    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= (1UL << 0) | (1UL << 2) | (1UL << 12); /* M, C, I */
    sctlr &= ~(1UL << 1);                           /* Clear A */
    __asm__ volatile(
        "msr sctlr_el1, %0\n\t"
        "isb\n\t"
        :: "r"(sctlr) : "memory"
    );
}

uint64_t *mmu_kernel_pt(void) {
    return kernel_l1;
}

uint64_t *mmu_create_user_pt(void) {
    uint64_t *l1 = (uint64_t *)palloc_zero();
    if (!l1) {
        return NULL;
    }
    init_kernel_entries(l1);
    return l1;
}

void mmu_destroy_user_pt(uint64_t *l1) {
    if (!l1 || l1 == kernel_l1) {
        return;
    }

    /* User address space resides exclusively under L1[2] */
    if (l1[2] & PTE_VALID) {
        uint64_t *l2 = (uint64_t *)(l1[2] & PTE_ADDR_MASK);
        for (int i = 0; i < 512; i++) {
            if (!(l2[i] & PTE_VALID)) {
                continue;
            }
            uint64_t *l3 = (uint64_t *)(l2[i] & PTE_ADDR_MASK);
            for (int j = 0; j < 512; j++) {
                if (l3[j] & PTE_VALID) {
                    pfree((void *)(l3[j] & PTE_ADDR_MASK));
                }
            }
            pfree(l3);
        }
        pfree(l2);
    }
    pfree(l1);
}

int mmu_map_user_page(uint64_t *l1, uint64_t va, uint64_t pa, uint32_t flags) {
    if (!l1 || va < USER_VA_BASE || va >= USER_VA_LIMIT) {
        return -EINVAL;
    }
    va = ALIGN_DOWN(va, PAGE_SIZE);
    pa = ALIGN_DOWN(pa, PAGE_SIZE);

    uint64_t i1 = L1_INDEX(va);
    uint64_t i2 = L2_INDEX(va);
    uint64_t i3 = L3_INDEX(va);

    uint64_t *l2;
    if (!(l1[i1] & PTE_VALID)) {
        l2 = (uint64_t *)palloc_zero();
        if (!l2) {
            return -ENOMEM;
        }
        l1[i1] = ((uint64_t)l2 & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE;
    } else {
        l2 = (uint64_t *)(l1[i1] & PTE_ADDR_MASK);
    }

    uint64_t *l3;
    if (!(l2[i2] & PTE_VALID)) {
        l3 = (uint64_t *)palloc_zero();
        if (!l3) {
            return -ENOMEM;
        }
        l2[i2] = ((uint64_t)l3 & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE;
    } else {
        l3 = (uint64_t *)(l2[i2] & PTE_ADDR_MASK);
    }

    uint64_t ap  = (flags & MMU_USER_RW) ? PTE_AP_EL0_RW : PTE_AP_EL0_RO;
    uint64_t uxn = (flags & MMU_USER_X) ? 0UL : PTE_UXN;

    l3[i3] = (pa & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE |
             PTE_ATTR(ATTR_NORMAL) | PTE_SH_INNER | PTE_AF |
             PTE_PXN | ap | uxn;
    return 0;
}

int mmu_copy_user_space(uint64_t *dst_l1, uint64_t *src_l1) {
    if (!(src_l1[2] & PTE_VALID)) {
        return 0;
    }

    uint64_t *src_l2 = (uint64_t *)(src_l1[2] & PTE_ADDR_MASK);
    for (int i = 0; i < 512; i++) {
        if (!(src_l2[i] & PTE_VALID)) {
            continue;
        }
        uint64_t *src_l3 = (uint64_t *)(src_l2[i] & PTE_ADDR_MASK);
        for (int j = 0; j < 512; j++) {
            uint64_t pte = src_l3[j];
            if (!(pte & PTE_VALID)) {
                continue;
            }
            void *src_page = (void *)(pte & PTE_ADDR_MASK);
            void *dst_page = palloc();
            if (!dst_page) {
                return -ENOMEM;
            }
            memcpy(dst_page, src_page, PAGE_SIZE);

            uint64_t va = USER_VA_BASE + ((uint64_t)i << 21) + ((uint64_t)j << 12);
            uint32_t flags = 0;
            uint64_t ap = pte & (3UL << 6);
            flags |= (ap == PTE_AP_EL0_RW) ? MMU_USER_RW : MMU_USER_RO;
            if (!(pte & PTE_UXN)) {
                flags |= MMU_USER_X;
            }
            int rc = mmu_map_user_page(dst_l1, va, (uint64_t)dst_page, flags);
            if (rc < 0) {
                pfree(dst_page);
                return rc;
            }
        }
    }
    return 0;
}

uint64_t mmu_lookup_pa(uint64_t *l1, uint64_t va) {
    if (!l1 || va < USER_VA_BASE || va >= USER_VA_LIMIT) {
        return 0;
    }
    uint64_t e1 = l1[L1_INDEX(va)];
    if (!(e1 & PTE_VALID)) {
        return 0;
    }
    uint64_t *l2 = (uint64_t *)(e1 & PTE_ADDR_MASK);
    uint64_t e2 = l2[L2_INDEX(va)];
    if (!(e2 & PTE_VALID)) {
        return 0;
    }
    uint64_t *l3 = (uint64_t *)(e2 & PTE_ADDR_MASK);
    uint64_t e3 = l3[L3_INDEX(va)];
    if (!(e3 & PTE_VALID)) {
        return 0;
    }
    return (e3 & PTE_ADDR_MASK) | (va & (PAGE_SIZE - 1UL));
}

void mmu_switch(uint64_t *l1) {
    write_ttbr0((uint64_t)(l1 ? l1 : kernel_l1));
}
