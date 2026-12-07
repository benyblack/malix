/* every integer type in a register: signed and unsigned, narrow and wide, as
 * locals and as parameters, with the operations that wrap them, widen them
 * and cut them back; and pointers and bools among them */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

/* unsigned wrap-around in the narrow types, each step of it kept */
static long wraps(unsigned char uc, unsigned short us, unsigned u, unsigned long ul) {
    uc += 100;
    us += 60000;
    u += 3000000000u;
    ul += 0xf000000000000000UL;
    uc ^= (unsigned char)us;
    us |= (unsigned short)u;
    u >>= 3;
    ul <<= 4;
    uc++;
    us--;
    u += us;
    ul -= uc;
    return (long)uc * 100000000 + (long)(us % 100000) * 1000 + (long)(u % 1000) +
           (long)(ul % 100);
}

/* the signed narrow types around zero and their bounds */
static long narrows(signed char sc, short s, int i) {
    sc += 100;
    s += 12000;
    i += 1000000;
    sc--;
    s--;
    i--;
    sc *= 2;
    s /= 3;
    i %= 7;
    return (long)sc * 1000000 + s * 100 + (long)i;
}

static long bools(bool a, bool b) {
    bool c = a && b;
    bool d = a == b;
    c += 1;
    d -= 1;
    d = !d;
    d |= a;
    c &= d ^ true;
    c -= 2;
    return (long)c * 100 + (long)d * 10 + (long)a + (long)b * 5;
}

/* narrow to wide and back */
static long widen(unsigned char uc, short s, char c, unsigned short us) {
    long l = uc;
    long m = s;
    unsigned i = (unsigned)c;
    long n = us;
    l += m;
    m -= (long)i;
    i += (unsigned)n;
    n *= 2;
    unsigned char back = (unsigned char)(l + m);
    short backs = (short)((n + m) % 30000);
    return l * 100000 + m * 1000 + (long)i + n * 10 + back + backs;
}

static long cuts(long l, unsigned long ul) {
    int i = (int)(l & 0x7fffffff);
    unsigned u = (unsigned)ul;
    short s = (short)(ul & 0x0fff);
    char c = (char)(l & 0x7f);
    i += 1;
    u -= 4;
    s *= 3;
    c -= 1;
    return (long)i * 1000 + (long)(u % 1000) + s * 10 + c;
}

static long shifts(unsigned long ul, unsigned u, int n) {
    ul >>= n;
    u <<= (n & 15);
    ul |= u;
    u ^= (unsigned)ul;
    ul &= ~(1UL << n);
    return (long)(ul % 1000000007UL) + (long)(u % 100000);
}

static long divmod(long a, long b, unsigned ua, unsigned ub) {
    long q = a / b, r = a % b;
    unsigned uq = ua / ub, ur = ua % ub;
    q += (long)uq;
    r += (long)ur;
    a /= -b;
    ua %= 7;
    return q * 1000 + r * 10 + a + (long)ua;
}

static long statics(long a) {
    static long total;
    static int count;
    total += a;
    count++;
    long local = total * 2 - count;
    total -= local % 3;
    return total * 10 + count + local % 100;
}

int main(void) {
    pi("wraps", wraps(200, 60000, 4000000000u, 0xfedcba9876543210UL));
    pi("wraps2", wraps(1, 1, 0, 0));
    pi("wraps3", wraps(255, 65535, 4294967295u, 0xffffffffffffffffUL));
    pi("narrows", narrows(-100, -30000, -500000));
    pi("narrows2", narrows(-40, 12000, 500000));
    pi("narrows3", narrows(-37, 20767, 2147483647 - 1000000));
    pi("bools", bools(true, true));
    pi("bools2", bools(true, false));
    pi("bools3", bools(false, true));
    pi("bools4", bools(false, false));
    pi("widen", widen(200, -300, 'q', 60000));
    pi("widen2", widen(0, 32767, 0, 1));
    pi("cuts", cuts(0x123456789abcdefL, 0xabcdef0123456789UL));
    pi("cuts2", cuts(-1, 0xffffffffffffffffUL));
    pi("shifts", shifts(0xdeadbeefcafebabeUL, 0x87654321u, 5));
    pi("shifts2", shifts(0xffffffffffffffffUL, 1, 31));
    pi("divmod", divmod(-1000, 7, 4000000000u, 12345u));
    pi("divmod2", divmod(123456789, -1000, 7, 4));

    /* the same types as locals, carried through a loop that calls */
    signed char sc = -5;
    short s = -300;
    int i = -7;
    long l = -9;
    unsigned char uc = 250;
    unsigned short us = 65000;
    unsigned u = 4000000000u;
    unsigned long ul = 0xfffffffffffffff0UL;
    for (int k = 0; k < 5; k++) {
        sc -= 3;
        s *= -2;
        i += k * 1000;
        l *= 2;
        uc += 7;
        us += 1000;
        u -= 1000000;
        ul -= 3;
        pi("k", (long)sc + s + i + l % 1000 + (long)uc * 2 + (long)us % 97 + (long)(u % 53) +
                   (long)(ul % 101));
    }
    pi("end", (long)sc * 100 + (long)s * 10 + i + l % 100 + (long)uc + (long)us % 100 +
              (long)(u % 10) + (long)(ul % 10));

    /* register, and a pointer walked along */
    register long r = 1;
    static char buf[8];
    char *p = buf;
    *p++ = 'a';
    *(p += 2) = 'c';
    p--;
    *p = 'b';
    p += 3;
    const char *q = "hello";
    p[0] = q[1];
    p[1] = *(q + 4);
    p[2] = *q;
    for (int k = 0; k < 4; k++) {
        r += *p;
        p--;
    }
    pi("buf", buf[0] + buf[1] * 100 + buf[2] * 10000 + buf[3] * 1000000 + buf[4] * 100000000L +
              buf[5] * 10000000000L + (long)buf[6] * 1000000000000L);
    pi("p", (p - buf) * 10 + r % 10);

    /* comparisons across the types, both in registers */
    pi("cmp", (sc < s) + (s <= i) * 2 + (i > l) * 4 + ((unsigned)l > u) * 8 + (uc >= us) * 16 +
                 ((unsigned short)us == (unsigned short)s) * 32 +
                 (ul != (unsigned long)l) * 64 + (r == 0) * 128);
    pi("mix", (sc + s) * i + (l / 4) + (long)(uc * us) + (long)(u / 3) + (long)(ul % 1000));
    pi("statics", statics(5));
    pi("statics", statics(-2));
    pi("statics", statics(100));
    return 0;
}
