/* struct initializers: globals, statics, locals, nested, partial */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct Inner {
    int a;
    int b;
};

struct Mid {
    struct Inner in;
    long l;
    char c;
};

struct Big {
    int arr[5];
    struct Mid mid;
    char name[6];
};

static struct Inner g_inner = {10, 20};
static struct Mid g_mid = {{1, 2}, 30L, 'x'};
static struct Big g_big = {
    {1, 2, 3, 4, 5},
    {{6, 7}, 8L, 'y'},
    "hello",
};
static struct Inner g_partial = {.a = 99};
static struct Point {
    int x, y;
} g_pts[2] = {{1, 2}, {3, 4}};

int main(void) {
    pi("gi", g_inner.a + g_inner.b);
    pi("gm", g_mid.in.a + g_mid.in.b + (int)g_mid.l + g_mid.c);
    pi("gb1", g_big.arr[4]);
    pi("gb2", g_big.mid.in.b);
    pi("gb3", g_big.mid.l);
    pi("gb4", g_big.mid.c);
    printf("gb5=%s\n", g_big.name);
    pi("gp", g_partial.a + g_partial.b);   /* .b zero-initialized */
    pi("gpts", g_pts[0].y * 10 + g_pts[1].x);

    /* locals with full and partial initializers */
    struct Mid m1 = {{7, 8}, 9L, 'z'};
    pi("m1", m1.in.a * 100 + m1.in.b * 10 + (int)m1.l + m1.c);
    struct Mid m2 = {m1.in};
    pi("m2", m2.in.a * 10 + m2.in.b);
    pi("m2b", (long)m2.l + m2.c);
    struct Inner i2 = {.b = 5};
    pi("i2", i2.a * 10 + i2.b);
    struct Inner i3 = {5};
    pi("i3", i3.a * 10 + i3.b);
    struct Big b1 = {{9, 8}};
    pi("b1", b1.arr[0] * 10 + b1.arr[1]);
    pi("b1b", b1.arr[2] + b1.mid.in.a + (int)b1.mid.l + b1.mid.c);

    /* local with nested braces */
    struct Mid m3 = {{1, 2}, 3, 'w'};
    pi("m3", m3.in.a * 1000 + m3.in.b * 100 + (int)m3.l * 10 + m3.c);

    /* reset semantics: re-initialized on each call site iteration */
    int sum = 0;
    int k;
    for (k = 0; k < 3; k++) {
        struct Inner fresh = {k, k * 2};
        sum += fresh.a + fresh.b;
    }
    pi("fresh", sum);

    /* struct with single scalar member */
    struct One {
        long v;
    };
    struct One o1 = {42};
    struct One o2 = o1;
    o2.v++;
    pi("o1", o1.v);
    pi("o2", o2.v);
    return 0;
}
