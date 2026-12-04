/* unary '+': its operand is evaluated exactly once */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int ncalls;

static int side_effect(void) {
    ncalls++;
    return 10;
}

int main(void) {
    pi("lit", +5);                   /* 5 */
    int a = 3;
    pi("var", +a);                   /* 3 */
    pi("expr", +7 + +2);             /* 9 */
    pi("calls", +side_effect());     /* gcc: ncalls == 1 */
    pi("ncalls", ncalls);
    return 0;
}
