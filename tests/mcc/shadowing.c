/* name shadowing across nested blocks, parameters and globals */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int g = 1000;

static int shadow_param(int x) {
    int r = x;
    {
        int x2 = x * 2;              /* no shadowing needed */
        r += x2;
        {
            int x3 = x * 3;
            r += x3;
        }
    }
    return r;
}

static int shadow_global(void) {
    int g = 5;                       /* shadows the global */
    g += 1;
    return g;
}

static int read_global(void) {
    return g;
}

int main(void) {
    pi("p", shadow_param(7));
    pi("sg", shadow_global());
    pi("g1", g);
    pi("g2", read_global());

    int x = 1;
    pi("x0", x);
    {
        int x = 2;
        pi("x1", x);
        {
            int x = 3;
            pi("x2", x);
            {
                x = 4;               /* assigns innermost */
                pi("x3", x);
            }
            pi("x2b", x);
        }
        pi("x1b", x);
    }
    pi("x0b", x);

    /* for-loop scoped variable shadows outer */
    int i = 99;
    int sum = 0;
    for (int i = 0; i < 5; i++) {
        sum += i;
    }
    pi("sum", sum);
    pi("i", i);                      /* still 99 */

    /* shadowing by parameter then by local */
    int value = 42;
    {
        int value = 7;
        pi("v1", value);
        {
            value += 1;
            pi("v2", value);
        }
    }
    pi("v3", value);

    /* same name in sequential sibling blocks */
    {
        int t = 1;
        pi("t1", t);
    }
    {
        int t = 2;
        pi("t2", t);
    }
    pi("g3", g);
    g = g + shadow_global() * 100;
    pi("g4", g);
    return 0;
}
