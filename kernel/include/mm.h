#ifndef MALIX_MM_H
#define MALIX_MM_H

#include <malix/types.h>

void     mm_init(void);
void    *palloc(void);
void    *palloc_zero(void);
void    *palloc_contiguous(size_t npages);
void     pfree(void *page);
void     page_ref_inc(void *va);
uint16_t page_ref_get(void *va);
uint64_t mm_total_pages(void);
/* every frame of the RAM the kernel manages, the kernel's own pages included */
size_t   mm_frame_count(void);
uint64_t mm_free_pages(void);
uintptr_t mm_ram_base_pa(void);

#endif /* MALIX_MM_H */
