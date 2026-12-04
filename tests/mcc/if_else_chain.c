/* if/else chains, dangling else, nested conditions */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int classify(int x) {
    if (x < 0) {
        return -1;
    } else if (x == 0) {
        return 0;
    } else if (x < 10) {
        return 1;
    } else if (x < 100) {
        return 2;
    }
    return 3;
}

int main(void) {
    pi("c1", classify(-5));
    pi("c2", classify(0));
    pi("c3", classify(5));
    pi("c4", classify(50));
    pi("c5", classify(500));

    /* dangling else: else binds to nearest if (outer else keeps the
     * nesting unambiguous for the reader too) */
    int a = 1, b = 0;
    if (a)
        if (b)
            pi("d1", 1);
        else
            pi("d2", 2);
    else
        pi("d4", 4);
    if (a) {
        if (b)
            pi("d3", 3);
        else
            pi("d5", 5);
    } else {
        pi("d4", 4);
    }

    /* if without braces, sequence of statements */
    int x = 5;
    if (x > 0)
        pi("n1", x);
    pi("after", 0);

    /* else with empty body */
    if (a == 2)
        ;
    else
        pi("empty", 9);

    /* nested complex conditions */
    int arr[5] = {3, 1, 4, 1, 5};
    int i;
    for (i = 0; i < 5; i++) {
        if (arr[i] > 2 && arr[i] < 5)
            pi("mid", arr[i]);
        else if (arr[i] == 1)
            pi("one", i);
        else
            pi("other", arr[i]);
    }

    /* if with assignment condition */
    int r;
    if ((r = x * 2) > 9)
        pi("assign", r);

    /* deeply nested */
    if (a)
        if (a)
            if (a)
                pi("deep", 7);

    /* if-else returning inside function-like flow */
    if (x == 5) {
        pi("hit", 1);
    } else {
        pi("hit", 0);
        pi("miss", 1);
    }
    /* condition using short circuit */
    if (x > 0 && 100 / x > 10)
        pi("sc", 100 / x);
    return 0;
}
