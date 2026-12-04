/* bitwise operators: &, |, ^, ~ incl. negative operands and precedence */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

int main(void) {
    pi("and", 0xF0F0 & 0x0FF0);
    pi("or", 0xF0F0 | 0x0F0F);
    pi("xor", 0xAAAA ^ 0x5555);
    pi("xorself", 0x1234 ^ 0x1234);
    pi("not0", ~0);
    pi("not1", ~1);
    pi("notneg", ~-5);
    pi("notbig", ~(long)0);
    pi("negand", -6 & -3);
    pi("negor", -6 | -3);
    pi("negxor", -6 ^ -3);
    pu("uand", 0xDEADBEEFUL & 0xFFFF0000UL);
    pu("uor", 0x8000000000000000UL | 1UL);
    pu("uxor", 0xFFFFFFFFFFFFFFFFUL ^ 0x0F0F0F0F0F0F0F0FUL);
    pi("u_not", (long)(~0u));
    pi("u_not64", (long)(~0UL == 18446744073709551615UL));

    /* precedence: & > ^ > | ; == binds tighter than & */
    pi("p1", 0xF0 | (0x0F & 0x07));
    pi("p2", (0xF0 | 0x0F) & 0x07);
    pi("p3", (0x2 ^ 0x3) | 0x4);
    pi("p4", 0x2 ^ (0x3 | 0x4));
    pi("p5", 1 & (3 ^ 5));
    int v1 = 5, v2 = 5;
    pi("p6", (long)(v1 == (v2 & 1)));      /* v1 == (v2&1) = 0 */
    pi("p7", (long)((v1 == v2) & 1));    /* 1&1 = 1 */
    pi("p8", ~2 + 1);

    /* classic idioms */
    unsigned flags = 0;
    flags |= 1u << 3;
    pi("set", (long)(flags & (1u << 3)));
    flags &= ~(1u << 3);
    pi("clear", (long)(flags & (1u << 3)));
    flags ^= 1u << 5;
    pi("toggle", (long)(flags >> 5));
    pi("mask_test", (long)((0xAB & 0x0F) | (0xCD & 0xF0)));
    /* bit count of 0xFF via shifts */
    unsigned v = 0xA7u;
    int bits = 0;
    while (v) {
        bits += (int)(v & 1u);
        v >>= 1;
    }
    pi("popcount", bits);
    /* xor swap of two vars */
    int a = 33, b = -44;
    a ^= b;
    b ^= a;
    a ^= b;
    pi("swap", a * 1000 + b);
    /* gray code encode/decode */
    unsigned g = 9u;
    unsigned gray = g ^ (g >> 1);
    pi("gray", (long)gray);
    /* long masks */
    long l = 0x0123456789ABCDEFL;
    pu("lhi", (unsigned long)(l >> 32));
    pu("llo", (unsigned long)(l & 0xFFFFFFFFL));
    pu("lswap", ((unsigned long)l >> 48) | ((unsigned long)l << 48) >> 48);
    return 0;
}
