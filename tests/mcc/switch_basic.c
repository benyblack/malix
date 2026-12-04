/* switch basics: dispatch, default in various positions, no match */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int pick(int x) {
    int r = -1;
    switch (x) {
    case 1:
        r = 10;
        break;
    case 2:
        r = 20;
        break;
    case 3:
        r = 30;
        break;
    default:
        r = 99;
        break;
    }
    return r;
}

static int nodefault(int x) {
    int r = 7;
    switch (x) {
    case 1:
        r = 11;
        break;
    case 5:
        r = 55;
        break;
    }
    return r;
}

static int default_last(int x) {
    switch (x) {
    case 0:
        return 100;
    case 1:
        return 101;
    default:
        return 199;
    }
}

int main(void) {
    pi("p1", pick(1));
    pi("p2", pick(2));
    pi("p3", pick(3));
    pi("p4", pick(4));               /* default */
    pi("p5", pick(-7));              /* default */
    pi("p6", pick(1000000));         /* default */

    pi("n1", nodefault(1));
    pi("n5", nodefault(5));
    pi("n2", nodefault(2));          /* no match: r stays 7 */

    pi("d0", default_last(0));
    pi("d1", default_last(1));
    pi("d9", default_last(9));

    /* switch on expression, not just variable */
    int x = 4;
    switch (x * 2 - 5) {
    case 1:
        pi("e1", 1);
        break;
    case 3:
        pi("e3", 3);
        break;
    default:
        pi("e9", 9);
        break;
    }

    /* values chosen in a loop */
    for (x = 0; x < 6; x++) {
        switch (x) {
        case 0:
        case 2:
        case 4:
            pi("even", x);
            break;
        case 5:
            pi("five", x);
            break;
        default:
            pi("odd", x);
            break;
        }
    }
    return 0;
}
