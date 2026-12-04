/* aggregate initializers with fewer braces than the type nests (C11
 * 6.7.9p11): members are filled in order */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct In {
    int a;
    int b;
};

struct Mid {
    struct In in;
    long l;
};

static struct Mid g_flat = {1, 2, 3};

int main(void) {
    struct Mid m = {1, 2, 3};
    pi("m", m.in.a * 100 + m.in.b * 10 + (int)m.l);
    pi("g", g_flat.in.a * 100 + g_flat.in.b * 10 + (int)g_flat.l);
    return 0;
}
