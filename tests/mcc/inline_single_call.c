/* A function that one call is left to is made there once the whole file was
 * read: its locals among the caller's, a parameter changed in the body, a
 * local an address is taken of, a static local of its own, an early return
 * from a loop and from a switch, a call of another such function inside it,
 * and one called for what it does.  One has its address in a pointer: that
 * one stays. */
#include <ulibc.h>

static long g;

static long total(const long *p, long n) {
    long s = 0, k = 1;
    for (long i = 0; i < n; i++) {
        s += p[i] * k;
        k = k * 3;
        if (s > 1000) {
            s -= 1000;
        }
    }
    return s + k;
}

static long bend(long a, long b) {
    a = a * 2 + b;
    b = b ^ a;
    if (a > b) {
        long t[3];
        long *p = &a;
        *p -= 5;
        t[0] = a;
        t[1] = b;
        t[2] = *p + 1;
        return t[0] + t[1] * 2 + t[2];
    }
    switch (b & 3) {
    case 0:
        return a;
    case 1:
        b += 4;
        break;
    default:
        g += 1;
    }
    while (b > 50) {
        b -= 20;
    }
    return a * 3 + b;
}

static long counter(long a) {
    static long c = 3;
    c = c + a;
    return c;
}

static long inner(long a) {
    long r = a;
    for (long i = 0; i < 3; i++) {
        r = r + i;
        if (r > 100) {
            return r * 2;
        }
    }
    return r;
}

static long outer(long a) {
    long x = inner(a);
    if (x > 40) {
        return x - 40;
    }
    return x + counter(a);
}

static void bump(long a) {
    g = g * 2 + a;
}

static long addressed(long a) {
    return a * 7 + 1;
}

static long (*const fp)(long) = addressed;

int main(void) {
    long data[8];
    for (int i = 0; i < 8; i++) {
        data[i] = i * 17 - 30;
    }
    long acc = total(data, 8);
    acc = acc * 10 + bend(acc, acc / 3);
    bump(acc & 0xff);
    acc = acc + outer(acc % 50) + g;
    acc += addressed(3) + (fp == addressed ? fp(4) : 0);
    printf("acc=%ld g=%ld\n", acc, g);
    return acc == 4979105 && g == 51 ? 0 : 1;
}
