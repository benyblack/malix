/* function pointers: tables, arguments, returns, struct members */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long add_l(long a, long b) {
    return a + b;
}

static long sub_l(long a, long b) {
    return a - b;
}

static long mul_l(long a, long b) {
    return a * b;
}

static long inc1(long a) {
    return a + 1;
}

static long dbl1(long a) {
    return a * 2;
}

static long apply(long (*f)(long), long x) {
    return f(x);
}

static long apply2(long (*f)(long, long), long x, long y) {
    return f(x, y);
}

typedef long (*binop)(long, long);
typedef long (*unop)(long);

static binop pick_op(int which) {
    switch (which) {
    case 0:
        return add_l;
    case 1:
        return sub_l;
    default:
        return mul_l;
    }
}

struct Ops {
    binop plus;
    binop minus;
    unop inc;
};

static long fold_table(binop *table, int n, long init) {
    long acc = init;
    int i;
    for (i = 0; i < n; i++) {
        acc = table[i](acc, i + 1);
    }
    return acc;
}

int main(void) {
    /* direct assignment and call */
    long (*op)(long, long) = add_l;
    pi("p0", op(3, 4));
    op = sub_l;
    pi("p1", op(10, 4));
    op = mul_l;
    pi("p2", op(6, 7));

    /* table of function pointers */
    binop table[3];
    table[0] = add_l;
    table[1] = sub_l;
    table[2] = mul_l;
    pi("t0", table[0](9, 3));
    pi("t1", table[1](9, 3));
    pi("t2", table[2](9, 3));
    pi("fold", fold_table(table, 3, 10));

    /* static initializer table */
    static const binop ops_table[3] = {add_l, sub_l, mul_l};
    pi("s0", ops_table[1](100, 55));

    /* passing as argument */
    pi("ap0", apply(inc1, 41));
    pi("ap1", apply(dbl1, 21));
    pi("ap2", apply2(sub_l, 90, 45));

    /* returned function pointer */
    binop chosen = pick_op(0);
    pi("c0", chosen(2, 5));
    chosen = pick_op(1);
    pi("c1", chosen(2, 5));
    chosen = pick_op(7);
    pi("c2", chosen(2, 5));

    /* through struct member */
    struct Ops o;
    o.plus = add_l;
    o.minus = sub_l;
    o.inc = inc1;
    pi("so0", o.plus(1, 2));
    pi("so1", o.minus(1, 2));
    pi("so2", o.inc(9));
    struct Ops *po = &o;
    pi("po0", po->minus(8, 3));
    pi("po1", po->inc(po->plus(1, 1)));

    /* pointer to function pointer */
    binop *pp = &o.plus;
    pi("pp", (*pp)(30, 12));

    /* dispatch loop over enum-like ids */
    int i;
    long hash = 0;
    for (i = 0; i < 3; i++) {
        binop f = pick_op(i);
        hash = hash * 1000 + f(10, i + 1);
    }
    pi("hash", hash);
    return 0;
}
