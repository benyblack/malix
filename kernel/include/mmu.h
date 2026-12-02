#ifndef MALIX_MMU_H
#define MALIX_MMU_H

#include <malix/types.h>

/* User page mapping flags */
#define MMU_USER_RO  (1U << 0)
#define MMU_USER_RW  (1U << 1)
#define MMU_USER_X   (1U << 2)

void      mmu_init(void);
uint64_t *mmu_kernel_pt(void);
void     *mmu_sigtramp_page(void);
uint64_t *mmu_create_user_pt(void);
void      mmu_destroy_user_pt(uint64_t *l1);
int       mmu_map_user_page(uint64_t *l1, uint64_t va, uint64_t pa, uint32_t flags);
int       mmu_unmap_user_page(uint64_t *l1, uint64_t va);
int       mmu_copy_user_space(uint64_t *dst_l1, uint64_t *src_l1);
int       mmu_handle_cow_fault(uint64_t *l1, uint64_t fault_va);
uint64_t  mmu_lookup_pa(uint64_t *l1, uint64_t va);
uint64_t  mmu_lookup_pa_write(uint64_t *l1, uint64_t va);
void      mmu_switch(uint64_t *l1);

#endif /* MALIX_MMU_H */
