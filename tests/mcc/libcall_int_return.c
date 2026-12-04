/* an int returned by a gcc-compiled callee (atoi, memcmp, strcmp) leaves the
 * upper half of x0 unspecified: read as a long it must be sign-extended */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int via_var = atoi("-17");
    pi("via_var", via_var);              /* both -17: assignment converts */
    pi("direct", atoi("-17"));           /* -17 */
    pi("cast", (long)atoi("-17"));       /* -17 */
    pi("cmp", (long)(atoi("-17") == -17));  /* 1 */
    pi("memcmp", (long)(memcmp("a", "b", 1) < 0));
    return 0;
}
