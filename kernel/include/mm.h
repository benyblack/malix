#ifndef MALIX_MM_H
#define MALIX_MM_H

#include <malix/types.h>

void     mm_init(void);
void    *palloc(void);
void    *palloc_zero(void);
void     pfree(void *page);
uint64_t mm_total_pages(void);
uint64_t mm_free_pages(void);

#endif /* MALIX_MM_H */
