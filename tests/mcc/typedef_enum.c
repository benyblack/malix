/* typedefs and enums */
#include <ulibc.h>
#include <stdbool.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

typedef int myint;
typedef myint myint2;
typedef long longlong;
typedef char *string;
typedef const char *cstring;
typedef struct Point2 {
    int x;
    int y;
} PointT;
typedef PointT *PointPtr;
typedef unsigned long ulong_t;
typedef int Matrix[4];

enum Op {
    OP_ADD,
    OP_SUB,
    OP_MUL = 10,
    OP_DIV,
};

enum Neg {
    N_MINUS = -3,
    N_ZERO = 0,
    N_PLUS = 3,
};

enum { ANON_A = 5, ANON_B, ANON_C = 1, ANON_D };

static myint apply_op(enum Op op, myint a, myint b) {
    switch (op) {
    case OP_ADD:
        return a + b;
    case OP_SUB:
        return a - b;
    case OP_MUL:
        return a * b;
    case OP_DIV:
        return b ? a / b : 0;
    }
    return -1;
}

int main(void) {
    myint m = 10;
    myint2 m2 = m * 2;
    pi("m", m2);
    longlong big = 123456789012345L;
    pi("big", big);
    string s = (string)"typedef string";
    printf("s=%s\n", s);
    cstring cs = "const string";
    printf("cs=%s\n", cs);

    PointT p = {3, 4};
    pi("p", p.x * p.y);
    PointPtr pp = &p;
    pp->x += 1;
    pi("pp", p.x);
    struct Point2 direct = {9, 8};
    pi("d", direct.x * 10 + direct.y);

    ulong_t u = 18446744073709551615UL;
    pi("u", u == 18446744073709551615UL);
    Matrix mat = {1, 2, 3, 4};
    pi("mat", mat[0] * mat[3]);
    pi("matsz", (long)sizeof(Matrix));
    pi("matsz2", (long)sizeof(mat));

    pi("enum1", OP_ADD);
    pi("enum2", OP_MUL);
    pi("enum3", OP_DIV);
    pi("enum4", apply_op(OP_ADD, 2, 3));
    pi("enum5", apply_op(OP_MUL, 2, 3));
    pi("enum6", apply_op(OP_DIV, 20, 6));
    pi("sz_enum", (long)sizeof(enum Op));

    pi("neg", N_MINUS);
    pi("zero", N_ZERO);
    pi("plus", N_PLUS);
    pi("cmp", (long)(N_MINUS < N_PLUS));
    pi("anon", ANON_A * 1000 + ANON_B * 100 + ANON_C * 10 + ANON_D);
    pi("anon2", (long)(ANON_B == 6));
    return 0;
}
