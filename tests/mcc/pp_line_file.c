/* the predefined macros __LINE__ and __FILE__ */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    pi("line", __LINE__);            /* 15 */
    printf("file=%s\n", __FILE__);
    return 0;
}
