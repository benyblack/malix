/* function-like macros: 1..10 params, argument order, nested calls */
#include <ulibc.h>

#define SQ(x) ((x) * (x))
#define CUBE(x) ((x) * (x) * (x))
#define ADD2(a, b) ((a) + (b))
#define ADD3(a, b, c) ((a) + (b) + (c))
#define AVG4(a, b, c, d) (((a) + (b) + (c) + (d)) / 4)
#define SUM5(a, b, c, d, e) ((a) + (b) + (c) + (d) + (e))
#define CAT6(a, b, c, d, e, f) ((a) + (b) + (c) + (d) + (e) + (f))
#define MUL(a, b) ((a) * (b))
#define SUB(a, b) ((a) - (b))
#define ORDER8(a, b, c, d, e, f, g, h) \
    ((a) * 10000000L + (b) * 1000000L + (c) * 100000L + (d) * 10000L \
     + (e) * 1000L + (f) * 100L + (g) * 10L + (h))
#define ORDER9(a, b, c, d, e, f, g, h, i) \
    (ORDER8(a, b, c, d, e, f, g, h) * 10L + (i))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define ABS(x) ((x) < 0 ? -(x) : (x))

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int ncalls;

static int bump(void) {
    ncalls++;
    return ncalls;
}

int main(void) {
    pi("sq", SQ(5));
    pi("sqn", SQ(-5));
    pi("cube", CUBE(3));
    pi("cube2", CUBE(1 + 2));
    pi("add2", ADD2(3, 4));
    pi("add3", ADD3(1, 2, 3));
    pi("avg4", AVG4(2, 4, 6, 8));
    pi("sum5", SUM5(1, 2, 3, 4, 5));
    pi("cat6", CAT6(1, 2, 3, 4, 5, 6));
    /* argument order must be respected: distinct values per position */
    pi("sub", SUB(10, 3));
    pi("sub2", SUB(3, 10));
    pi("div", SUB(1, 4) == -3);
    pi("o8", ORDER8(1, 2, 3, 4, 5, 6, 7, 8));
    pi("o9", ORDER9(1, 2, 3, 4, 5, 6, 7, 8, 9));
    pi("o9b", ORDER9(9, 8, 7, 6, 5, 4, 3, 2, 1));
    pi("max", MAX(3, 7));
    pi("max2", MAX(9, 2));
    pi("min", MIN(-1, -9));
    pi("abs", ABS(-42));
    pi("abs2", ABS(42));

    /* arguments containing commas inside parentheses */
    int comma_side = 0;
    pi("paren", ADD2((comma_side += 1, 2), 3)); /* comma operator inside arg */
    pi("paren_side", comma_side);
    pi("paren2", ADD2(SQ(1 + 1), CUBE(2)));
    pi("call", ADD2(strlen("aaa"), strlen("bb")));
    pi("nested", ADD2(ADD2(1, 2), ADD2(3, 4)));
    pi("nested2", MUL(SUB(10, 4), ADD2(2, 3)));
    pi("deep", SQ(SQ(SQ(2))));
    pi("maxof", MAX(ADD2(1, 1), SUB(5, 2)));

    /* macro arguments used twice (parameter re-evaluated) */
    pi("twice", ADD2(bump(), bump()));
    pi("calls", ncalls);

    /* macros in conditions and loops */
    int i;
    int total = 0;
    for (i = 0; i < 10; i++) {
        if (SQ(i) > 20)
            total += SQ(i);
    }
    pi("loop", total);
    pi("cond", MAX(SQ(2), CUBE(2)));
    pi("end", ADD2(0, 0));
    return 0;
}
