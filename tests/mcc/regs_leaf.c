/* leaf functions, which call nothing: their variables in the registers an
 * expression uses as well, an expression deep enough to want the ones they
 * left, more variables than that, locals in memory among them, and leaves
 * that return a struct or read a va_list */
#include <ulibc.h>
#include <stdarg.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct pair {
    long hi, lo;
};

static struct pair split(long v) {
    long hi = v / 100;
    long lo = v % 100;
    struct pair r;
    r.hi = hi;
    r.lo = lo;
    return r;
}

static long pair_sum(struct pair p) {
    long h = p.hi, l = p.lo;
    return h * 1000 + l;
}

/* five, and an expression that goes through all of them at once */
static long deep(long a, long b, long c, long d, long e) {
    return a * 2 + b * 3 + (c + (d * (e + 1) - (a - b) * (c + d * (e - a))) * (b + c)) -
           (a + b * (c - d * (e + a * (b - c))));
}

/* six: one too many for the registers a leaf keeps, so in the saved ones */
static long six(long a, long b, long c, long d, long e, long f) {
    return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6;
}

static long sumv(int n, ...) {
    va_list ap;
    long s = 0;
    int k = 0;
    va_start(ap, n);
    while (k < n) {
        s += va_arg(ap, long);
        k++;
    }
    va_end(ap);
    return s * 100 + k;
}

static long pickv(int n, int which, ...) {
    va_list ap;
    long got = -1;
    va_start(ap, which);
    for (int k = 0; k <= which && k < n; k++) {
        got = va_arg(ap, long);
    }
    va_end(ap);
    return got * 10 + n;
}

struct wide {
    long v[9];
};

/* a leaf that returns a struct too large for the short copy, with four of
 * its variables in registers: the copy has the five registers left to it */
static struct wide make(long a, long b, long c) {
    struct wide w;
    for (long k = 0; k < 9; k++) {
        w.v[k] = a * k + b - c;
    }
    return w;
}

/* a leaf with a struct that came on the stack, changed and sent back */
static struct wide bump(struct wide w, long by) {
    long k = 0;
    while (k < 9) {
        w.v[k] += by * (k + 1);
        k++;
    }
    return w;
}

/* a leaf that moves structs too large for the short copy: one into a local,
 * and the two a pair of pointers name, traded through the local */
static long trade(struct wide *p, struct wide *q) {
    struct wide t = *p;
    *p = *q;
    *q = t;
    long s = 0;
    for (long k = 0; k < 9; k++) {
        s += p->v[k] * 10 - q->v[k];
    }
    return s;
}

/* memory beside registers in a leaf: an array, a struct, and a variable
 * whose address is taken, with the rest in registers around them */
static long mixed(char c, long l, short s, int n) {
    long buf[6];
    struct pair p;
    long total = l;
    long *lp = &total;
    for (int k = 0; k < 6; k++) {
        buf[k] = l * (k + 1) - s + c;
        *lp += k;
    }
    p.hi = buf[0] + buf[5];
    p.lo = buf[2] * n;
    *lp = *lp + p.hi - p.lo + s * 7;
    return *lp + n;
}

static long digits(unsigned long v) {
    unsigned long n = v;
    long count = 0, sum = 0;
    while (n) {
        sum += (long)(n % 10);
        n /= 10;
        count++;
    }
    return count * 100 + sum;
}

static long gcd(long a, long b) {
    while (b) {
        long t = b;
        b = a % b;
        a = t;
    }
    return a;
}

static long (*fp)(long, long, long, long, long);
static long (*sp)(long, long, long, long, long, long);

int main(void) {
    pi("deep", deep(1, 2, 3, 4, 5));
    pi("deep", deep(-3, 7, -11, 2, 9));
    pi("deep", deep(100, -5, 3, 47, -60));
    pi("six", six(1, 2, 3, 4, 5, 6));
    pi("six", six(-1, 20, -300, 4000, -50000, 600000));
    fp = deep;
    sp = six;
    pi("fp", fp(2, 3, 4, 5, 6) + sp(6, 5, 4, 3, 2, 1) * 1000);
    pi("fp", (*fp)(9, 8, 7, 6, 5) + (*sp)(1, 1, 1, 1, 1, 1));

    struct pair p = split(12345);
    pi("split", p.hi * 10 + p.lo);
    p = split(-987);
    pi("split", p.hi * 10 + p.lo);
    pi("pair", pair_sum(split(7)) + pair_sum(split(456)) * 1000);

    pi("sumv", sumv(3, 1L, 2L, 3L));
    pi("sumv", sumv(8, 1L, 2L, 3L, 4L, 5L, 6L, 7L, 8L));
    pi("sumv", sumv(1, -5L));
    pi("pickv", pickv(9, 0, 10L, 20L, 30L, 40L, 50L, 60L, 70L, 80L, 90L));
    pi("pickv", pickv(9, 8, 10L, 20L, 30L, 40L, 50L, 60L, 70L, 80L, 90L));
    pi("pickv", pickv(3, 12, 1L, 2L, 3L));

    struct wide w = make(2, 50, 7);
    pi("make", w.v[0] * 1000 + w.v[4] * 10 + w.v[8] % 10);
    w.v[3] = 1000;
    struct wide u = bump(w, 3);
    pi("bump", u.v[0] + u.v[3] * 10 + u.v[8] * 100 + w.v[3]);
    struct wide x, y;
    for (long k = 0; k < 9; k++) {
        x.v[k] = k;
        y.v[k] = 100 - k;
    }
    pi("trade", trade(&x, &y) + (x.v[0] + y.v[8]) * 1000);
    pi("trade", trade(&x, &y) * 10 + x.v[5] + y.v[2] * 100);
    pi("mixed", mixed(5, 10, -3, 2));
    pi("mixed", mixed(-4, -7, 300, -1));
    pi("digits", digits(0));
    pi("digits", digits(9876543210UL));
    pi("digits", digits(18446744073709551615UL));
    pi("gcd", gcd(1071, 462) + gcd(17, 5) * 10 + gcd(48, 180) * 100 + gcd(0, 9) * 1000);
    return 0;
}
