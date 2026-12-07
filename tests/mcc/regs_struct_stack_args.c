/* a struct past the eighth argument goes on the stack as its bytes, among
 * scalars and other structs, with calls in the arguments or not */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct pt {
    int x, y;
};

struct big {
    long a, b, c, d;
    char tag[7];
};

static long id(long v) {
    return v + 1;
}

/* the ninth: on the stack alone */
static long take9(int a, int b, int c, int d, int e, int f, int g, int h, struct pt p) {
    p.x += 100;
    p.y -= 1; /* the callee's own copy */
    return a + b + c + d + e + f + g + h + p.x * 1000 + p.y;
}

/* the ninth and the tenth, a scalar after them */
static long take11(long a, long b, long c, long d, long e, long f, long g, long h,
                   struct big s, struct pt p, long k) {
    s.a = 0;
    s.tag[0] = 'j';
    p = s.b == 2 ? (struct pt){7, 8} : p;
    return a + b + c + d + e + f + g + h + s.a + s.b + s.c + s.d + strlen(s.tag) +
           p.x + p.y + k;
}

/* a struct between two scalars on the stack */
static long mix10(long a, long b, long c, long d, long e, long f, long g, long h, long i,
                  struct pt p, long k, long l) {
    return a + b * 2 + c + d + e + f + g + h + i * 3 + p.x * 4 + p.y * 5 + k * 6 + l * 7;
}

int main(void) {
    struct pt p = {3, 4};
    pi("t9", take9(1, 2, 3, 4, 5, 6, 7, 8, p));
    pi("px", p.x * 10 + p.y); /* the caller's is as it was */

    struct big s = {1, 2, 3, 4, "hello"};
    pi("t11", take11(1, 2, 3, 4, 5, 6, 7, 8, s, p, 9));
    pi("sa", s.a * 10 + s.tag[0]);
    pi("mix", mix10(1, 2, 3, 4, 5, 6, 7, 8, 9, p, 10, 11));

    /* calls in the arguments: the others wait on the stack for them */
    pi("t9c", take9(1, 2, 3, id(39), 5, 6, 7, 8, p));
    pi("t9c2", take9(1, 2, 3, 4, 5, 6, 7, 8, (struct pt){id(4), id(4)}));
    pi("t11c", take11(1, 2, id(2), 4, 5, 6, 7, 8, s, p, id(8)));
    pi("mixc", mix10(1, id(1), 3, 4, 5, 6, 7, 8, 9, p, 10, id(10)));

    struct pt q = p;
    q.x = 7;
    pi("t9q", take9(id(0), 2, 3, 4, 5, 6, 7, 8, q));
    pi("q", q.x * 10 + q.y);

    /* the struct's value itself made by a call */
    struct pt mk(int x, int y);
    pi("t9m", take9(1, 2, 3, 4, 5, 6, 7, 8, mk(5, 6)));
    pi("t11m", take11(1, 2, 3, 4, 5, 6, 7, 8, s, mk(1, 2), id(2) - 1));

    /* a struct through a pointer to a function, nine arguments */
    long (*fp)(int, int, int, int, int, int, int, int, struct pt) = take9;
    pi("fp", fp(1, 2, 3, 4, 5, 6, 7, 8, mk(0, 1)));
    return 0;
}

struct pt mk(int x, int y) {
    struct pt r;
    r.x = x * 2;
    r.y = y * 3;
    return r;
}
