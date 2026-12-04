/*
 * stddef.h - size_t, ptrdiff_t, NULL, offsetof (Malix sysroot, LP64).
 */

#ifndef _MALIX_STDDEF_H
#define _MALIX_STDDEF_H

typedef unsigned long size_t;
typedef long ptrdiff_t;

#ifndef NULL
#define NULL ((void *)0)
#endif

#define offsetof(t, m) ((size_t)&(((t *)0)->m))

#endif /* _MALIX_STDDEF_H */
