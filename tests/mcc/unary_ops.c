/* unary operators: - + ! ~ & * and sizeof/_Alignof behaviour */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

int gvar = 11;

int main(void) {
    int a = 42;
    pi("neg", -a);
    pi("neglit", -0);
    pi("negneg", - -a);
    pi("plus", +a);
    pi("not", !a);
    pi("bnot", ~a);
    pi("bnotneg", ~(-a));

    pi("sz1", (long)sizeof(char));
    pi("sz2", (long)sizeof(short));
    pi("sz3", (long)sizeof(int));
    pi("sz4", (long)sizeof(long));
    pi("sz5", (long)sizeof(unsigned));
    pi("sz6", (long)sizeof(unsigned long));
    pi("sz7", (long)sizeof(void *));
    pi("sz8", (long)sizeof(char *));
    pi("szexpr", (long)sizeof(a));
    pi("szexpr2", (long)sizeof(a + 1));
    pi("szexpr3", (long)sizeof(1L + 1));
    int b[10];
    pi("szarr", (long)sizeof(b));
    pi("szarr2", (long)sizeof(b) / (long)sizeof(b[0]));
    pi("szarrel", (long)sizeof(b[0]));
    const char *s = "hello world";
    pi("szstr", (long)sizeof("hello world"));
    pi("szstrv", (long)sizeof(s));
    struct S {
        char c;
        long l;
        int i;
    };
    pi("szstruct", (long)sizeof(struct S));
    pi("alnstruct", (long)_Alignof(struct S));
    pi("alnlong", (long)_Alignof(long));
    pi("alnchar", (long)_Alignof(char));

    /* sizeof of sizeof */
    pi("szsz", (long)sizeof(sizeof(int)));
    /* sizeof operand not evaluated */
    int i = 7;
    pi("pre", i);
    (void)sizeof(i++);
    pi("noeval", i);

    /* address-of and deref round trips */
    int *pa = &a;
    pi("addr_deref", *pa);
    pi("addr", (long)(&a == pa));
    pi("gvar_addr", (long)(&gvar != (int *)0));
    *pa = *pa * 2;
    pi("thru", a);
    int **ppa = &pa;
    **ppa = **ppa + 1;
    pi("dbl", a);

    /* unary minus on unsigned */
    unsigned u = 5u;
    pi("unegu", (long)(0u - u));
    pu("unegu2", (unsigned long)-u);
    /* unary on chars */
    char c = '\x7f';
    pi("negc", -c);
    pi("notc", !c);
    char cz = 0;
    pi("notcz", !cz);
    return 0;
}
