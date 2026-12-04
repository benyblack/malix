/* compound assignment operators on globals and statics */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int g_i = 100;
long g_l = 5000000000L;
unsigned g_u = 4000000000u;
char g_c = 60;
static int s_i = 7;

static int counter;

static int bump(void) {
    counter += 3;
    return counter;
}

int main(void) {
    g_i += 23;
    pi("gi", g_i);
    g_i -= 123;
    pi("gi2", g_i);
    g_i *= -2;
    pi("gi3", g_i);
    g_i /= 7;
    pi("gi4", g_i);
    g_i %= 13;
    pi("gi5", g_i);
    g_i <<= 4;
    pi("gi6", g_i);
    g_i >>= 2;
    pi("gi7", g_i);
    g_i &= 0x5A;
    pi("gi8", g_i);
    g_i |= 0xA5;
    pi("gi9", g_i);
    g_i ^= 0xFF;
    pi("gi10", g_i);

    g_l += g_l;
    pi("gl", g_l);
    g_l >>= 32;
    pi("gl2", g_l);

    g_u += 1000000000u;              /* wraps */
    pi("gu", (long)g_u);
    g_u /= 3u;
    pi("gu2", (long)g_u);

    g_c += 100;                      /* wraps */
    pi("gc", (long)g_c);

    s_i <<= 3;
    pi("si", s_i);
    pi("bump1", bump());
    pi("bump2", bump());
    pi("bump3", bump());
    pi("cnt", counter);
    counter *= counter;
    pi("cnt2", counter);
    return 0;
}
