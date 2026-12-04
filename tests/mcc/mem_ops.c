/* memcpy, memset, memcmp on varied sizes and types */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* memcpy ints */
    int src[5] = {1, 2, 3, 4, 5};
    int dst[5];
    memcpy(dst, src, sizeof(src));
    pi("m1", dst[0] + dst[4]);
    pi("m2", (long)((void *)dst != (void *)src));

    /* memcpy partial, odd byte counts */
    char buf[16];
    memset(buf, 0, sizeof(buf));
    memcpy(buf, "abcdefgh", 5);
    printf("b=%s\n", buf);
    pi("b5", buf[5]);
    memcpy(buf + 1, "XY", 2);
    printf("b=%s\n", buf);

    /* memcpy returns destination */
    char a[8], b[8];
    char *ret = memcpy(a, "seven\0\0", 7);
    pi("r", (long)(ret == a));
    memcpy(b, a, 7);
    pi("r2", memcmp(a, b, 7));

    /* memset: arbitrary bytes and values */
    char m[8];
    memset(m, 'A', 8);
    pi("s1", m[0] + m[7]);
    memset(m, 0, 8);
    pi("s2", m[3]);
    memset(m, -1, 8);
    pi("s3", (unsigned char)m[0]);
    memset(m, 0x41, 3);
    pi("s4", m[3]);
    pi("sret", (long)(memset(m, 1, 1) == m));

    /* int array via memset to zero */
    int ints[4] = {9, 9, 9, 9};
    memset(ints, 0, sizeof(ints));
    pi("i0", ints[2]);
    /* per-byte pattern through int storage */
    unsigned probe;
    memset(&probe, 0xAB, sizeof(probe));
    pi("probe", (long)(probe == 0xABABABABu));

    /* memcmp: equal, different first byte, sign-unsigned byte compare */
    pi("c1", memcmp("abc", "abc", 3));
    pi("c2", memcmp("abc", "abd", 3) < 0);
    pi("c3", memcmp("abd", "abc", 3) > 0);
    pi("c4", memcmp("abc", "abc", 0));
    pi("c5", memcmp("ab\0d", "ab\0e", 4) < 0);
    pi("c6", memcmp("\xff\x01", "\x01\x01", 1) > 0);
    pi("c7", memcmp(ints, ints, sizeof(ints)));

    /* struct and long copies */
    struct P {
        int x;
        long y;
        char z;
    };
    struct P p1 = {1, 2L, 'c'};
    struct P p2;
    memcpy(&p2, &p1, sizeof(p1));
    pi("sp", p2.x + (int)p2.y + p2.z);
    long big = 0x0102030405060708L;
    long big2 = 0;
    memcpy(&big2, &big, sizeof(big));
    pi("big", big == big2);
    memcpy(&big2, &big, 3);
    pi("big3", (unsigned char)big2);
    return 0;
}
