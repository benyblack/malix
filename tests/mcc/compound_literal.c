/* compound literals: an unnamed object built in place -- as an argument,
 * through a pointer, as an initializer, scalar and with designators */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct point { int x; int y; };

static int sum(struct point p) { return p.x + p.y; }
static int take_ptr(struct point *p) { return p->x * 10 + p->y; }
static int first_of(struct point *p, int n) {
    int t = 0;
    for (int i = 0; i < n; i++) {
        t += p[i].x;
    }
    return t;
}

int main(void) {
    pi("sum", sum((struct point){ 3, 4 }));                       /* 7 */
    pi("zeroed", sum((struct point){ 0 }));                       /* 0 */
    pi("designated", sum((struct point){ .y = 2 }));              /* 2 */
    struct point *q = &(struct point){ 5, 6 };
    pi("ptr", q->x + q->y);                                       /* 11 */
    q->x = 50;
    pi("ptr_written", q->x + q->y);                               /* 56 */
    pi("take_ptr", take_ptr(&(struct point){ 2, 3 }));            /* 23 */
    struct point m = (struct point){ 7, 8 };
    pi("init", m.x * 10 + m.y);                                   /* 78 */
    int *n = &(int){ 9 };
    pi("scalar", *n);                                             /* 9 */
    *n = 10;
    pi("scalar_written", *n);                                     /* 10 */
    struct point corners[2] = { { 0, 0 }, { 4, 5 } };
    pi("plain_array", first_of(corners, 2));                      /* 4 */
    pi("sum2", sum((struct point){ 1, 1 }) + sum((struct point){ 2, 2 })); /* 6 */
    return 0;
}
