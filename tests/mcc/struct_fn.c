/* structs passed by value (small, medium, huge) and built through
 * out-pointers; struct-returning calls as rvalues are covered by
 * struct_call_rvalue.c */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct Small {
    int a;
    int b;
};

struct Med {
    long l1;
    long l2;
    long l3;
};

struct Huge {
    char data[64];
    int tail;
};

static long small_sum(struct Small s) {
    return s.a + s.b;
}

static long small_cross(struct Small a, struct Small b) {
    return a.a * b.a + a.b * b.b;
}

static void small_fill(struct Small *out, int a, int b) {
    out->a = a;
    out->b = b;
}

static void small_add(struct Small *out, struct Small a, struct Small b) {
    out->a = a.a + b.a;
    out->b = a.b + b.b;
}

static long med_sum(struct Med m) {
    return m.l1 + m.l2 + m.l3;
}

static void med_scale(struct Med *out, struct Med m, long k) {
    out->l1 = m.l1 * k;
    out->l2 = m.l2 * k;
    out->l3 = m.l3 * k;
}

static long huge_sum(struct Huge h) {
    long s = 0;
    int i;
    for (i = 0; i < 64; i++) {
        s += h.data[i];
    }
    return s * h.tail;
}

static void huge_fill(struct Huge *out, char base, int tail) {
    int i;
    for (i = 0; i < 64; i++) {
        out->data[i] = (char)(base + i);
    }
    out->tail = tail;
}

int main(void) {
    struct Small s;
    small_fill(&s, 3, 4);
    pi("mk", s.a * 10 + s.b);
    pi("sum", small_sum(s));
    struct Small t;
    small_fill(&t, -3, 10);
    pi("cross", small_cross(s, t));
    struct Small u;
    small_add(&u, s, t);
    pi("add", u.a * 10 + u.b);
    pi("add2", small_sum(u));

    struct Med m;
    m.l1 = 1000000000L;
    m.l2 = -2000000000L;
    m.l3 = 3000000000L;
    pi("med", med_sum(m));
    struct Med m2;
    med_scale(&m2, m, -3L);
    pi("med2", med_sum(m2));
    pi("med3", (long)(m2.l1 == -3000000000L));

    struct Huge h;
    huge_fill(&h, 1, 2);
    pi("huge", huge_sum(h));
    struct Huge h2;
    huge_fill(&h2, -100, 1);
    pi("huge2", huge_sum(h2));

    /* fresh locals passed straight to the helper */
    pi("expr", small_sum(s) + small_sum(t));
    struct Small v;
    small_add(&v, s, t);
    pi("chain", small_sum(v));
    return 0;
}
