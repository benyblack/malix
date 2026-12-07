/* parameters: used, changed and carried across calls; of narrow types, which
 * arrive as the caller made them; past the eighth, which arrive on the
 * stack; and the named ones of a variadic function */
#include <ulibc.h>
#include <stdarg.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long fib(long n) {
    return n < 2 ? n : fib(n - 1) + fib(n - 2);
}

static long id(long v) {
    return v + 1;
}

static long use9(long a, long b, long c, long d, long e, long f, long g, long h, long i) {
    a += i;
    b -= a;
    c *= 2;
    d = a + b;
    e = fib(d % 8);
    f = g;
    g = h;
    h = i;
    i = a * b;
    return a + b * 2 + c + d + e + f + g + h + i * 3;
}

static long narrow(char a, short b, unsigned char c, unsigned short d, int e, unsigned f,
                   long g, unsigned long h, signed char i, unsigned short j) {
    a = (char)(a * 2);
    b = (short)(b - 1000);
    c = (unsigned char)(c + 200);
    d = (unsigned short)(d * 3);
    e = -e;
    f = f + 3000000000u;
    g = -g;
    h = h + 1000000000000UL;
    i = (signed char)(i * 100);
    j = (unsigned short)(j + 60000);
    return a + b * 2 + c * 3 + d + e + (long)(f % 1000) + g % 1000 + (long)(h % 1000) + i * 5 +
           j;
}

static long variadic(int n, long base, ...) {
    va_list ap;
    va_start(ap, base);
    long s = base;
    for (int k = 0; k < n; k++) {
        s += va_arg(ap, long) * (k + 1);
    }
    va_end(ap);
    return s + n * 2;
}

static int bits(int a, int b, int c, int d, int e, int f, int g, int h, int i, int j, int k,
                int l) {
    return (a & 1) | ((b & 1) << 1) | ((c & 1) << 2) | ((d & 1) << 3) | ((e & 1) << 4) |
           ((f & 1) << 5) | ((g & 1) << 6) | ((h & 1) << 7) | ((i & 1) << 8) |
           ((j & 1) << 9) | ((k & 1) << 10) | ((l & 1) << 11);
}

int main(void) {
    for (long k = 0; k < 4; k++) {
        pi("use9", use9(k, k + 1, k + 2, k + 3, k + 4, k + 5, k + 6, k + 7, k + 8));
        pi("use9c", use9(id(k), k + 1, id(k + 2), k + 3, k + 4, k + 5, id(k + 6), k + 7,
                         fib(k + 2)));
    }
    pi("narrow", narrow(100, 30000, 200, 60000, -5, 4000000000u, -1234567890123L,
                        18000000000000000000UL, 3, 5000));
    pi("narrow2", narrow(-100, -30000, 56, 1000, 5, 100u, 1234567890123L, 5UL, -3, 65535));
    pi("var", variadic(3, 100, 1, 2, 3));
    pi("var2", variadic(5, -10, fib(5), fib(6), fib(7), fib(8), fib(9)));
    pi("var3", variadic(0, 7));
    pi("varc", variadic(2, id(1), id(2), id(3)));
    pi("bits", bits(1, 0, 1, 1, 0, 1, 0, 0, 1, 1, 0, 1));
    pi("bits2", bits(0, 1, 0, 0, 1, 0, 1, 1, 0, 0, 1, 0));
    pi("bitsc", bits(id(0), id(0), id(1), 0, 1, 0, 1, 1, 0, 0, 1, id(0)));
    return 0;
}
