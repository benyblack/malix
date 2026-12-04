/* declaration styles: multiple declarators, pointers+arrays per declarator,
 * qualified declarations, declarations after statements */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

/* multiple declarators in one declaration, mixed pointer/array */
static int a, b = 2, c = 3, *pa, arr[4] = {1, 2, 3, 4};
static char x1, x2 = 'y';
static char *pstr = "ps";
static char strs[3] = "abc";
static long l1 = 9, l2, *pl = &l1;
static unsigned u1 = 1, u2 = 2;
static const int ca = 5, cb[2] = {7, 8};
static int *p1, **pp1, arrp[2] = {11, 22};

struct S {
    int m;
};

static struct S s1 = {1}, s2, *ps1 = &s1;
static int f1(int), f2(int);

static int f1(int v) {
    return v + 1;
}

static int f2(int v) {
    return v * 2;
}

typedef int A, *B, C[3];

static A ta = 1;
static B tb = &ta;
static C tc = {5, 6, 7};

int main(void) {
    pi("a", a + b + c);              /* a zero-initialized */
    pa = &c;
    pi("pa", *pa);
    pi("arr", arr[0] * 1000 + arr[3]);
    pi("x", x1 + x2);
    printf("ps=%s\n", pstr);
    printf("strs=%s\n", strs);
    pi("l", l1 + l2);                /* l2 zero */
    pi("pl", *pl);
    pi("u", u1 + u2);
    pi("ca", ca + cb[1]);
    pi("p1", (long)(p1 == 0));       /* zero-initialized pointer */
    pi("pp1", (long)(pp1 == 0));
    pi("arrp", arrp[1]);
    pi("s1", s1.m);
    pi("s2", s2.m);
    pi("ps1", ps1->m);
    pi("f", f1(1) + f2(2));
    pi("t", ta + *tb + tc[2]);

    /* declarations after statements inside blocks */
    int i = 1;
    pi("i", i);
    int j = i + 1;
    pi("j", j);
    {
        pi("blk", 3);
        int k = 4;
        pi("k", k);
        int m = k + 5;
        pi("m", m);
    }
    /* for with multiple declarations */
    for (int fi = 0, fj = 2; fi < fj; fi++) {
        pi("ff", fi);
    }
    /* redundant parentheses around names and types */
    int (paren) = 8;
    pi("paren", paren);
    int ((paren2)) = 9;
    pi("paren2", paren2);
    int ((arrp2))[3];
    arrp2[0] = 1;
    arrp2[2] = 3;
    pi("arrp2", arrp2[0] + arrp2[2]);
    return 0;
}
