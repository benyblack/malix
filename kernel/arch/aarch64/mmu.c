#include "mmu.h"
#include "arch.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "pagecache.h"
#include "vm.h"

/* AArch64 Stage-1 4 KiB granule descriptor bits */
#define PTE_VALID      (1UL << 0)
#define PTE_TABLE      (1UL << 1)
#define PTE_ATTR(idx)  (((uint64_t)(idx)) << 2)
#define PTE_AP_EL1_RW  (0UL << 6)
#define PTE_AP_EL0_RW  (1UL << 6)
#define PTE_AP_EL1_RO  (2UL << 6)
#define PTE_AP_EL0_RO  (3UL << 6)
#define PTE_AP_MASK    (3UL << 6)
#define PTE_SH_INNER   (3UL << 8)
#define PTE_AF         (1UL << 10)
#define PTE_PXN        (1UL << 53)
#define PTE_UXN        (1UL << 54)
#define PTE_COW        (1UL << 55) /* Software Copy-on-Write bit */
#define PTE_ADDR_MASK  MMU_PTE_ADDR_MASK

#define ATTR_DEVICE    0U
#define ATTR_NORMAL    1U

#define L1_INDEX(va)   (((va) >> 30) & 0x1FFUL)
#define L2_INDEX(va)   (((va) >> 21) & 0x1FFUL)
#define L3_INDEX(va)   (((va) >> 12) & 0x1FFUL)

/* Number of L1 entries covered by [0, USER_VA_LIMIT): every 1 GiB slot of
 * the 39-bit user range (the walk loops skip invalid entries) */
#define USER_L1_COUNT ((int)(USER_VA_LIMIT >> 30))

extern const uint8_t sigtramp_code[];
extern const uint8_t sigtramp_code_end[];

static uint64_t *kernel_l1;
static void     *sigtramp_page;

/* Shared read-only page mapped on read faults into lazy anonymous VMAs.
 * A static page: never refcounted, never freed, replaced by a fresh page on
 * the first write (see vm.c break_cow). */
static uint8_t zero_page[PAGE_SIZE] __attribute__((aligned(4096)));

static bool table_is_empty(const uint64_t *tbl) {
    for (int i = 0; i < 512; i++) {
        if (tbl[i] & PTE_VALID) {
            return false;
        }
    }
    return true;
}

static uint64_t *walk_or_alloc_l3(uint64_t *l1, uint64_t i1, uint64_t i2) {
    uint64_t *l2;
    if (!(l1[i1] & PTE_VALID)) {
        l2 = (uint64_t *)palloc_zero();
        if (!l2) {
            return NULL;
        }
        l1[i1] = (VIRT_TO_PHYS(l2) & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE;
    } else {
        l2 = (uint64_t *)PHYS_TO_VIRT(l1[i1] & PTE_ADDR_MASK);
    }

    uint64_t *l3;
    if (!(l2[i2] & PTE_VALID)) {
        l3 = (uint64_t *)palloc_zero();
        if (!l3) {
            return NULL;
        }
        l2[i2] = (VIRT_TO_PHYS(l3) & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE;
    } else {
        l3 = (uint64_t *)PHYS_TO_VIRT(l2[i2] & PTE_ADDR_MASK);
    }

    return l3;
}

static uint64_t *lookup_pte(uint64_t *l1, uint64_t va) {
    if (!l1 || va < USER_VA_MIN || va >= USER_VA_LIMIT) {
        return NULL;
    }
    uint64_t e1 = l1[L1_INDEX(va)];
    if (!(e1 & PTE_VALID)) {
        return NULL;
    }
    uint64_t *l2 = (uint64_t *)PHYS_TO_VIRT(e1 & PTE_ADDR_MASK);
    uint64_t e2 = l2[L2_INDEX(va)];
    if (!(e2 & PTE_VALID)) {
        return NULL;
    }
    uint64_t *l3 = (uint64_t *)PHYS_TO_VIRT(e2 & PTE_ADDR_MASK);
    return &l3[L3_INDEX(va)];
}

void mmu_init(void) {
    /* MMU is already active via boot.S (TTBR1_EL1 maps high-half kernel).
     * Replace the temporary identity TTBR0_EL1 with an empty user L1 table. */
    kernel_l1 = (uint64_t *)palloc_zero();
    if (!kernel_l1) {
        kpanic("mmu_init: out of memory");
    }

    sigtramp_page = palloc_zero();
    if (!sigtramp_page) {
        kpanic("mmu_init: out of memory for sigtramp");
    }
    size_t tramp_len = (size_t)(sigtramp_code_end - sigtramp_code);
    memcpy(sigtramp_page, sigtramp_code, tramp_len);
    icache_flush_all();

    write_ttbr0(VIRT_TO_PHYS(kernel_l1));
}

uint64_t *mmu_kernel_pt(void) {
    return kernel_l1;
}

void *mmu_sigtramp_page(void) {
    return sigtramp_page;
}

uint64_t mmu_zero_page_pa(void) {
    return VIRT_TO_PHYS((uintptr_t)zero_page);
}

uint64_t *mmu_create_user_pt(void) {
    /* Pure EL0 TTBR0 table — kernel lives exclusively in TTBR1_EL1 */
    return (uint64_t *)palloc_zero();
}

/* Ref-aware per-PTE release: file pages go back to the page cache, the shared
 * zero page is skipped, everything else (anon + sigtramp) is pfree'd. */
void mmu_destroy_user_pt(uint64_t *l1) {
    if (!l1 || l1 == kernel_l1) {
        return;
    }

    for (int i1 = 0; i1 < USER_L1_COUNT; i1++) {
        if (!(l1[i1] & PTE_VALID)) {
            continue;
        }
        uint64_t *l2 = (uint64_t *)PHYS_TO_VIRT(l1[i1] & PTE_ADDR_MASK);
        for (int i2 = 0; i2 < 512; i2++) {
            if (!(l2[i2] & PTE_VALID)) {
                continue;
            }
            uint64_t *l3 = (uint64_t *)PHYS_TO_VIRT(l2[i2] & PTE_ADDR_MASK);
            for (int i3 = 0; i3 < 512; i3++) {
                if (l3[i3] & PTE_VALID) {
                    uint64_t pa = l3[i3] & PTE_ADDR_MASK;
                    void *kva = (void *)PHYS_TO_VIRT(pa);
                    if (pagecache_owns_pa(pa)) {
                        pagecache_put_page(kva);
                    } else if (pa == mmu_zero_page_pa()) {
                        /* shared zero page: static */
                    } else {
                        pfree(kva);
                    }
                    l3[i3] = 0;
                }
            }
            pfree(l3);
        }
        pfree(l2);
    }
    pfree(l1);
}

static int set_pte_raw(uint64_t *l1, uint64_t va, uint64_t pa, uint32_t flags, bool cow) {
    uint64_t *l3 = walk_or_alloc_l3(l1, L1_INDEX(va), L2_INDEX(va));
    if (!l3) {
        return -ENOMEM;
    }

    uint64_t ap;
    if (flags & MMU_USER_RW) {
        ap = PTE_AP_EL0_RW;
    } else if (flags & MMU_USER_RO) {
        ap = PTE_AP_EL0_RO;
    } else {
        ap = 0; /* PROT_NONE: no access from EL0 or EL1 */
    }
    uint64_t uxn = (flags & MMU_USER_X) ? 0UL : PTE_UXN;
    uint64_t cow_bit = cow ? PTE_COW : 0UL;

    l3[L3_INDEX(va)] = (pa & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE |
                       PTE_ATTR(ATTR_NORMAL) | PTE_SH_INNER | PTE_AF |
                       PTE_PXN | ap | uxn | cow_bit;
    return 0;
}

int mmu_map_user_page(uint64_t *l1, uint64_t va, uint64_t pa, uint32_t flags) {
    if (!l1 || va < USER_VA_MIN || va >= USER_VA_LIMIT) {
        return -EINVAL;
    }
    return set_pte_raw(l1, ALIGN_DOWN(va, PAGE_SIZE), ALIGN_DOWN(pa, PAGE_SIZE),
                       flags, false);
}

int mmu_set_pte(uint64_t *l1, uint64_t va, uint64_t pa, uint32_t flags, bool cow) {
    if (!l1 || va < USER_VA_MIN || va >= USER_VA_LIMIT) {
        return -EINVAL;
    }
    return set_pte_raw(l1, ALIGN_DOWN(va, PAGE_SIZE), ALIGN_DOWN(pa, PAGE_SIZE),
                       flags, cow);
}

uint64_t mmu_get_user_pte(uint64_t *l1, uint64_t va) {
    uint64_t *ptep = lookup_pte(l1, va);
    return ptep ? *ptep : 0;
}

/* Park table pages emptied by a zap.  Until the TLB flush that retires every
 * CPU's cached walk through them, another CPU may still read the page as a
 * table, so it must stay all-zero: it is freed by mmu_free_parked_tables()
 * after the flush.  A full park flushes and frees on the spot (always safe). */
static void park_tables(struct mm *m, void *t1, void *t2) {
    if (m->nparked + (t2 ? 2U : 1U) > MM_PARKED_TABLES) {
        tlb_flush_all();
        mmu_free_parked_tables(m);
    }
    m->parked_tbl[m->nparked++] = t1;
    if (t2) {
        m->parked_tbl[m->nparked++] = t2;
    }
}

void mmu_free_parked_tables(struct mm *m) {
    for (uint32_t i = 0; i < m->nparked; i++) {
        pfree(m->parked_tbl[i]);
        m->parked_tbl[i] = NULL;
    }
    m->nparked = 0;
}

/* Clear the PTE at va (pruning empty tables) and return the mapped PA so the
 * caller can release the page according to its kind.  0 when unmapped. */
uint64_t mmu_zap_user_page(struct mm *m, uint64_t *l1, uint64_t va) {
    if (!l1 || va < USER_VA_MIN || va >= USER_VA_LIMIT) {
        return 0;
    }
    uint64_t i1 = L1_INDEX(va);
    if (!(l1[i1] & PTE_VALID)) {
        return 0;
    }
    uint64_t *l2 = (uint64_t *)PHYS_TO_VIRT(l1[i1] & PTE_ADDR_MASK);
    uint64_t i2 = L2_INDEX(va);
    if (!(l2[i2] & PTE_VALID)) {
        return 0;
    }
    uint64_t *l3 = (uint64_t *)PHYS_TO_VIRT(l2[i2] & PTE_ADDR_MASK);
    uint64_t i3 = L3_INDEX(va);
    if (!(l3[i3] & PTE_VALID)) {
        return 0;
    }

    uint64_t pa = l3[i3] & PTE_ADDR_MASK;
    l3[i3] = 0;

    if (table_is_empty(l3)) {
        l2[i2] = 0;
        void *l2_free = NULL;
        if (table_is_empty(l2)) {
            l1[i1] = 0;
            l2_free = l2;
        }
        park_tables(m, l3, l2_free);
    }
    return pa;
}

int mmu_copy_user_space(uint64_t *dst_l1, uint64_t *src_l1) {
    if (!dst_l1 || !src_l1) {
        return -EINVAL;
    }

    /* A table of the last level is copied a piece at a time, and the
     * references of the copy are taken for a piece under the locks of the
     * page cache and of the memory once each.  They were taken for every
     * page: a fork of a program with a hundred thousand pages mapped held
     * the lock of its address space for the most of the copy's time. */
    enum { PIECE = 128 };
    uint64_t pas[PIECE];
    bool kept[PIECE];

    for (int i1 = 0; i1 < USER_L1_COUNT; i1++) {
        if (!(src_l1[i1] & PTE_VALID)) {
            continue;
        }
        uint64_t *src_l2 = (uint64_t *)PHYS_TO_VIRT(src_l1[i1] & PTE_ADDR_MASK);
        for (int i2 = 0; i2 < 512; i2++) {
            if (!(src_l2[i2] & PTE_VALID)) {
                continue;
            }
            uint64_t *src_l3 = (uint64_t *)PHYS_TO_VIRT(src_l2[i2] & PTE_ADDR_MASK);
            uint64_t *dst_l3 = NULL;
            for (uint32_t first = 0; first < 512; first += PIECE) {
                uint32_t present = 0, n = 0;
                for (uint32_t i3 = first; i3 < first + PIECE; i3++) {
                    uint64_t pte = src_l3[i3];
                    if (!(pte & PTE_VALID)) {
                        continue;
                    }
                    present++;
                    uint64_t pa = pte & PTE_ADDR_MASK;
                    if (pa != mmu_zero_page_pa()) {
                        pas[n++] = pa;
                    }
                }
                if (present == 0) {
                    continue;
                }
                if (!dst_l3) {
                    dst_l3 = walk_or_alloc_l3(dst_l1, (uint64_t)i1, (uint64_t)i2);
                    if (!dst_l3) {
                        tlb_flush_all();
                        return -ENOMEM;
                    }
                }
                pagecache_ref_pas(pas, kept, n);
                page_ref_inc_pas(pas, kept, n);

                uint32_t k = 0;
                for (uint32_t i3 = first; i3 < first + PIECE; i3++) {
                    uint64_t pte = src_l3[i3];
                    if (!(pte & PTE_VALID)) {
                        continue;
                    }
                    if ((pte & PTE_ADDR_MASK) == mmu_zero_page_pa()) {
                        /* Shared zero page: copy as-is, no reference tracking */
                        dst_l3[i3] = pte;
                        continue;
                    }
                    /* A page-cache page (file mmap / ELF) keeps its
                     * permissions exactly (shared mappings stay writable for
                     * both sides, private mappings stay RO+COW); each PTE
                     * mapping holds one page-cache reference, matching the
                     * teardown path.  Any other that is writable is demoted:
                     * True Copy-on-Write, RO + PTE_COW. */
                    if (!kept[k] && (pte & PTE_AP_MASK) == PTE_AP_EL0_RW) {
                        pte = (pte & ~PTE_AP_MASK) | PTE_AP_EL0_RO | PTE_COW;
                        src_l3[i3] = pte;
                    }
                    dst_l3[i3] = pte;
                    k++;
                }
            }
        }
    }

    tlb_flush_all();
    return 0;
}

/* True when a present PTE already permits an EL0 read (and an instruction
 * fetch when `instr`).  A fault on such a PTE was resolved concurrently by a
 * sibling thread of the same mm and only needs to be retried. */
bool mmu_pte_permits(uint64_t pte, bool instr) {
    if (!(pte & PTE_VALID)) {
        return false;
    }
    uint64_t ap = pte & PTE_AP_MASK;
    if (ap != PTE_AP_EL0_RO && ap != PTE_AP_EL0_RW) {
        return false; /* PROT_NONE: no EL0 access at all */
    }
    return !(instr && (pte & PTE_UXN));
}

uint64_t mmu_lookup_pa(uint64_t *l1, uint64_t va) {
    uint64_t *ptep = lookup_pte(l1, va);
    if (!ptep || !(*ptep & PTE_VALID)) {
        return 0;
    }
    return (*ptep & PTE_ADDR_MASK) | (va & (PAGE_SIZE - 1UL));
}

/* Return the PA at va only when the mapping is user-writable; COW/RO pages
 * return 0 so callers route through the fault handler instead. */
uint64_t mmu_lookup_pa_write(uint64_t *l1, uint64_t va) {
    uint64_t *ptep = lookup_pte(l1, va);
    if (!ptep || !(*ptep & PTE_VALID)) {
        return 0;
    }
    uint64_t pte = *ptep;
    if ((pte & PTE_AP_MASK) == PTE_AP_EL0_RW) {
        return (pte & PTE_ADDR_MASK) | (va & (PAGE_SIZE - 1UL));
    }
    return 0;
}

void mmu_switch(uint64_t *l1) {
    write_ttbr0(VIRT_TO_PHYS(l1 ? l1 : kernel_l1));
}
