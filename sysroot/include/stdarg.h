/*
 * stdarg.h - va_list for variadic functions defined in C compiled by mcc
 * (Malix sysroot).  The compiler implements the four operations as
 * __builtin_va_*; this file only names them and defines the list itself,
 * whose layout the compiler relies on.
 */

#ifndef _MALIX_STDARG_H
#define _MALIX_STDARG_H

/* GCC and Clang have their own va_list and builtins; mcc (which defines
 * neither __GNUC__ nor __clang__) has the layout below, which its code
 * generator relies on. */
#if defined(__GNUC__) || defined(__clang__)

typedef __builtin_va_list va_list;

#define va_start(ap, last) __builtin_va_start(ap, last)
#define va_arg(ap, ty)     __builtin_va_arg(ap, ty)
#define va_end(ap)         __builtin_va_end(ap)
#define va_copy(dst, src)  __builtin_va_copy(dst, src)

#else

/* One element, so that a va_list passed to another function is shared with
 * the caller's (C makes an array parameter a pointer). */
typedef struct {
    unsigned long *__reg_save;   /* next unused argument register slot */
    unsigned long *__stack_next; /* next stack slot once those are used up */
    int __gr_left;               /* argument register slots left */
} __va_elem;

typedef __va_elem va_list[1];

#define va_start(ap, last) __builtin_va_start(ap)
#define va_arg(ap, ty)     __builtin_va_arg(ap, ty)
#define va_end(ap)         __builtin_va_end(ap)
#define va_copy(dst, src)  __builtin_va_copy(dst, src)

#endif
#endif /* _MALIX_STDARG_H */
