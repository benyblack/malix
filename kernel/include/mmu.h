#ifndef MALIX_MMU_H
#define MALIX_MMU_H

#include <malix/types.h>

struct mm;

/* User page mapping flags */
#define MMU_USER_RO  (1U << 0)
#define MMU_USER_RW  (1U << 1)
#define MMU_USER_X   (1U << 2)

/* Table pages emptied by a zap are parked on the mm until the caller's TLB
 * flush has retired every CPU's cached walk through them (see mmu_zap_user_page) */
#define MM_PARKED_TABLES 32

/* Address mask of a valid user PTE value */
#define MMU_PTE_ADDR_MASK 0x0000FFFFFFFFF000UL

void      mmu_init(void);
uint64_t *mmu_kernel_pt(void);
void     *mmu_sigtramp_page(void);
uint64_t  mmu_zero_page_pa(void); /* shared read-only page for lazy anon reads */
uint64_t *mmu_create_user_pt(void);
void      mmu_destroy_user_pt(uint64_t *l1); /* ref-aware per-PTE release */
int       mmu_map_user_page(uint64_t *l1, uint64_t va, uint64_t pa, uint32_t flags);
int       mmu_set_pte(uint64_t *l1, uint64_t va, uint64_t pa, uint32_t flags, bool cow);
/* Clear the PTE at va and return the mapped PA (0 when unmapped).  Table
 * pages left empty are unlinked and parked on the mm; the caller must run
 * tlb_flush_all() and then mmu_free_parked_tables().  Caller serializes on
 * the mm (m->lock, or the last reference in teardown). */
uint64_t  mmu_zap_user_page(struct mm *m, uint64_t *l1, uint64_t va);
void      mmu_free_parked_tables(struct mm *m);
uint64_t  mmu_get_user_pte(uint64_t *l1, uint64_t va);  /* raw PTE or 0 */
int       mmu_copy_user_space(uint64_t *dst_l1, uint64_t *src_l1);
uint64_t  mmu_lookup_pa(uint64_t *l1, uint64_t va);
uint64_t  mmu_lookup_pa_write(uint64_t *l1, uint64_t va); /* writable pages only */
void      mmu_switch(uint64_t *l1);
bool      mmu_pte_permits(uint64_t pte, bool instr); /* present PTE allows EL0 read/fetch */

#endif /* MALIX_MMU_H */
