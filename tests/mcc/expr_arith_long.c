/* 64-bit arithmetic: long values, 64-bit multiply, wrap, division */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

int main(void) {
    long a = 1000000000L;
    pi("big", a);
    pi("bigmul", a * 3L);
    pi("bigmul2", a * a);            /* 10^18 fits in long */
    unsigned long big = (unsigned long)a * (unsigned long)a;
    pu("bigwrap", big * 4294967297UL); /* exact 64-bit modular result */
    long b = -5000000000L;
    pi("negbig", b);
    pi("negdiv", b / 3L);
    pi("negmod", b % 7L);
    unsigned long u = 18446744073709551615UL; /* ULONG_MAX */
    pu("umax", u);
    pu("umaxadd", u + 1UL);          /* wraps to 0 */
    pu("umaxdiv", u / 3UL);
    unsigned long w = 0x8000000000000000UL;
    pu("hibit", w);
    pu("hibitsh", w >> 1U);
    pu("wrap16", w * 2UL);
    long m = 0x7fffffffffffffffL;    /* LONG_MAX */
    pi("lmax", m);
    pi("lmaxdiv", m / -1L + 1L);     /* avoid LONG_MIN/-1 UB; -LONG_MAX fits */
    pi("lmin", -m - 1L);             /* LONG_MIN */
    pi("lmindiv2", (-m - 1L) / 2L);
    pi("lminmod2", (-m - 1L) % 2L);
    pi("mul48", 123456789L * 98765L);
    pi("mixwidth", 3L * 1000000000L);
    return 0;
}
