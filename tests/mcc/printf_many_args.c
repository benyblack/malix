/* calls with stack-passed arguments (the 9th and beyond): the stack must be
 * balanced again after every such call */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* 9 value arguments + fmt = 10 total args: 2 go on the stack */
    printf("many=%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld\n",
           1L, 2L, 3L, 4L, 5L, 6L, 7L, 8L, 9L);
    pi("still_ok", 1);
    printf("many=%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld\n",
           1L, 2L, 3L, 4L, 5L, 6L, 7L, 8L, 9L);
    pi("done", 1);
    return 0;
}
