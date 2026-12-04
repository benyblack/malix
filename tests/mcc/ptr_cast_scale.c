/* casts between pointer types: (char *)(lp + 1) is 8 bytes past lp */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    long larr[4] = {0L, 0L, 0L, 0L};
    long *lp = larr;
    pi("ptrdiff", (long)((lp + 1) - lp));            /* both 1 */
    pi("bytescale", (long)((char *)(lp + 1) - (char *)lp)); /* 8 */

    /* byte-walk writing through the char view must hit byte 8 */
    char *cp = (char *)larr;
    cp[8] = 55;
    pi("bytewalk", larr[1]);             /* 55 */
    return 0;
}
