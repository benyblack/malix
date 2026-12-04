/* switch fallthrough: empty cases, accumulated state, no break */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int flags(int x) {
    int f = 0;
    switch (x) {
    case 1:
        f += 1;
        /* fall through */
    case 2:
        f += 2;
        /* fall through */
    case 4:
        f += 4;
        break;
    case 8:
        f += 8;
        /* fall through */
    default:
        f += 64;
        break;
    }
    return f;
}

int main(void) {
    pi("f1", flags(1));
    pi("f2", flags(2));
    pi("f4", flags(4));
    pi("f8", flags(8));
    pi("f3", flags(3));              /* default only */
    pi("f0", flags(0));

    /* switch with empty body and empty cases */
    switch (5) {
    case 5:
    case 6:
    case 7:
        break;
    default:
        break;
    }
    pi("empty_ok", 1);

    /* entirely empty switch */
    switch (3) {
    }
    pi("empty2", 2);

    /* only default */
    int r = 0;
    switch (42) {
    default:
        r = 1;
    }
    pi("defonly", r);

    /* fallthrough chain builds a bitmask */
    int level = 2;
    int mask = 0;
    switch (level) {
    case 3:
        mask |= 4;
        /* fall through */
    case 2:
        mask |= 2;
        /* fall through */
    case 1:
        mask |= 1;
    }
    pi("mask", mask);

    /* fallthrough across default in the middle */
    int hit = 0;
    switch (9) {
    case 1:
        hit += 1;
        break;
    default:
        hit += 2;
        /* fall through */
    case 2:
        hit += 4;
        break;
    case 3:
        hit += 8;
        break;
    }
    pi("mid_default", hit);

    /* case labels in loop: verify all dispatch */
    int i;
    for (i = 0; i <= 4; i++) {
        switch (i) {
        case 0:
            pi("z", 0);
            break;
        case 1:
        case 2:
            pi("low", i);
            break;
        case 3:
        case 4:
            pi("high", i);
            break;
        }
    }
    return 0;
}
