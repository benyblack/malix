#ifndef MALIX_KMALLOC_H
#define MALIX_KMALLOC_H

#include <malix/types.h>

void  kmalloc_init(void);
void *kmalloc(size_t size);
void *kzalloc(size_t size);
void  kfree(void *ptr);
void *krealloc(void *ptr, size_t new_size);
void  kmalloc_selftest(void);

#endif /* MALIX_KMALLOC_H */
