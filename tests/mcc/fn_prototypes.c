/* old-style () declarations vs (void) definitions and call-site checks */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

/* empty parens declaration: unspecified parameters (K&R style) */
static long empty_parens();

/* definition with (void) */
static long empty_parens(void) {
    return 42;
}

/* declared () then called before its definition appears */
static int late_defined();

/* () declarations coexisting with real prototypes */
static int real_proto(int x);

static int late_defined(void) {
    return real_proto(7);
}

static int real_proto(int x) {
    return x * x;
}

/* mixed declarations across helpers */
static int fwd1(void);

static int fwd2(void) {
    return fwd1() + 1;
}

static int fwd1(void) {
    return 10;
}

/* main-style: int main(void) used everywhere else in this corpus */

int main(void) {
    pi("ep", empty_parens());
    pi("ld", late_defined());
    pi("rp", real_proto(9));
    pi("fw", fwd2());
    pi("fw2", fwd1());
    /* calling through ()-declared name still works with args? no - check
     * only the no-arg use, which is the well-defined part */
    pi("again", empty_parens());
    return 0;
}
