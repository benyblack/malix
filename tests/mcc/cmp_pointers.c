/* pointer comparisons: equality and relational within one object */
#include <ulibc.h>
#include <stddef.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int arr[8];
    int *p0 = &arr[0];
    int *p3 = &arr[3];
    int *p7 = &arr[7];
    int *pend = arr + 8;

    int *p0_again = &arr[0];
    pi("eq0", (long)(p0 == p0_again));
    pi("ne0", (long)(p0 != p3));
    pi("lt", (long)(p0 < p3));
    pi("gt", (long)(p3 > p0));
    pi("le", (long)(p0 <= p0_again));
    pi("ge", (long)(pend >= p7));
    pi("ltend", (long)(p7 < pend));
    pi("diff", (long)(p3 - p0));
    pi("diff2", (long)(pend - p0));
    pi("diffneg", (long)(p0 - p3));

    /* pointer comparisons in loops */
    int i = 0;
    int *p;
    for (p = arr; p < arr + 8; p++) {
        *p = i++;
    }
    pi("loop_fill", arr[7]);

    /* == with null */
    int *np = 0;
    pi("npeq", (long)(np == 0));
    pi("npne", (long)(p0 != np));
    np = p0;
    pi("npset", (long)(np == p0));

    /* char pointers over a string (within same literal) */
    const char *s = "pointercmp";
    const char *sc = strchr(s, 'e');
    pi("chr", (long)(sc - s));
    pi("chr_eq", (long)(*sc == 'e'));
    pi("str_first", (long)(s[0] == 'p'));

    /* void* equality through casts */
    void *v1 = arr;
    void *v2 = &arr[0];
    pi("void_eq", (long)(v1 == v2));
    pi("void_ne", (long)(v1 != pend));

    /* unsigned compare of pointer-derived values (same base) */
    unsigned long a = (unsigned long)p0;
    unsigned long b = (unsigned long)p3;
    pi("ult", (long)((a + 12) == b));
    pi("udiff", (long)(b - a));

    /* pointer to struct members */
    struct S {
        int x;
        int y;
        int z;
    } so;
    pi("m_eq", (long)(&so.x < &so.y));
    pi("m_eq2", (long)((char *)&so.z - (char *)&so.x == 8));
    /* double pointer */
    int *pp = p0;
    int **ppp = &pp;
    pi("deref2", (long)(**ppp == arr[0]));
    pi("addr_eq", (long)(*ppp == p0));
    return 0;
}
