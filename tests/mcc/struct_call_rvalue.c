/* a call returning a struct used as an rvalue: in an initializer, on the
 * right of an assignment, behind a pointer dereference, as an argument */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct P {
    int x;
    int y;
};

static struct P make_point(int x, int y) {
    struct P p;
    p.x = x;
    p.y = y;
    return p;
}

static int sum(struct P p) {
    return p.x + p.y;
}

int main(void) {
    struct P arg = make_point(1, 2);
    pi("init", sum(arg));
    return 0;
}
