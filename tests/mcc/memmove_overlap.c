/* memmove with overlapping regions in both directions, odd sizes */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* forward overlap: dst < src */
    char f[16];
    strcpy(f, "0123456789");
    memmove(f + 2, f, 8);            /* shift right by 2 */
    printf("f=%s\n", f);
    pi("f2", f[1]);
    pi("f3", f[2]);

    /* backward overlap: dst > src */
    char b[16];
    strcpy(b, "0123456789");
    memmove(b, b + 2, 8);            /* shift left by 2 */
    printf("b=%s\n", b);
    pi("b2", b[8]);
    pi("b3", b[9]);

    /* same pointer: no-op */
    strcpy(b, "same");
    memmove(b, b, 4);
    printf("b=%s\n", b);

    /* overlap by one byte both ways */
    char o[8];
    strcpy(o, "abcdefg");
    memmove(o + 1, o, 6);
    printf("o=%s\n", o);
    strcpy(o, "abcdefg");
    memmove(o, o + 1, 6);
    printf("o=%s\n", o);

    /* odd byte counts through int arrays (unaligned patterns) */
    int src[7] = {0, 1, 2, 3, 4, 5, 6};
    int dst[7] = {9, 9, 9, 9, 9, 9, 9};
    memmove(dst + 1, src, 5 * sizeof(int));
    pi("i1", dst[1]);
    pi("i5", dst[5]);
    pi("i6", dst[6]);
    pi("i0", dst[0]);
    /* 3-byte copies leave stale bytes */
    char t[8];
    strcpy(t, "xxxxxxxx");
    memmove(t + 3, t, 3);
    pi("t0", t[0]);
    pi("t3", t[3]);
    pi("t6", t[6]);
    pi("t7", t[7]);

    /* memmove return value */
    char r[4] = "abc";
    pi("ret", (long)(memmove(r + 1, r, 2) == r + 1));
    pi("rv", r[1]);
    pi("rv2", r[2]);

    /* struct overlap */
    struct S {
        long a;
        long b;
    } arr[2];
    arr[0].a = 1;
    arr[0].b = 2;
    arr[1].a = 3;
    arr[1].b = 4;
    memmove(&arr[1], &arr[0], sizeof(struct S));
    pi("sa", arr[1].a + arr[1].b);
    pi("sb", arr[0].a);
    return 0;
}
