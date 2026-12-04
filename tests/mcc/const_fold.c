/* compile-time constant evaluation: array sizes, case labels, statics */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

/* constant expressions in enum values */
enum Sizes {
    S_CHAR = sizeof(char),
    S_INT = sizeof(int),
    S_LONG = sizeof(long),
    S_SUM = S_CHAR + S_INT + S_LONG,
    S_SHIFT = 1 << 4,
    S_DIV = 1000 / 7,
    S_MOD = 1000 % 7,
    S_COND = 2 > 1 ? 30 : 40,
    S_NEG = -S_DIV,
    S_CMP = (S_LONG > S_INT) * 5,
};

/* array sizes from constant expressions */
static int table[(2 + 3) * 2];             /* 10 */
static char buf[sizeof(int) * 4];          /* 16 */
static long scaled[1 << 3];                /* 8 */

/* static initializers with arithmetic on constants */
static const int folded1 = 2 * 3 + 4 * 5;
static const long folded2 = 1L << 40;
static const int folded3 = 100 / 7 % 10;
static const long folded5 = 0x10 + 010 + 10;
static const char folded6 = 'a' + 2;

/* case labels computed from constants */
#define BASE 10
#define OFFSET (BASE * 2)

int main(void) {
    pi("e1", S_CHAR);
    pi("e2", S_INT);
    pi("e3", S_LONG);
    pi("e4", S_SUM);
    pi("e5", S_SHIFT);
    pi("e6", S_DIV);
    pi("e7", S_MOD);
    pi("e8", S_COND);
    pi("e9", S_NEG);
    pi("e10", S_CMP);

    pi("t", (long)sizeof(table));
    pi("b", (long)sizeof(buf));
    pi("s", (long)sizeof(scaled));

    pi("f1", folded1);
    pi("f2", folded2);
    pi("f3", folded3);
    pi("f5", folded5);
    pi("f6", folded6);

    /* switch on computed value with computed case labels */
    int x = 15;
    switch (x) {
    case BASE:
        pi("sw", 1);
        break;
    case BASE + 5:
        pi("sw", 2);
        break;
    case OFFSET:
        pi("sw", 3);
        break;
    default:
        pi("sw", 0);
        break;
    }
    switch (x - 20) {
    case -BASE - 5:
        pi("swn", 1);
        break;
    default:
        pi("swn", 0);
        break;
    }

    /* constant folding in ordinary expressions is invisible except via
     * very large intermediates that only fit unsigned long */
    unsigned long ul = (1UL << 63) / 3UL;
    printf("ul=%lu\n", ul);
    pi("mix", (long)(1 + 2 * 3 - 4 / 2 + 6 % 4));
    pi("mix2", (long)((1 << 20) - (1 << 10)));
    pi("end", 0);
    return 0;
}
