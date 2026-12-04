/* unions: overlapping storage, inside structs, sizeof, initialization */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

union Val {
    int i;
    unsigned char bytes[4];
    long l;
    char *str;
};

struct Tagged {
    int tag;
    union Val v;
};

static union Val g_uv = {42};

int main(void) {
    union Val v;
    v.i = 0x01020304;
    pi("b0", v.bytes[0]);
    pi("b1", v.bytes[1]);
    pi("b2", v.bytes[2]);
    pi("b3", v.bytes[3]);

    v.l = 0;
    v.bytes[0] = 0xFF;
    v.bytes[3] = 0x11;
    pi("mix", (long)v.bytes[0] + v.bytes[3] * 256);

    /* overwrite through the long view, read via bytes */
    v.l = -1L;
    pi("allff", (long)v.bytes[2]);

    /* string pointer view */
    v.str = "union";
    printf("str=%s\n", v.str);
    pi("slen", (long)strlen(v.str));

    /* tagged union */
    struct Tagged t;
    t.tag = 1;
    t.v.i = 1234;
    pi("t1", t.v.i);
    t.tag = 2;
    t.v.l = 123456789012L;
    pi("t2", t.v.l);
    pi("t3", (long)(t.v.i == 1234)); /* low half of the long */

    /* sizeof union = max member size */
    pi("sz1", (long)sizeof(union Val));
    pi("sz2", (long)sizeof(struct Tagged));
    pi("sz3", (long)sizeof(union Val) >= (long)sizeof(long));

    /* global initialized union */
    pi("g", g_uv.i);
    g_uv.l = 7L;
    pi("g2", (long)g_uv.l);

    /* array of unions */
    union Val arr[3];
    int k;
    for (k = 0; k < 3; k++) {
        arr[k].i = k * 100;
    }
    pi("a", arr[0].i + arr[1].i + arr[2].i);
    pi("szarr", (long)sizeof(arr));

    /* local initialized union */
    union Val lv = {77};
    pi("lv", lv.i);
    lv.str = "local";
    printf("lv=%s\n", lv.str);
    return 0;
}
