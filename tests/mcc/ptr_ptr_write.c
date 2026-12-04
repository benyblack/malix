/* writing through **ptrs, an array of pointers */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int local = 7;
    int *ptrs[2];
    ptrs[0] = &local;
    pi("before", local);
    **ptrs = 99;
    pi("after", local);
    return 0;
}
