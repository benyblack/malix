/* printf with 64-bit conversions: %ld %lu %lld %llu and boundaries */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    printf("ld=%ld\n", 123456789012345L);
    printf("ld=%ld\n", -123456789012345L);
    printf("lld=%lld\n", 9223372036854775807LL);
    printf("lld=%lld\n", (-9223372036854775807LL - 1LL));
    printf("lu=%lu\n", 18446744073709551615UL);
    printf("llu=%llu\n", 18446744073709551615ULL);
    printf("lx=%lx\n", 0x123456789abcdef0UL);
    printf("lX=%lX\n", 0xFEDCBA9876543210UL);
    printf("lo=%lo\n", 01777777777777777777777UL);

    /* boundary arithmetic fed to printf */
    long lmax = 9223372036854775807L;
    long lmin = -lmax - 1L;
    printf("lm1=%ld\n", lmax);
    printf("lm2=%ld\n", lmin);
    printf("lm3=%ld\n", lmax / 2);
    printf("lm4=%ld\n", lmin / 2);
    printf("lu1=%lu\n", (unsigned long)lmax);
    printf("lu2=%lu\n", (unsigned long)lmin);

    /* mixed widths in one call */
    printf("mix=%ld %lu %lld %llu\n",
           (long)-1, (unsigned long)2UL, -3LL, (unsigned long)4UL);
    /* int widened to long */
    int i = -5;
    printf("w=%ld\n", (long)i);
    /* long constants computed in expressions */
    printf("c=%ld\n", (long)1000000L * 1000000L);
    printf("c2=%lu\n", 4294967296UL + 1UL);
    printf("c3=%ld\n", (long)(4294967296L * 1024L));
    /* long long arithmetic */
    long long big = 3037000500LL;
    printf("ll2=%lld\n", big * 2LL);
    printf("ll3=%lld\n", big / 7LL);
    unsigned long long ubig = 12345678901234567890ULL;
    printf("ll4=%llu\n", ubig / 3ULL);
    pi("done", (long)(big > 0));
    return 0;
}
