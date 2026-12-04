/* 9-argument functions (first stack-passed argument on AArch64) */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long add9(long a, long b, long c, long d, long e, long f, long g,
                 long h, long i) {
    return a + b + c + d + e + f + g + h + i;
}

static long mixed9(int a, long b, short c, char d, unsigned e,
                   unsigned long f, int g, unsigned h, long i) {
    return (long)a + b + c + d + (long)e + (long)f + g + (long)h + i;
}

int main(void) {
    pi("add9a", add9(1, 2, 3, 4, 5, 6, 7, 8, 9));
    pi("add9b", add9(-1, -2, -3, -4, -5, -6, -7, -8, -9));
    pi("add9c", add9(1000000000000L, 1, 2, 3, 4, 5, 6, 7, 8));
    pi("mix9a", mixed9(1, 2, 3, 4, 5, 6, 7, 8, 9));
    pi("mix9b", mixed9(-1, -2, -3, -4, 5, 6, -7, 8, -9));
    pi("mix9c", mixed9(0, -4294967296L, 3, -1, 4294967295u, 18446744073709551615UL, 7, 8, 9));

    /* repeated calls with different arg counts of stack usage */
    long acc = 0;
    for (int i = 0; i < 3; i++) {
        acc += add9(i, i + 1, i + 2, i + 3, i + 4, i + 5, i + 6, i + 7, i + 8);
    }
    pi("acc", acc);
    pi("nest", add9(1, 1, 1, 1, 1, 1, 1, 1, add9(2, 2, 2, 2, 2, 2, 2, 2, 2)));
    return 0;
}
