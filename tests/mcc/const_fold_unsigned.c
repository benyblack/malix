/* constant folding of unsigned expressions in static initializers must
 * agree with the same arithmetic at run time */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static const unsigned fold_div = (unsigned)-1 / 3u;
static const unsigned fold_lit = 0xffffffffu / 3u;
static const unsigned fold_sh = (unsigned)-2 >> 1u;
static const unsigned fold_mod = (unsigned)-1 % 10u;

int main(void) {
    unsigned runtime = (unsigned)-1 / 3u;
    pi("fold_div", (long)fold_div);      /* 1431655765 */
    pi("fold_lit", (long)fold_lit);
    pi("fold_sh", (long)fold_sh);
    pi("fold_mod", (long)fold_mod);
    pi("runtime", (long)runtime);
    return 0;
}
