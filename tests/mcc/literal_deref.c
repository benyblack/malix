/* unary '*' on a string literal: *"index" is element 0 */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    const char *s = "index";
    pi("s0", s[0]);
    pi("deref_var", *s);
    pi("deref_lit", *"index");
    pi("eq", (long)(s[0] == *"index"));  /* 1 */
    return 0;
}
