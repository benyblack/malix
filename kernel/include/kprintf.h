#ifndef MALIX_KPRINTF_H
#define MALIX_KPRINTF_H

#include <malix/types.h>

void kprintf(const char *fmt, ...);
void kputs(const char *s);
void kpanic(const char *fmt, ...) __attribute__((noreturn));

#endif /* MALIX_KPRINTF_H */
