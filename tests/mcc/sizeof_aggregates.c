/* sizeof on every aggregate shape and sizeof-expression semantics */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct Small {
    char c;
    int i;
};

struct Nest {
    struct Small s;
    long l;
};

struct WithArr {
    int a[7];
    char b[3];
};

union U {
    char c[9];
    long l;
};

static int g_arr[13];
static struct Small g_st[5];
static char *g_ptrs[6];

int main(void) {
    pi("c", (long)sizeof(char));
    pi("s", (long)sizeof(short));
    pi("i", (long)sizeof(int));
    pi("l", (long)sizeof(long));
    pi("u", (long)sizeof(unsigned));
    pi("ul", (long)sizeof(unsigned long));
    pi("p", (long)sizeof(void *));
    pi("st", (long)sizeof(struct Small));
    pi("nst", (long)sizeof(struct Nest));
    pi("wa", (long)sizeof(struct WithArr));
    pi("un", (long)sizeof(union U));

    int a[7];
    pi("a", (long)sizeof(a));
    pi("a0", (long)sizeof(a[0]));
    pi("arow", (long)sizeof(&a[0]));
    int m[3][5];
    pi("m", (long)sizeof(m));
    pi("mr", (long)sizeof(m[0]));
    pi("mel", (long)sizeof(m[0][0]));
    char cs[10];
    pi("cs", (long)sizeof(cs));
    const char *sp = "1234567";
    pi("spv", (long)sizeof(sp));
    pi("spl", (long)sizeof(*sp));

    pi("g1", (long)sizeof(g_arr));
    pi("g2", (long)sizeof(g_st));
    pi("g3", (long)sizeof(g_st[0]));
    pi("g4", (long)sizeof(g_ptrs));
    pi("g5", (long)sizeof(g_ptrs[0]));

    /* sizeof of expressions */
    int i = 1;
    long l = 1;
    char c = 1;
    short s = 1;
    pi("e1", (long)sizeof(i + 1));
    pi("e2", (long)sizeof(l + 1));
    pi("e3", (long)sizeof(c + c));
    pi("e4", (long)sizeof(s + 1));
    pi("e5", (long)sizeof(1 + 1L));
    pi("e6", (long)sizeof('x'));
    pi("e7", (long)sizeof("x"));
    pi("e8", (long)sizeof(1u + 1));
    pi("e9", (long)sizeof(c = 1));   /* result has type of c */

    /* sizeof with side effect in operand must not evaluate it */
    int before = i;
    pi("sz0", (long)sizeof(i = 99));
    pi("sz1", (long)(i == before));

    /* division checks */
    pi("d1", (long)(sizeof(a) / sizeof(a[0])));
    pi("d2", (long)(sizeof(m) / sizeof(m[0])));
    pi("d3", (long)(sizeof(g_ptrs) / sizeof(g_ptrs[0])));

    /* sizeof inside constant expressions */
    static int half[sizeof(struct Small) / 4];
    pi("h", (long)sizeof(half));
    return 0;
}
