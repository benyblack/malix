/* a compound division or remainder where the other operand's type is wider
 * than the variable's: the operation runs in the wider type, and what comes
 * out is cut back to the variable, as the plain assignment does */
#include <ulibc.h>

static unsigned long wide = 0x100000001UL;
static long swide = 0x100000001L;

int main(void) {
    unsigned u = 1;
    u /= 0x100000001UL;
    printf("u=%u\n", u);
    unsigned v = 1;
    v = v / 0x100000001UL;
    printf("v=%u\n", v);
    unsigned w = 5;
    w %= 0x100000002UL;
    printf("w=%u\n", w);
    unsigned short s = 1;
    s /= 0x100000001UL;
    printf("s=%u\n", s);
    unsigned q = 10;
    q /= 3UL;
    printf("q=%u\n", q);
    unsigned r = 4294967295u;
    r %= 4294967296UL;
    printf("r=%u\n", r);
    int i = -8;
    i /= 2L;
    printf("i=%d\n", i);
    int j = -7;
    j %= 4294967296UL;
    printf("j=%d\n", j);
    int k = -7;
    k %= swide;
    printf("k=%d\n", k);
    unsigned t = 100;
    t /= wide;
    printf("t=%u\n", t);
    t = 4000000000u;
    t /= wide;
    printf("t=%u\n", t);
    unsigned c = 0;
    for (int n = 0; n < 6; n++) {
        c = (unsigned)(c * 1103515245u + 12345u);
        unsigned a = c, b = c, d = c, e = c;
        a /= 0x100000000UL + n;
        b %= 0x100000000UL + n;
        d /= (unsigned long)n * 1000000000UL + 7;
        e %= (unsigned long)n * 1000000000UL + 7;
        unsigned p = c, q = c, s = c, v = c;
        p = p / (0x100000000UL + n);
        q = q % (0x100000000UL + n);
        s = s / ((unsigned long)n * 1000000000UL + 7);
        v = v % ((unsigned long)n * 1000000000UL + 7);
        printf("n=%u %u %u %u %u %u %u %u %u\n", c, a, b, d, e, p == a, q == b, s == d, v == e);
    }
    return 0;
}
