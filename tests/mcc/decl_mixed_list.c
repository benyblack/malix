/* declaration lists mixing pointer and array declarators */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    char *ps = "ps", strs[4] = "abc";
    pi("ps", ps[0]);
    printf("strs=%s\n", strs);
    int a = 1, b = 2, arr[4] = {1, 2, 3, 4};
    pi("ok", a + b + arr[3]);
    return 0;
}
