/* variables in registers wherever a value decides a branch: if, while, do,
 * for, switch on every width, the conditional operator, && and || with
 * calls in them, and comparisons between two of them */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long calls;

static long f(long x) {
    calls++;
    return x * 2 + 1;
}

static long classify(long v) {
    /* a leaf: each test is one instruction on the register */
    if (v < 0) {
        return -1;
    }
    if (v == 0) {
        return 0;
    }
    if (v % 2) {
        return 1;
    }
    return v % 3 ? 2 : 3;
}

static long tally(char c) {
    long n = 0;
    switch (c) {
    case 'a':
        n += 1;
        /* fall through */
    case 'b':
        n += 2;
        break;
    case 'c':
    case 'd':
        n += 4;
        break;
    default:
        n += 8;
        break;
    }
    return n;
}

static long nested(long a, int b) {
    long r = 0;
    switch (a % 4) {
    case 0:
        r = 1;
        break;
    case 1:
        switch (b % 3) {
        case 0:
            r = 10;
            break;
        case 1:
            r = 11;
            break;
        default:
            r = 12;
        }
        r += 100;
        break;
    case 2:
        r = 2;
        /* fall through */
    default:
        r += 1000;
    }
    return r;
}

int main(void) {
    long a = 3, b = -2, c = 0, d = 7, t = 0;
    int i = -5;
    unsigned u = 4000000000u;
    char ch = 'k';
    bool on = true;

    if (a) {
        t += 1;
    }
    if (!c) {
        t += 2;
    }
    if (a > b && b) {
        t += 4;
    }
    if (a > b || c) {
        t += 8;
    }
    if (a < b) {
        t += 16;
    } else if (b) {
        t += 32;
    } else {
        t += 64;
    }
    if (u > 5) {
        t += 128;
    }
    if (ch == 'k' && i < 0 && on) {
        t += 512;
    }
    pi("t", t);

    while (a < 20) {
        a += b > 0 ? 3 : 1;
    }
    pi("a", a);
    while (b) {
        b++;
    }
    pi("b", b);
    for (;;) {
        c += 1;
        if (c > 5) {
            break;
        }
        if (c % 2) {
            continue;
        }
        d += c;
    }
    pi("cd", c * 100 + d);
    do {
        i += 2;
    } while (i < 0);
    pi("i", i);
    for (int k = 0; u > 5; k++) {
        u >>= 4;
        i += k;
        if (k > 6) {
            u = 0;
        }
    }
    pi("ui", i + (long)u);

    for (long k = -3; k <= 3; k++) {
        pi("cl", k * 10 + classify(k));
    }
    pi("cl", classify(1000) + classify(6) * 10);
    pi("tally", tally('a') + tally('b') * 100 + tally('c') * 10000 + tally('z') * 1000000);
    for (long k = 0; k < 5; k++) {
        pi("n", nested(k, (int)k) + nested(k, k + 1) * 100 + nested(k, k + 2) * 10000);
    }

    t = a > b ? (b > c ? 1 : c ? 2 : 3) : (d ? 4 : 5);
    pi("tern", t);
    long x = 0;
    for (int k = 0; k < 8; k++) {
        x = k % 3 == 0 ? x + a : k % 3 == 1 ? x - b : x * 2;
        t = u ? (long)i : d;
        pi("x", x * 10 + t % 10);
    }

    calls = 0;
    long r1 = (f(a) > 0) && (f(b) < 0);
    long r2 = (f(b) < 0) || f(c);
    long r3 = !f(a) && f(d);
    long r4 = f(c) ? a : b;
    pi("r", r1 + r2 * 10 + r3 * 100 + r4 * 1000 + calls * 10000000L);
    long a2 = a, b2 = b;
    pi("r", (a > b) == (c < d) + ((a == a2) != (b != b2)) * 10 + (a <= a2) * 100 + (b >= a) * 1000 +
              (u < 10) * 10000 + ((unsigned)a > u) * 100000 + ((unsigned long)b > 0) * 1000000);
    pi("r", (ch < 'z') + (ch <= 'k') * 2 + (i > -6) * 4 + (i >= -5) * 8 + (d == 7) * 16 +
              (d != 7) * 32 + on * 64 + !on * 128 + !!c * 256 + -!c * 512);
    return 0;
}
