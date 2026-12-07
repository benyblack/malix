/* frames of every size and shape around the variables in registers: one too
 * large for a single instruction, locals of every alignment among them,
 * parameters past the eighth beside ones in registers, structs by value, a
 * variadic function with both, and a function whose __asm__ clobbers the
 * registers its locals would be in */
#include <ulibc.h>
#include <stdarg.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static unsigned long seed = 12345;

static long rnd(void) {
    seed = seed * 1103515245UL + 12345;
    return (long)((seed >> 16) & 0xffff);
}

/* more than 500 bytes of locals, and four variables in registers above them */
static long big(long a, long b) {
    char bytes[600];
    short words[40];
    long quads[6];
    long i = a;
    long total = b;
    for (long k = 0; k < 600; k++) {
        bytes[k] = (char)(k % 97 + i % 5);
    }
    for (long k = 0; k < 40; k++) {
        words[k] = (short)(bytes[k * 15] * 2 - i);
    }
    for (long k = 0; k < 6; k++) {
        quads[k] = words[k * 6] + total + k;
        total += quads[k] % 13;
    }
    long sum = 0;
    for (long k = 0; k < 600; k += 7) {
        sum += bytes[k];
    }
    for (long k = 0; k < 40; k++) {
        sum += words[k] % 100;
    }
    return sum % 100000 * 100 + total % 100 + i % 7;
}

/* every alignment, with registers between them */
static long align_mix(long a, unsigned char u, long b) {
    char c1 = 'x';
    short s1 = -305;
    int i1 = -70005;
    long l1 = -5000000007L;
    char arr[3];
    long l2 = 77;
    short s2 = 12345;
    unsigned ui = 4000000000u;
    int i2 = -1;
    arr[0] = (char)(c1 + u % 26);
    arr[1] = (char)(s1 % 100 + 70);
    arr[2] = (char)(i1 % 10 + '9');
    s2 += (short)(i2 * 3);
    i2 += (int)(ui % 1000);
    l2 += l1 % 1000;
    return arr[0] * 1000000 + (arr[1] + arr[2]) * 10000 + (s1 % 1000 + s2 % 1000) * 100 +
           (i1 % 100 + i2 % 1000) + l2 % 100 + (l1 % 10) * 10000000L + a % 3 + b % 5 +
           (long)(u % 7) * 10000000000L;
}

/* three past the eighth: on the stack, next to eight in registers, with a
 * call in the middle of them */
static long eleven(long a, long b, long c, long d, long e, long f, long g, long h, long i,
                   long j, long k) {
    long acc = a + b * 2;
    acc += rnd() % 3;
    acc += c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8;
    acc ^= i;
    acc += j * k - k;
    return acc % 100000;
}

/* the same without a call */
static long eleven_leaf(long a, long b, long c, long d, long e, long f, long g, long h, long i,
                        long j, long k) {
    long acc = a - b;
    acc += c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8 + i * 9 + j * 10 + k * 11;
    for (long n = 0; n < 3; n++) {
        acc = acc * 2 % 99991 + i - j + k;
    }
    return acc;
}

struct small {
    int a, b;
};

struct wide {
    long v[9];
};

/* a struct by value in a register, one too large for any, and scalars
 * before, between and after them */
static long take(struct small s, long x, struct wide w, long y, long z) {
    long t = s.a * 10 + s.b;
    s.a += x; /* the callee's own copy */
    t += x * 100 + y * 1000 + z * 10000;
    for (int k = 0; k < 9; k++) {
        t += w.v[k] * (k + 1);
        w.v[k] = 0;
    }
    return t % 1000000007;
}

static long wide_sum(struct wide w, long a, long b, long c, long d, long e, long f, long g) {
    long s = a + b + c + d + e + f + g;
    for (int k = 0; k < 9; k++) {
        s += w.v[k];
    }
    return s;
}

/* variadic, with a named parameter in a register and a loop of its own */
static long vsum(long base, const char *name, ...) {
    va_list ap;
    long total = base;
    long n = 0;
    va_start(ap, name);
    for (;;) {
        long v = va_arg(ap, long);
        if (v < 0) {
            break;
        }
        total += v * ++n;
        total = total % 100000;
    }
    va_end(ap);
    while (*name) {
        total += *name++;
    }
    return total;
}

static long clobbered(long a, long b) {
    long x = a * 2, y = b + 1;
    __asm__ volatile("" : : : "x19", "x21");
    x += y;
    y -= a;
    __asm__ volatile("add %0, %0, #1" : "+r"(x) : : "x20", "memory");
    x = x * 3 - y;
    return x % 1000 * 1000 + y % 1000;
}

static long asm_leaf(long a) {
    long x = a + 1, y = a - 1;
    __asm__ volatile("mov x13, #5\n\t"
                     "add %0, %0, x13"
                     : "+r"(x)
                     :
                     : "x13");
    x *= 2;
    y += x;
    return x * 1000 + y % 100;
}

static long rec(long n, long acc) {
    if (n == 0) {
        return acc;
    }
    return rec(n - 1, acc * 2 % 100003 + n);
}

int main(void) {
    pi("big", big(3, 4));
    pi("big", big(-2, 100));
    pi("align", align_mix(7, 200, -9));
    pi("align", align_mix(-8, 3, 12));
    seed = 777;
    pi("eleven", eleven(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11));
    pi("eleven", eleven(100, -5, 33, 44, 55, 66, 77, 88, 99, 111, 222));
    pi("eleven_leaf", eleven_leaf(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11));
    pi("eleven_leaf", eleven_leaf(50, 40, 30, 20, 10, 1, 2, 3, 400, -5, 6000));

    struct small s;
    s.a = 12;
    s.b = 34;
    struct wide w;
    for (int k = 0; k < 9; k++) {
        w.v[k] = k * 100 + rnd();
    }
    long before = 0;
    for (int k = 0; k < 9; k++) {
        before += w.v[k];
    }
    pi("take", take(s, 5, w, 6, 7));
    long after = 0;
    for (int k = 0; k < 9; k++) {
        after += w.v[k];
    }
    pi("keep", s.a * 100 + s.b + (before == after));
    pi("wide", wide_sum(w, 1, 2, 3, 4, 5, 6, 7));

    pi("vsum", vsum(1, "ab", 3L, 5L, -1L));
    pi("vsum", vsum(10, "", 1L, 2L, 3L, 4L, 5L, 6L, 7L, 8L, 9L, 10L, 11L, 12L, 13L, 14L,
                    -1L));
    pi("vsum", vsum(0, "xyz", 1000L, -1L));

    pi("clobbered", clobbered(7, 9));
    pi("clobbered", clobbered(-3, 40));
    pi("asm_leaf", asm_leaf(10));
    pi("asm_leaf", asm_leaf(-4));
    pi("rec", rec(1, 1));
    pi("rec", rec(20, 3));
    return 0;
}
