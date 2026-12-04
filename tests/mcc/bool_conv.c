/* _Bool: conversions from integers and pointers, boolean arithmetic */
#include <ulibc.h>
#include <stdbool.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    bool t = true;
    bool f = false;
    pi("tf", (long)(t + f));
    pi("tt", (long)(t + t));
    pi("nt", (long)!t);
    pi("nf", (long)!f);
    pi("sz", (long)sizeof(bool));
    pi("szb", (long)sizeof(bool) == 1);

    bool fromint = 5;
    pi("from5", fromint);
    bool fromzero = 0;
    pi("from0", fromzero);
    bool fromneg = -3;
    pi("fromneg", fromneg);
    bool fromc = (char)256;          /* truncates to 0 then converts */
    pi("from256c", fromc);
    bool frombig = 2147483648L;      /* nonzero long */
    pi("frombig", frombig);

    int arr[4] = {1, 0, 2, 0};
    bool *pb;
    int *pi_ = arr;
    pb = (bool *)0;
    pi("nullb", (long)(pb == 0));
    /* pointer to bool */
    bool fromptr = pi_;
    pi("ptr_true", fromptr);
    bool fromnull = (int *)0;
    pi("ptr_null", fromnull);

    /* bool as condition and in arithmetic */
    bool a = 1, b = 2;               /* b converts to true */
    pi("ab", (long)(a + b));
    pi("ab2", (long)(a * b));
    pi("abcmp", (long)(a == b));
    b = false;
    pi("ab3", (long)(a - b));
    pi("ab4", (long)(a > b));
    int bumped = a;
    bumped++;
    pi("postinc", bumped);
    bool x = 1;
    x = x + 1;                       /* true + true -> bool true */
    pi("boolwrap", x);
    pi("boolneg", (long)-x);

    /* bool from comparisons */
    bool c1 = 3 < 4;
    bool c2 = 3 == 4;
    bool c3 = 5 & 3;                 /* nonzero -> true */
    pi("c123", (long)(c1 + c2 + c3));
    if (c3) {
        pi("cond", 1);
    }
    /* converting back to int in expressions */
    pi("mask", (long)(c1 * 10 + c2 * 5 + c3));
    return 0;
}
