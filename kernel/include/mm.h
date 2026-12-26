#ifndef MALIX_MM_H
#define MALIX_MM_H

#include <malix/types.h>

void     mm_init(void);
void    *palloc(void);
void    *palloc_zero(void);
void    *palloc_contiguous(size_t npages);
void     pfree(void *page);
void     page_ref_inc(void *va);
/* the same on pages by physical address, where KEPT does not say the page
 * cache's: the lock of the memory once for them all (a fork's copy) */
void     page_ref_inc_pas(const uint64_t *pas, const bool *kept, uint32_t n);
uint16_t page_ref_get(void *va);
uint64_t mm_total_pages(void);
/* every frame of the RAM the kernel manages, the kernel's own pages included */
size_t   mm_frame_count(void);
uint64_t mm_free_pages(void);
uintptr_t mm_ram_base_pa(void);

#endif /* MALIX_MM_H */
