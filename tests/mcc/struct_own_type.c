/* A struct or a union stands as a value of its own type alone: each of these
 * is C and compiles.  The uses that are not C, a struct where a pointer or
 * an int is looked for, one of another type assigned, returned or given to
 * a parameter, are in the list of what the compiler must refuse, in
 * scripts/test_mcc_native.py */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct Pair {
    int a;
    int b;
};

/* the same members, and another type */
struct Pair2 {
    int a;
    int b;
};

struct Wrap {
    struct Pair p;
    struct Pair *q;
};

union Choice {
    int i;
    char c[4];
};

static struct Pair make(int a, int b) {
    struct Pair p;
    p.a = a;
    p.b = b;
    return p;
}

static struct Pair add(struct Pair x, struct Pair y) {
    return make(x.a + y.a, x.b + y.b);
}

static long sum(struct Pair p) {
    return p.a + p.b;
}

static long first_only(int n, ...) {
    return n;
}

static struct Pair pick(int c, struct Pair x, struct Pair y) {
    return c ? x : y;
}

static long through(struct Pair *p) {
    return p->a * 10 + p->b;
}

int main(void) {
    struct Pair p = make(1, 2);
    struct Pair q = p;
    struct Pair r = add(p, q);
    pi("s1", sum(r));
    pi("s2", through(&r));
    pi("s3", first_only(7, p, r, 9));
    pi("s4", sum(pick(1, p, r)));
    pi("s5", sum(pick(0, p, r)));

    struct Wrap w;
    w.p = p;
    w.q = &r;
    w.p = *w.q;
    pi("w1", w.p.a);
    w.q = &(struct Pair){5, 6};
    pi("w2", through(w.q));
    (void)p;
    (void)w;

    void *v = &r;
    struct Pair *back = v;
    pi("v1", back->b);

    union Choice u1, u2;
    u1.i = 0x41424344;
    u2 = u1;
    pi("u1", u2.c[0]);

    /* another type with the same members: member by member alone */
    struct Pair2 t = {7, 8};
    struct Pair p3 = {0, 0};
    p3.a = t.a;
    p3.b = t.b;
    pi("t1", sum(p3));

    struct Pair p4 = (struct Pair){9, 10};
    pi("c1", sum(p4));
    p4 = (struct Pair){11, 12};
    pi("c2", p4.a * 100 + p4.b);
    return 0;
}
