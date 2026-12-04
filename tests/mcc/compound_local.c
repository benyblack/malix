/* all compound assignment operators on local scalars */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int a = 10;
    a += 5;
    pi("add", a);
    a -= 3;
    pi("sub", a);
    a *= 4;
    pi("mul", a);
    a /= 6;
    pi("div", a);
    a %= 5;
    pi("mod", a);
    a <<= 3;
    pi("shl", a);
    a >>= 1;
    pi("shr", a);
    a &= 0x1C;
    pi("and", a);
    a |= 0x41;
    pi("or", a);
    a ^= 0xFF;
    pi("xor", a);

    long l = 1000000000000L;
    l += 250L;
    pi("ladd", l);
    l *= 3L;
    pi("lmul", l);
    l /= 1000L;
    pi("ldiv", l);
    l %= 7919L;
    pi("lmod", l);
    l <<= 13;
    pi("lshl", l);
    l >>= 7;
    pi("lshr", l);
    l &= 0x00FF00FF00FF00FFL;
    pi("land", l);
    l |= 0x0F0F000000000F0FL;
    pi("lor", l);
    l ^= l;
    pi("lxor", l);

    unsigned u = 3000000000u;
    u += 1500000000u;                /* wraps */
    pi("uadd", (long)u);
    u /= 7u;
    pi("udiv", (long)u);
    u %= 1000u;
    pi("umod", (long)u);
    u ^= 0xFFFFFFFu;
    pi("uxor", (long)u);

    char c = 100;
    c += 27;                         /* wraps to negative */
    pi("cadd", (long)c);
    c /= 3;
    pi("cdiv", (long)c);
    short s = 30000;
    s *= 2;                          /* wraps */
    pi("smul", (long)s);
    unsigned char uc = 250;
    uc += 10;                        /* wraps to 4 */
    pi("ucadd", (long)uc);
    uc >>= 1;
    pi("ucshr", (long)uc);

    /* compound assignment result usable as value */
    int b = 1;
    pi("asval", b += 41);
    pi("aschain", (b += 1));
    pi("b", b);
    /* self-referencing */
    int n = 50;
    n += n;
    pi("self", n);
    n *= 2;
    pi("self2", n);
    return 0;
}
