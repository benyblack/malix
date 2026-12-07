/* local variables across calls, loops and branches, of every integer type;
 * shadowed in nested blocks; more of them than any machine has registers;
 * and a goto over a declaration */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long fib(long n) {
    return n < 2 ? n : fib(n - 1) + fib(n - 2);
}

static long sum10(long a, long b, long c, long d, long e, long f, long g, long h, long i,
                  long j) {
    return a + b * 2 + c * 3 + d + e + f + g + h + i + j;
}

int main(void) {
    long a = 1, b = 2, c = 3;
    int i = -4;
    unsigned u = 4000000000u;
    short s = -300;
    char ch = 'A';
    unsigned char uc = 250;
    unsigned long ul = 0xfedcba9876543210UL;
    bool flag = false;
    for (int k = 0; k < 5; k++) {
        a += k;
        b = b * 2 + a;
        c = fib(k + 3) + a - b;
        i = i * 3 - k;
        u += 1000000000u;
        s = (short)(s + k * 1000);
        ch = (char)(ch + 1);
        uc = (unsigned char)(uc + 3);
        ul ^= (unsigned long)k << 40;
        flag = !flag;
        pi("k", a * 1000 + b + c + i + (long)(u % 1000) + s + ch + uc + (long)(ul % 1000) +
                  (long)flag);
        if (k % 2 == 0) {
            a--;
        } else {
            b += 10;
        }
        while (c > 100) {
            c = fib(c % 11);
        }
    }
    pi("end", a + b + c + i + s + ch + uc + (long)u % 7 + (long)(ul % 97));

    /* shadowed in nested blocks, the outer ones read and written inside */
    int x = 1;
    {
        int x = 10;
        {
            int x = 100;
            pi("x3", x);
            x++;
            pi("x3b", x);
        }
        pi("x2", x);
        x += 5;
    }
    pi("x1", x);
    long y = x;
    {
        long x = y * 7;
        y = x - 1;
    }
    pi("y", y);

    /* sixteen, all of them used across a call: some stay in the frame */
    long v1 = 1, v2 = 2, v3 = 3, v4 = 4, v5 = 5, v6 = 6, v7 = 7, v8 = 8;
    long v9 = 9, v10 = 10, v11 = 11, v12 = 12, v13 = 13, v14 = 14, v15 = 15, v16 = 16;
    for (int k = 0; k < 4; k++) {
        v1 += v2;
        v3 -= v4;
        v5 *= 2;
        v6 = v7 + v8;
        v9 ^= v10;
        v11 = v12 % (v13 + 1);
        v14 = -v15 + v16;
        v16 = fib(k + 2);
        v2 = sum10(v1, v2, v3, v4, v5, v6, v7, v8, v9, v10) + v11 * v12 - v13 + v14 * v15 - v16;
        pi("v", v1 + v2 * 2 + v3 + v4 + v5 + v6 * 3 + v7 + v8 + v9 - v10 + v11 + v12 + v13 +
                  v14 + v15 + v16 * 2);
    }

    /* a goto over a declaration, and back */
    int g = 3, rounds = 0;
again:
    g += rounds;
    rounds++;
    if (g < 20) {
        goto again;
    }
    if (g > 2) {
        goto over;
    }
    {
        int skipped = 99; /* never reached, never read */
        (void)skipped;
    }
over:
    pi("g", g * 100 + rounds);

    /* uninitialized until the loop, then carried */
    long carry;
    int n;
    for (n = 0; n < 6; n++) {
        if (n == 0) {
            carry = 1;
        } else {
            carry = carry * n + fib(n);
        }
        carry -= n;
    }
    pi("carry", carry + n);
    return 0;
}
