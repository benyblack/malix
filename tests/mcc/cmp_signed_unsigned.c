/* signed/unsigned comparisons: conversion rules on <, >, <=, >=, ==, !=.
 * The explicit casts make the usual arithmetic conversions explicit (they
 * are exactly what the implicit conversion would do), keeping gcc -Wextra
 * clean while testing the same semantics mcc must implement. */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int i = -1;
    unsigned u = 1u;
    /* -1 converted to unsigned is UINT_MAX, which is > 1 */
    pi("negu_lt", (long)((unsigned)i < u));
    pi("negu_gt", (long)((unsigned)i > u));
    unsigned un = (unsigned)i;
    pi("cvt", (long)(un == 4294967295u));
    pi("equv", (long)((unsigned)-1 == 4294967295u));

    long l = -1;
    unsigned long ul = 1UL;
    pi("negl_lt", (long)((unsigned long)l < ul));
    pi("negl_gt", (long)((unsigned long)l > ul));
    pi("ulneg", (long)((unsigned long)-1 == 18446744073709551615UL));

    unsigned ua = 3u, ub = 7u;
    pi("uu_lt", (long)(ua < ub));
    pi("uu_ge", (long)(ua >= ub));
    unsigned ua2 = 3u;
    pi("uu_eq", (long)(ua == ua2));
    pi("uu_ne", (long)(ua != ub));
    unsigned big = 2147483648u;      /* 2^31: negative as signed */
    pi("bigpos", (long)(big > 1000000u));
    pi("bigcvt", (long)((int)big));
    pi("bigcmp", (long)(big > 2147483647u));

    /* unsigned int vs unsigned long promotion */
    pi("iu2ul", (long)((unsigned)-1 < 4294967296UL));
    /* equality of different widths */
    pi("ceq", (long)((char)65 == 65));
    pi("ceqn", (long)((char)-1 == 255));
    pi("seq", (long)((short)-1 == 65535));

    /* relational chain on mixed widths through variables */
    char cc = 2;
    long ll = 1;
    pi("widthmix", (long)(cc > ll));
    pi("zcmp", (long)(0u < 1u));
    pi("ucmp", (long)((unsigned)-1 > 2u));
    /* same-sign comparisons near boundaries */
    pi("smin", (long)(-2147483647 - 1 < 2147483647));
    pi("umax", (long)(4294967295u > 2147483647u));
    return 0;
}
