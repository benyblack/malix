/* forwarding __VA_ARGS__ through another macro, including an argument that
 * itself contains a macro call with commas */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

#define ADD2(a, b) ((a) + (b))
#define COUNT3(...) SUM3(__VA_ARGS__)
#define SUM3(a, b, c) ((a) + (b) + (c))

int main(void) {
    pi("plain", ADD2(ADD2(1, 2), ADD2(3, 4)));   /* works */
    pi("fwd", COUNT3(10, 20, 30));               /* works */
    pi("nested", COUNT3(COUNT3(1, 1, 1), 5, 9));
    return 0;
}
