/* argument passing of narrow/unsigned types; void returns; call results */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void vsum(int a, int b, int *out) {
    *out = a + b;
}

static void nothing(void) {
    pi("nothing", 1);
}

static char char_id(char c) {
    return c;
}

static unsigned char uchar_id(unsigned char c) {
    return c;
}

static short short_id(short s) {
    return s;
}

static unsigned uint_id(unsigned u) {
    return u;
}

static long long_id(long l) {
    return l;
}

static unsigned long ulong_id(unsigned long u) {
    return u;
}

static void *ptr_id(void *p) {
    return p;
}

static int int_from_long(long l) {
    return (int)l;
}

static long long_from_char(char c) {
    return c;
}

int main(void) {
    int out = 0;
    vsum(20, 22, &out);
    pi("vsum", out);
    nothing();

    pi("ch", char_id('Q'));
    pi("chneg", char_id(-5));
    pi("uch", uchar_id(200));
    pi("uch2", uchar_id(-1));
    pi("sh", short_id(-300));
    pi("sh2", short_id(30000));
    pi("ui", uint_id(4000000000u));
    pi("l", long_id(-1234567890123L));
    pi("ul", ulong_id(18446744073709551615UL));

    int arr[3] = {1, 2, 3};
    void *p = ptr_id(&arr[1]);
    int *ip = (int *)p;
    pi("ptr", (long)(*ip == 2));

    pi("i2l", int_from_long(-2147483648L));
    pi("i2l2", int_from_long(4294967297L));
    pi("c2l", long_from_char('\xff'));
    pi("c2l2", long_from_char('\x7f'));

    /* call results feeding further narrow conversions */
    char c = char_id(100) + char_id(100);
    pi("cc", (long)c);
    unsigned short us = (unsigned short)(short_id(30000) * 3);
    pi("us", (long)us);
    pi("nested", uint_id(uint_id(uint_id(7)) - 10));
    return 0;
}
