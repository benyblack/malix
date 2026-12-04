/* ternary operator chains and the comma operator */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    pi("t1", 1 ? 10 : 20);
    pi("t2", 0 ? 10 : 20);
    int x = 5;
    pi("t3", x > 3 ? x * 2 : x * 3);
    pi("t4", x < 3 ? 1 : 2);
    /* nested chains */
    int v = 2;
    pi("t5", v == 1 ? 100 : v == 2 ? 200 : v == 3 ? 300 : 400);
    v = 3;
    pi("t6", v == 1 ? 100 : v == 2 ? 200 : v == 3 ? 300 : 400);
    v = 9;
    pi("t7", v == 1 ? 100 : v == 2 ? 200 : v == 3 ? 300 : 400);
    /* ternary right-associativity */
    pi("t8", 0 ? 1 : 0 ? 2 : 3);
    /* condition with side effects: only taken branch evaluates */
    int calls = 0;
    /* choose branches with variables to avoid constant folding noise */
    int t = 1, f = 0;
    pi("t9", t ? ++calls : --calls);
    pi("calls1", calls);
    pi("t10", f ? ++calls : --calls);
    pi("calls2", calls);
    /* ternary with mixed types */
    pi("t11", 1 ? 2L : 3);
    pi("t12", 1 ? 'A' : 66);
    pi("t13", 0 ? 'A' : 66);
    pi("t14", (long)(1 ? 2 : 3u));
    /* ternary selecting pointers */
    const char *s1 = "first";
    const char *s2 = "second";
    const char *pick = t ? s1 : s2;
    printf("pick=%s\n", pick);
    pick = f ? s1 : s2;
    printf("pick=%s\n", pick);
    /* ternary in condition and assignment */
    int big = x > 0 ? (x > 10 ? 2 : 1) : 0;
    pi("t15", big);
    x = x > 1 ? x - 1 : x;
    pi("t16", x);

    /* comma operator */
    int a = 0, b = 0;
    a = (b = 3, b + 1);
    pi("c1", a);
    pi("c2", b);
    int side;
    a = (side = 1, side += 1, side += 1, side + 1);
    pi("c3", a);
    pi("c3s", side);
    for (a = 0, b = 10; a < b; a++, b -= 2) {
        pi("cl", a * 100 + b);
    }
    /* comma in condition */
    int i;
    for (i = 0; i < 5; i += 1) {
        int q = (i % 2 == 0) ? (i++, i * 2) : i * 3;
        pi("cq", q);
    }
    /* comma with function calls */
    pi("cf", (t = 1, f = 1, t + f));
    return 0;
}
