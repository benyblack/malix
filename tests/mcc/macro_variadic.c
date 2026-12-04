/* variadic macros: __VA_ARGS__ with zero and multiple arguments */
#include <ulibc.h>

#define COUNT3(...) SUM3(__VA_ARGS__)
#define SUM3(a, b, c) ((a) + (b) + (c))
#define TAG(...) #__VA_ARGS__
#define XTAG(...) TAG(__VA_ARGS__)
/* the GNU ", ##__VA_ARGS__" form has its own test: pp_gnu_vaargs_comma.c */
#define LOG(...) printf("LOG: " __VA_ARGS__)
#define WRAP(...) printf(__VA_ARGS__)
#define OUTER(...) INNER(__VA_ARGS__)
#define INNER(...) printf("inner %ld\n", __VA_ARGS__)

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    pi("s", SUM3(1, 2, 3));
    pi("s2", COUNT3(10, 20, 30));
    pi("s3", COUNT3(COUNT3(1, 1, 1), 5, 9));

    /* stringized __VA_ARGS__ (argument list spelled out) */
    printf("tag=%s\n", TAG(1, 2, 3));
    printf("tag2=%s\n", TAG(x));
    printf("tag3=%s\n", XTAG(1 + 2, y));

    /* macros forwarding __VA_ARGS__ to real printf */
    WRAP("one=%ld\n", (long)1);
    WRAP("three=%ld %s %c\n", (long)3, "three", '3');
    WRAP("bare\n");
    LOG("plain");
    LOG("value=%ld", (long)42);
    LOG("two=%ld and %s", (long)2, "items");

    /* nested forwarding chains */
    OUTER((long)77);
    OUTER((long)8);

    pi("end", 1);
    return 0;
}
