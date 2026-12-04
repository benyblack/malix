/* pre/post increment and decrement inside expressions (one side effect
 * per object per expression, as C requires) */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int i = 5;
    pi("post", i++);
    pi("after", i);
    pi("pre", ++i);
    pi("post2", i--);
    pi("after2", i);
    pi("pre2", --i);
    pi("final", i);

    /* in subexpressions with distinct objects */
    int a = 2, b = 10;
    int sum = a++ + ++b;
    pi("sum", sum);
    pi("a", a);
    pi("b", b);

    /* indexing with side effects */
    int arr[6] = {1, 2, 3, 4, 5, 6};
    int j = 0, k = 5, total = 0;
    total += arr[j++];
    total += arr[j++];
    total += arr[k--];
    total += arr[k--];
    pi("total", total);
    pi("j", j);
    pi("k", k);

    /* pointer walking */
    int *p = arr;
    pi("pderef", *p++);
    pi("pderef2", *p++);
    pi("pat", *p);
    p = &arr[5];
    pi("ppre", *--p);
    pi("ppre2", *--p);
    pi("pat2", *p);

    /* ++ as statement value with chars and longs */
    char c = 125;
    c++;
    pi("cinc", (long)c);
    c++;
    pi("cinc2", (long)c);            /* wraps */
    long l = 9000000000000000000L;
    l++;
    pi("linc", l);
    unsigned char uc = 255;
    uc++;
    pi("ucinc", (long)uc);

    /* in conditions */
    int n = 0;
    int it = 0;
    while (n++ < 3) {
        it += n;
    }
    pi("while_n", it);
    pi("n_after", n);
    for (i = 0; i < 3; i++) {
        pi("for_i", i);
    }
    pi("i_after", i);
    return 0;
}
