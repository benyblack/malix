/* logical operators: short circuit evaluation with side effects */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int ncalls;

static int t_hit(void) {
    ncalls++;
    return 1;
}

static int f_hit(void) {
    ncalls++;
    return 0;
}

int main(void) {
    pi("and1", 1 && 1);
    pi("and0", 1 && 0);
    pi("and00", 0 && 0);
    pi("or1", 1 || 0);
    pi("or0", 0 || 0);
    pi("or11", 1 || 1);
    pi("not1", !5);
    pi("not0", !0);
    pi("notneg", !-5);
    pi("mix1", 1 && 2);
    pi("mix2", 5 || 0);

    /* short circuit: right side must not run */
    ncalls = 0;
    pi("sc1", f_hit() && t_hit());
    pi("sc1c", ncalls);
    ncalls = 0;
    pi("sc2", t_hit() || f_hit());
    pi("sc2c", ncalls);
    ncalls = 0;
    pi("sc3", t_hit() && f_hit());
    pi("sc3c", ncalls);
    ncalls = 0;
    pi("sc4", f_hit() || t_hit());
    pi("sc4c", ncalls);
    ncalls = 0;
    pi("sc5", f_hit() && f_hit() && t_hit());
    pi("sc5c", ncalls);
    ncalls = 0;
    pi("sc6", t_hit() || t_hit() || f_hit());
    pi("sc6c", ncalls);

    /* results are 0/1 */
    pi("res1", (long)(7 && 9));
    pi("res2", (long)(7 || 9));

    /* precedence: && binds tighter than || */
    pi("prec1", (long)(1 || (0 && 0)));        /* 1 || (0&&0) = 1 */
    pi("prec2", (long)((1 || 0) && 0));        /* both agree here */
    int a = 0, b = 1, c = 0;
    pi("prec3", (long)(a || (b && c)));        /* a || (b&&c) = 0 */
    pi("prec4", (long)(((!a) && (!c)) || b));  /* ((!a)&&(!c))||b = 1 */
    /* with comparisons */
    int i = 5;
    pi("cmp1", (long)(i > 1 && i < 10));
    pi("cmp2", (long)(i < 1 || i > 10));
    pi("cmp3", (long)(i == 5 && i != 6));
    /* chained conditions in loops */
    int n, hits = 0;
    for (n = 0; n < 20; n++) {
        if ((n % 3 == 0) && (n % 5 == 0)) {
            hits += 100;
        } else if ((n % 3 == 0) || (n % 5 == 0)) {
            hits += 1;
        }
    }
    pi("fizz", hits);
    /* ! combined with side effects */
    ncalls = 0;
    pi("neg1", !t_hit());
    pi("negc", ncalls);
    ncalls = 0;
    pi("neg2", !f_hit());
    pi("neg2c", ncalls);
    return 0;
}
