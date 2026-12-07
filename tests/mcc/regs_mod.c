/* remainder: with the divisor in a register, as an assignment's, in loops
 * that go on to the next turn, and nested so deep that the quotient's
 * register comes from one pushed off the stack */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

static long twice(long v) {
    return v * 2;
}

int main(void) {
    long a = 10, b = 7;
    pi("mod", a % b);
    a %= 7;
    pi("amod", a);
    a %= twice(3) - 1;      /* 10 is gone: a is 3 now, and 3 % 5 */
    pi("amod2", a);
    long acc = 0;
    for (long k = 1; k < 12; k++) {
        acc += k % (k / 2 + 1);
        acc %= 1000;
    }
    pi("acc", acc);

    unsigned u = 4000000000u, v = 12345u;
    pu("umod", u % v);
    u %= 7777777u;
    pu("uamod", u);

    int i = -1000000, j = 3;
    pi("smod", i % j);
    i %= -7;
    pi("samod", i);

    signed char sc = -100;
    sc %= 6;
    pi("scmod", sc);
    unsigned short us = 60000;
    us %= 257;
    pi("usmod", us);

    int sum = 0, sum2 = 0, k = 0;
    do {
        k++;
        if (k % 2 == 0)
            continue;
        sum += k;
    } while (k < 6);
    for (k = 0; k < 20; k++) {
        if (k % 3 == 0)
            continue;
        sum2 += k % 7;
    }
    pi("dosum", sum);
    pi("forsum", sum2);

    /* every level has its dividend in use while the divisor is made, and
     * takes two registers of its own */
    long x1 = 17, x2 = 5, x3 = 29, x4 = 4, x5 = 41, x6 = 7, x7 = 53, x8 = 9;
    long x9 = 61, x10 = 8, x11 = 71, x12 = 6, x13 = 83, x14 = 5;
    for (int t = 0; t < 3; t++) {
        long deep = x1 % (x2 + (x3 % (x4 + (x5 % (x6 + (x7 % (x8 + (x9 % (x10 + (x11 % (x12 + (x13 % ((x14 + 1))))))))))))));
        long mix = (x1 + x1 + (x2 * (x3 % (x4 + (x5 - (x6 % (x7 + (x8 * (x9 % (x10 + (x11 + (x12 % ((x13 + 1)))))))))))))) % (x14 + 2);
        long deep2 = ((((x1 % x2) + (x3 % x4)) * ((x5 % x6) - (x7 % x8)) +
                       ((x9 % x10) * (x11 % x12))) % ((x13 % x14) + 3)) +
                      ((x1 + x2) % ((x3 + x4) % ((x5 + x6) % ((x7 + x8) % ((x9 + x10) % ((x11 + x12) % (x13 + x14)))))));
        pi("deep", deep);
        pi("mix", mix);
        pi("deep2", deep2);
        x1 += t + 1;
        x3 = x3 * 2 - 1;
        x9 = x9 + x11;
    }
    return 0;
}
