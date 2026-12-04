/* 12-argument functions: several stack-passed arguments, mixed widths */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long add12(long a, long b, long c, long d, long e, long f,
                  long g, long h, long i, long j, long k, long l) {
    return a + b + c + d + e + f + g + h + i + j + k + l;
}

static long encode12(int a, int b, int c, int d, int e, int f,
                     int g, int h, int i, int j, int k, int l) {
    return a * 1L + b * 2L + c * 4L + d * 8L + e * 16L + f * 32L
           + g * 64L + h * 128L + i * 256L + j * 512L + k * 1024L
           + l * 2048L;
}

static long width12(char a, short b, int c, long d, unsigned char e,
                    unsigned short f, unsigned g, unsigned long h,
                    signed char i, int j, char k, long l) {
    return (long)a + b + c + d + e + f + (long)g + (long)h + i + j + k + l;
}

int main(void) {
    pi("a12", add12(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12));
    pi("a12n", add12(-1, -2, -3, -4, -5, -6, -7, -8, -9, -10, -11, -12));
    pi("a12big", add12(1000000000000L, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12));
    pi("e12", encode12(1, 0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 0));
    pi("e12b", encode12(1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1));
    pi("w12", width12(-1, -2, -3, -4, 200, 60000, 4000000000u,
                      18446744073709551615UL, -5, 6, -7, -8));
    pi("w12b", width12('A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L'));

    /* interleaved calls so stack arguments must be flushed correctly */
    long acc = 0;
    for (int i = 0; i < 3; i++) {
        acc += add12(i, i, i, i, i, i, i, i, i, i, i, i);
        acc += add12(1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1);
    }
    pi("acc", acc);
    pi("deep", add12(add12(1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1),
                     2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12));
    return 0;
}
