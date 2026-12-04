/* 'extern int v;' followed by the definition 'int v = 77;' (C11 6.9.2) */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

extern int later_defined;
int later_defined = 77;

int main(void) {
    pi("v", later_defined);
    return 0;
}
