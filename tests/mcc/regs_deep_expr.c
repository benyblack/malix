/* expressions nested deeper than the compiler has scratch registers: the
 * oldest values give up their registers to the stack while the deeper ones
 * are made, and come back */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long f(long x) {
    return x * 3 - 1;
}

static long g(long x, long y) {
    return x * y + 1;
}

int main(void) {
    long a = 1, b = 2, c = 3, d = 4, e = 5, h = 6, i = 7, j = 8, k = 9, l = 10, m = 11, n = 12;
    for (int t = 0; t < 3; t++) {
        /* right-nested: every sum made so far is in a register while the
         * next is made */
        long r1 = a + (b + (c + (d + (e + (h + (i + (j + (k + (l + (m + n))))))))));
        long r2 = a + (b * (c + (d * (e + (h * (i + (j * (k + (l * (m + n))))))))));
        long r3 = a * (b + (c * (d + (e * (h + (i * (j + (k * (l + (m * n))))))))));
        /* left-nested: two registers at a time */
        long r4 = ((((((((((((a + b) + c) + d) + e) + h) + i) + j) + k) + l) + m) + n) * 2);
        /* with calls at the leaves and in the middle */
        long r5 = f(a + (b + (c + (d + (e + (h + (i + (j + (k + (l + f(m + n)))))))))));
        long r6 = g(a, b + (c + g(d, e + (h + g(i, j + (k + g(l, m + n))))))) +
                  g(a + (b * (c + (d + g(e, h + i + (j * (k + g(l, m))))))), n + 1);
        /* comparisons and logic made as values */
        long r7 = (a < b) + ((c < d) << 1) + ((e < h) << 2) + ((i < j) << 3) +
                  (((a < b) + ((c < d) + ((e < h) + ((i < j) + ((k < l) + (m < n)))))) < 4);
        long r8 = (a & (b | (c ^ (d & (e | (h ^ (i & (j | (k ^ (l & (m | n))))))))))) +
                  ((a + b + c + d + e + h + i + j + k + l + m + n) & 1023);
        /* a value in an argument register at the top of it all */
        long r9 = f(r1 + (r2 + (r3 + (r4 + (r5 + (r6 + (r7 + (r8 + (a + (b + (c + (d + (e + (h + 1)))))))))))))) - f(r1);
        pi("r1", r1);
        pi("r2", r2);
        pi("r3", r3);
        pi("r4", r4);
        pi("r5", r5);
        pi("r6", r6);
        pi("r7", r7);
        pi("r8", r8);
        pi("r9", r9);
        pi("deep", f(a) + (f(b) + (f(c) + (f(d) + (f(e) + (f(h) + (f(i) + (f(j) + (f(k) + (f(l) + (f(m) + f(n))))))))))) - a);
        a = a + t + 1;
        b = b * 3 - t;
        m = m + n;
    }
    return 0;
}
