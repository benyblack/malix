/* explicit cast chains across all integer widths and pointers */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

int main(void) {
    /* int <-> char/short chains */
    pi("c1", (long)(char)(short)(int)1234);
    pi("c2", (long)(char)(short)(int)-1234);
    pi("c3", (long)(unsigned char)(unsigned short)-2);
    pi("c4", (long)(int)(char)200);
    pi("c5", (long)(unsigned)(char)-3);
    pi("c6", (long)(int)(unsigned char)-3);

    /* signed/unsigned flips */
    pi("s1", (long)(unsigned)-1);
    pi("s2", (long)(int)(unsigned)4294967295u);
    pi("s3", (long)(unsigned long)(int)-1);
    pi("s4", (long)(long)(unsigned)-2);
    pi("s5", (long)(unsigned)(long)-2);
    pi("s6", (long)(long)(unsigned long)18446744073709551615UL);

    /* narrowing from long */
    pi("n1", (long)(int)4294967297L);
    pi("n2", (long)(short)131073L);
    pi("n3", (long)(char)257L);
    pi("n4", (long)(unsigned)18446744073709551615UL);
    pi("n5", (long)(unsigned char)(unsigned short)(unsigned)0x12345u);

    /* cast in arithmetic changes semantics */
    pi("a1", (long)(-1 / 2u));
    pi("a2", (long)((unsigned char)200 + (unsigned char)100));
    pi("a3", (long)((char)100 + (char)100));

    /* pointer casts: round trip through unsigned long */
    long arr[4];
    long *p = &arr[2];
    unsigned long addr = (unsigned long)p;
    long *q = (long *)addr;
    pi("rt", (long)(p == q));
    p = q + 1;
    pi("rt_inc", (long)(p == &arr[3]));

    /* pointer to narrower int and back (value changes, ptr round-trip) */
    char *cp = (char *)&arr[0];
    unsigned long cbits = (unsigned long)cp;
    pi("align8", (long)((cbits & 7UL) == 0)); /* long array is 8-aligned */
    char *cp2 = (char *)(long)cp;
    pi("rt_char", (long)(cp2 == cp));

    /* null pointer casts */
    pi("np1", (long)((void *)0 == (char *)0));
    pi("np2", (long)(0L == (long)(void *)0));
    pu("cast0", (unsigned long)(void *)0);
    return 0;
}
