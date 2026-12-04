/* 8-argument functions (boundary: all in registers on AArch64) */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long add8(long a, long b, long c, long d, long e, long f, long g, long h) {
    return a + 2 * b + 3 * c + 4 * d + 5 * e + 6 * f + 7 * g + 8 * h;
}

static int select8(int a, int b, int c, int d, int e, int f, int g, int h) {
    int m = a;
    if (b > m) m = b;
    if (c > m) m = c;
    if (d > m) m = d;
    if (e > m) m = e;
    if (f > m) m = f;
    if (g > m) m = g;
    if (h > m) m = h;
    return m;
}

int main(void) {
    pi("add8a", add8(1, 2, 3, 4, 5, 6, 7, 8));
    pi("add8b", add8(-1, -2, -3, -4, -5, -6, -7, -8));
    pi("add8c", add8(100000000000L, 1, 2, 3, 4, 5, 6, 7));
    pi("sel1", select8(3, 9, 1, 4, 1, 5, 9, 2));
    pi("sel2", select8(-3, -9, -1, -4, -1, -5, -9, -2));

    /* 8 args where later args depend on earlier expressions */
    pi("dep", add8(1, 1, 1, 1, 1, 1, 1, 1) * 2);
    /* nested call inside argument list */
    pi("nest", add8(1, 2, 3, 4, 5, 6, 7, add8(1, 1, 1, 1, 1, 1, 1, 1)));
    /* call sequence: same function repeated */
    long acc = 0;
    for (int i = 1; i <= 4; i++) {
        acc += add8(i, i, i, i, i, i, i, i);
    }
    pi("acc", acc);
    return 0;
}
