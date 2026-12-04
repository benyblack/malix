/* 'defined NAME' without parentheses in #if (C11 allows both forms) */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

#define FEATURE 1

#if defined FEATURE && FEATURE
#define OK 1
#else
#define OK 0
#endif

int main(void) {
    pi("ok", OK);                    /* 1 */
    return 0;
}
