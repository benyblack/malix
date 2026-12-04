/* 7-argument functions (all register-passed on AArch64) */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long add7(long a, long b, long c, long d, long e, long f, long g) {
    return a + b + c + d + e + f + g;
}

static long mix7(int a, char b, short c, unsigned d, long e, unsigned char f, unsigned short g) {
    return (long)a + b + c + (long)d + e + f + g;
}

static long many_ints(int a, int b, int c, int d, int e, int f, int g) {
    return a * 1000000L + b * 10000L + c * 100L + d + e / 2 + f - g;
}

int main(void) {
    pi("add7a", add7(1, 2, 3, 4, 5, 6, 7));
    pi("add7b", add7(-1, -2, -3, -4, -5, -6, -7));
    pi("add7c", add7(100000L, 200000L, 300000L, 400000L, 500000L, 600000L, 700000L));
    pi("mix7a", mix7(1, 2, 3, 4, 5, 6, 7));
    pi("mix7b", mix7(-1, -2, -3, 4, -5, 200, 60000));
    pi("ints", many_ints(9, 8, 7, 6, 5, 4, 3));
    pi("ints2", many_ints(-1, -2, -3, 100, 8, 9, 9));

    /* repeated calls: argument registers must be reset every time */
    long acc = 0;
    int i;
    for (i = 1; i <= 7; i++) {
        acc += add7(i, i, i, i, i, i, i);
    }
    pi("acc", acc);

    /* call in an expression with other calls */
    pi("expr", add7(1, 1, 1, 1, 1, 1, 1) + add7(2, 2, 2, 2, 2, 2, 2));
    pi("nest", add7(add7(1, 1, 1, 1, 1, 1, 1), 2, 3, 4, 5, 6, 7));
    pi("vars", add7(0, 0, 0, 0, 0, 0, 0) + mix7(0, 0, 0, 0, 0, 0, 0));
    return 0;
}
