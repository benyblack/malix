/* variadic definitions: va_start, va_arg and va_end over ints, longs and
 * pointers; named parameters before the list; arguments past the eight
 * registers, on the stack; a list handed on and one read twice */
#include <ulibc.h>
#include <stdarg.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long sum_ints(int n, ...) {
    va_list ap;
    va_start(ap, n);
    long total = 0;
    for (int i = 0; i < n; i++) {
        total += va_arg(ap, int);
    }
    va_end(ap);
    return total;
}

static long with_named(int a, long b, const char *s, ...) {
    va_list ap;
    va_start(ap, s);
    long r = a + b + (long)strlen(s);
    r += va_arg(ap, int);
    r += va_arg(ap, long);
    r += (long)strlen(va_arg(ap, const char *));
    va_end(ap);
    return r;
}

static long many(int first, ...) {
    /* twelve more arguments: seven in registers, five on the stack */
    va_list ap;
    va_start(ap, first);
    long t = first;
    for (int i = 0; i < 12; i++) {
        t = t * 2 + va_arg(ap, int);
    }
    va_end(ap);
    return t;
}

static long chars(int n, ...) {
    va_list ap;
    va_start(ap, n);
    long t = 0;
    for (int i = 0; i < n; i++) {
        t = t * 256 + (long)(unsigned char)va_arg(ap, int);
    }
    va_end(ap);
    return t;
}

static void vpi(const char *tag, int n, va_list ap) {
    long t = 0;
    for (int i = 0; i < n; i++) {
        t += va_arg(ap, long);
    }
    pi(tag, t);
}

static void forwarder(const char *tag, int n, ...) {
    va_list ap;
    va_start(ap, n);
    vpi(tag, n, ap);
    va_end(ap);
}

static long copied(int n, ...) {
    va_list ap, bp;
    va_start(ap, n);
    va_copy(bp, ap);
    long t = 0, u = 0;
    for (int i = 0; i < n; i++) {
        t += va_arg(ap, int);
    }
    for (int i = 0; i < n; i++) {
        u += va_arg(bp, int);
    }
    va_end(bp);
    va_end(ap);
    return t * 100 + u;
}

static long mixed(int n, ...) {
    va_list ap;
    va_start(ap, n);
    long t = 0;
    for (int i = 0; i < n; i++) {
        int k = va_arg(ap, int);
        if (k < 0) {
            /* two va_args in one expression would race: the order in which
             * the operands of + are evaluated is not specified */
            t -= (long)strlen(va_arg(ap, char *));
            t -= va_arg(ap, long);
        } else {
            t += k;
        }
    }
    va_end(ap);
    return t;
}

int main(void) {
    pi("empty", sum_ints(0));                                     /* 0 */
    pi("one", sum_ints(1, 100));                                  /* 100 */
    pi("three", sum_ints(3, 1, 2, 3));                            /* 6 */
    pi("seven", sum_ints(7, 1, 2, 3, 4, 5, 6, 7));                /* 28 */
    pi("eight", sum_ints(8, 1, 2, 3, 4, 5, 6, 7, 8));             /* 36 */
    pi("ten", sum_ints(10, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10));       /* 55 */
    pi("named", with_named(1, 2L, "abc", 4, 5L, "de"));           /* 17 */
    pi("many", many(1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12));
    pi("chars", chars(3, 'a', 'b', 'c'));                         /* 6382179 */
    forwarder("forwarded", 4, 5L, 6L, 7L, 8L);                    /* 26 */
    pi("copied", copied(9, 1, 2, 3, 4, 5, 6, 7, 8, 9));           /* 4545 */
    /* three rounds: 3; then -1, which brings a string and a long; then 5 */
    pi("mixed", mixed(3, 3, -1, "xy", 10L, 5));                   /* -4 */
    return 0;
}
