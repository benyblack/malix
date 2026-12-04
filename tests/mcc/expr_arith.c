/* basic integer arithmetic, precedence, unary operators, truncating div */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    pi("add", 2 + 3);
    pi("sub", 10 - 4);
    pi("mul", 6 * 7);
    pi("div", 17 / 5);
    pi("mod", 17 % 5);
    pi("negdiv", -17 / 5);        /* truncation toward zero */
    pi("negmod", -17 % 5);
    pi("posdivneg", 17 / -5);
    pi("posmodneg", 17 % -5);
    pi("unary", -(-5));
    pi("prec1", 2 + 3 * 4);
    pi("prec2", (2 + 3) * 4);
    pi("prec3", 20 - 6 - 3);      /* left assoc */
    pi("prec4", 100 / 5 / 2);
    pi("prec5", 100 / 5 * 2);
    pi("prec6", 7 % 3 * 4 + 2);
    pi("prec7", -2 * -3);
    int a = 5;
    pi("var", a * a - a);
    pi("mixv", a + 2 * a - 1);
    pi("bigmul", 1000 * 1000);
    pi("divone", a / 1);
    pi("modself", a % a);
    pi("zero", 0 * 12345);
    pi("nest", ((1 + 2) * (3 + 4)) - (5 - 2));
    pi("chain", 1 + 2 + 3 + 4 + 5 + 6 + 7 + 8 + 9 + 10);
    return 0;
}
