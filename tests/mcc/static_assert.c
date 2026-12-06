/* _Static_assert: checked while compiling, also where it needs sizeof and
 * offsetof, at file scope and inside a function */
#include <ulibc.h>
#include <stddef.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct mypollfd { int fd; short events; short revents; };
struct __attribute__((packed)) wire { char a; int b; long c; };

_Static_assert(sizeof(struct mypollfd) == 8, "pollfd is 8 bytes");
_Static_assert(sizeof(struct wire) == 13, "packed wire format");
_Static_assert(offsetof(struct wire, b) == 1, "b follows a with no gap");
_Static_assert(offsetof(struct wire, c) == 5, "c follows b with no gap");
_Static_assert(__builtin_offsetof(struct mypollfd, revents) == 6, "revents");
_Static_assert(__builtin_offsetof(struct mypollfd, fd) == 0, "fd");

enum { N = 10 };
_Static_assert(N > 5, "enumerators are constants too");
_Static_assert(sizeof(long) * 8 == 64, "LP64");

int main(void) {
    _Static_assert(sizeof(struct wire) == 13, "also inside a function");
    static char inside[7];
    _Static_assert(sizeof(inside) == 7, "a block-scope object");
    _Static_assert((1 << 4) == 16, "no message needed either");
    pi("wire", (long)sizeof(struct wire));                        /* 13 */
    pi("revents", (long)offsetof(struct mypollfd, revents));        /* 6 */
    pi("builtin", __builtin_offsetof(struct wire, c));            /* 5 */
    pi("inside", (long)sizeof(inside));                           /* 7 */
    return 0;
}
