/* expression edge cases: assignment chains, relational chains, nesting */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* assignment as expression and chains */
    int a, b, c;
    a = b = c = 7;
    pi("chain", a * 100 + b * 10 + c);
    a = (b = 1) + (c = 2);
    pi("chain2", a);
    int x = 5;
    int y = (x = x + 1);
    pi("y", y);
    pi("x", x);

    /* assignment in conditions */
    int v = 5;
    if ((v = 0) != 0)
        pi("as0", 1);
    else
        pi("as0", 0);
    pi("asv", v);
    int n = 3;
    while ((n = n - 1) > 0) {
        pi("wn", n);
    }

    /* relational chain: (a<b)<c */
    pi("rc", (long)((1 < 2) < 3));     /* (1<2)=1 < 3 -> 1 */
    pi("rc2", (long)((3 > 2) > 1));    /* (3>2)=1 > 1 -> 0 */
    pi("rc3", (long)((5 >= 5) == 1));  /* (5>=5)=1 == 1 -> 1 */

    /* deeply nested parens and mixed operators */
    pi("deep", ((((1 + 2) * (3 + (4 - 1))) / ((5) % 3))));
    pi("deep2", (long)((1 | (2 & (3 ^ (4 == 4))))));
    pi("deep3", (long)((1 | (2 & (3 ^ (4 == 4))))));

    /* unary stacking */
    pi("u1", (long)(- - -5));
    pi("u2", (long)(!!7));
    pi("u3", (long)(~~~1));
    pi("u4", (long)(-~0));
    pi("u5", (long)(!-1));

    /* complicated lvalue chains */
    int arr[3][3];
    int *p = &arr[1][1];
    **arr = 10;
    arr[1][2] = 20;
    *p = 30;
    (*p) -= 5;
    pi("lv", arr[0][0] * 100 + arr[1][1] * 10 + arr[1][2]);

    struct S2 {
        int v;
        struct {
            int w;
        } in;
    } sv;
    sv.in.w = 1;
    sv.v = 2;
    struct S2 *sp = &sv;
    sp->in.w += sp->v;
    pi("lv2", sv.in.w);
    sv.v = sv.in.w = 9;
    pi("lv3", sv.v * 10 + sv.in.w);

    /* conditional expressions nested deep */
    int k = 2;
    pi("t", k == 1 ? 10 : k == 2 ? k == 3 ? 30 : 25 : 50);
    pi("t2", 1 ? 0 ? 1 : 2 : 3);

    /* comma-separated expressions in return position and calls */
    pi("comma", (k++, k + 10));
    pi("k", k);

    /* extremely long flat expression */
    pi("flat", 1 + 2 + 3 + 4 + 5 + 6 + 7 + 8 + 9 + 10 + 11 + 12 + 13 + 14
               + 15 + 16 + 17 + 18 + 19 + 20);
    return 0;
}
