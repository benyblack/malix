/* shifts by a constant count on values known only at run time: the count is
 * in the instruction, for every width and signedness, and the count of a
 * left shift runs from the top of the register down */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

int main(void) {
    int i = 12345;
    unsigned u = 0x80000000u;
    long l = 0x0123456789abcdefL;
    unsigned long ul = 0x8000000000000000UL;
    short s = -1234;
    unsigned char c = 0x12;
    for (int k = 0; k < 4; k++) {
        pi("ishl4", i << 4);
        pi("ishl7", i << 7);
        pi("ishr4", i >> 4);
        pi("ishr31", i >> 31);
        pu("ushr16", (unsigned long)(u >> 16));
        pu("ushr31", (unsigned long)(u >> 31));
        pi("lshl4", l << 4);
        pi("lshl1", l << 1);
        pi("lshl63", l << 63);
        pi("lshr4", l >> 4);
        pi("lshr63", l >> 63);
        pu("ulshr16", ul >> 16);
        pu("ulshr63", ul >> 63);
        pi("ush1", (long)((unsigned short)s << 1));
        pi("ssh3", (long)(s << 3));
        pi("sshr3", s >> 3);
        pi("cshl4", c << 4);
        pi("cshl1", c << 1);
        pi("lshl32", l << 32);
        pi("lshr32", l >> 32);
        /* the same with the shifted value on both sides */
        pi("both", (l << 4) + (l >> 4));
        pi("mix", (i >> 2) * 3 + (int)(u >> 8) + (int)(ul >> 40));
        i = -i;
        l = -l;
        s = (short)(s * 3);
        c = (unsigned char)(c + 0x6d);
        u = 0xfffffff0u;
        ul = 0xfffffffffffffff0UL;
    }
    return 0;
}
