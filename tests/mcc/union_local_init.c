/* a local (automatic) union with an initializer */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

union V {
    int i;
    long l;
};

static union V gv = {77};

int main(void) {
    union V lv = {77};
    pi("local", lv.i);               /* 77 */
    pi("global", gv.i);              /* both 77 */
    lv.i = 42;
    pi("after_write", lv.i);         /* both 42 */
    return 0;
}
