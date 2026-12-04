/* # stringize and ## token paste */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

#define STR(x) #x
#define XSTR(x) STR(x)
#define GLUE(a, b) a##b
#define GLUE3(a, b, c) a##b##c
#define PREFIX_NAME(n) my_##n
#define MAKE_LABEL(n) #n
#define XLABEL(n) MAKE_LABEL(n)
#define VER 100
#define NAME ver

static int my_helper = 41;
static int abcde = 99;

int main(void) {
    /* stringize: plain, spaced, expressions */
    printf("s1=%s\n", STR(42));
    printf("s2=%s\n", STR(hello world));
    printf("s3=%s\n", STR(1 + 2));
    printf("s4=%s\n", STR("quoted"));
    printf("s5=%s\n", STR(  spaced  out  ));

    /* indirect stringize expands the argument first */
    printf("x1=%s\n", XSTR(VER));
    printf("x2=%s\n", XSTR(NAME));
    printf("x3=%s\n", XLABEL(VER));

    /* paste: identifiers and numbers */
    int GLUE(a, b) = 5;              /* int ab = 5; */
    pi("g1", GLUE(a, b));
    pi("g2", ab);
    pi("g3", my_helper);
    pi("g4", PREFIX_NAME(helper));
    pi("g5", abcde);
    pi("g6", GLUE3(abc, d, e));
    pi("g7", GLUE3(12, 34, 0) / 12340);

    /* pasted identifiers used as lvalues */
    PREFIX_NAME(helper) += 1;
    pi("g8", my_helper);

    /* paste inside macro producing literals */
    pi("g10", GLUE(0x1, F));         /* 0x1F */

    /* combined stringize and paste */
    printf("s7=%s\n", XSTR(GLUE(ab, c)));

    pi("end", 1);
    return 0;
}
