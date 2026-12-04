/* shifts: well-defined counts only; signed right shift is arithmetic */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

int main(void) {
    pi("shl1", 1 << 4);
    pi("shl2", 3 << 10);
    pi("shr1", 1024 >> 3);
    pi("shr2", 1000 >> 1);
    pi("shl31", 1 << 30);
    pi("shl31b", (long)(1u << 31));  /* 2^31 as unsigned */
    unsigned u = 0x80000000u;
    pi("ushr", (long)(u >> 16));     /* logical shift of unsigned */
    pi("ushr0", (long)(u >> 31));
    int n = -16;
    pi("sshr", n >> 2);              /* implementation-defined: arithmetic */
    pi("sshr1", -1 >> 1);
    pi("sshr2", (-64) >> 4);
    int sh = 5;
    pi("vshl", 2 << sh);
    pi("vshr", 640 >> sh);
    pi("sh0", 12345 << 0);
    pi("sh0r", 12345 >> 0);

    long l = 1L;
    pi("lshl62", l << 62);
    pi("lshr60", (l << 62) >> 60);
    unsigned long ul = 0xF000000000000000UL;
    pu("ulshr", ul >> 60);
    pi("lnegshr", (-8L) >> 1);
    long lc = 63;
    pi("lvshl", 1L << lc);
    pi("lvshr", (long)(0x4000000000000000UL >> 62));

    /* shift of shifted */
    pi("chain", ((1 << 4) << 4) >> 2);
    /* shifts in compound context */
    int x = 1;
    x <<= 10;
    pi("cshl", x);
    x >>= 3;
    pi("cshr", x);
    unsigned ux = 0xF0u;
    ux <<= 4;
    pi("cshlu", (long)ux);
    ux >>= 8;
    pi("cshru", (long)ux);
    /* masked extraction idiom */
    unsigned v = 0x12345678u;
    pi("byte3", (long)((v >> 24) & 0xff));
    pi("byte0", (long)(v & 0xff));
    pi("low12", (long)((v << 20) >> 20));
    return 0;
}
