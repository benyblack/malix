/* division and modulo: signed/unsigned, negative operands, by variables */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

static int idiv(int a, int b) {
    return a / b;
}

static int imod(int a, int b) {
    return a % b;
}

int main(void) {
    pi("d1", 7 / 2);
    pi("m1", 7 % 2);
    pi("d2", -7 / 2);
    pi("m2", -7 % 2);
    pi("d3", 7 / -2);
    pi("m3", 7 % -2);
    pi("d4", -7 / -2);
    pi("m4", -7 % -2);
    pi("d5", -1 / 2);
    pi("m5", -1 % 2);
    pi("d6", 1 / -2);
    pi("m6", 1 % -2);
    pi("d7", -2147483648L / 2);      /* INT_MIN/2 via long math, fits int */
    pi("d8", 1000000007 / 3);
    pi("m8", 1000000007 % 3);

    unsigned ua = 4294967295u;
    pi("ud1", (long)(ua / 2u));
    pi("um1", (long)(ua % 7u));
    pu("ud2", ua / 1000003u);
    pu("um2", ua % 1000003u);
    pi("ud3", (long)((unsigned)-8 / 3u));
    pi("um3", (long)((unsigned)-8 % 3u));

    long la = -9223372036854775807L;
    pi("ld1", la / 1000L);
    pi("lm1", la % 1000L);
    unsigned long ul = 18446744073709551615UL;
    pu("uld", ul / 255UL);
    pu("ulm", ul % 255UL);

    /* through function calls: operands must be re-read */
    pi("fd", idiv(-100, 7));
    pi("fm", imod(-100, 7));
    pi("fd2", idiv(100, -7));
    pi("fm2", imod(100, -7));
    pi("zero_d", 0 / 5);
    pi("zero_m", 0 % 5);
    return 0;
}
