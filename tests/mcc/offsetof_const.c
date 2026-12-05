/* offsetof where a constant is required -- array lengths, enumerators, case
 * labels and static initializers, through nested members and array subscripts.
 * A constant context needs __builtin_offsetof (the <stddef.h> macro is not
 * an integer constant expression for strict C); the macro is checked at run
 * time. */
#include <ulibc.h>
#include <stddef.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct inner { char c; int i; };
struct outer { char pad; struct inner in; long tail; };
struct with_arr { short h; int items[4]; };

static int table[__builtin_offsetof(struct outer, tail)];
static long fixed = __builtin_offsetof(struct with_arr, items[2]);
static long nested = __builtin_offsetof(struct outer, in.i);
enum { OFF_IN = __builtin_offsetof(struct outer, in), OFF_TAIL = __builtin_offsetof(struct outer, tail) };

int main(void) {
    static char local[__builtin_offsetof(struct outer, tail)];
    local[0] = 1;
    pi("table", (long)(sizeof(table) / sizeof(table[0])));        /* 16 */
    pi("fixed", fixed);                                            /* 12 */
    pi("nested", nested);                                          /* 8 */
    pi("enum_in", OFF_IN);                                         /* 4 */
    pi("local", (long)sizeof(local));                              /* 16 */
    switch (OFF_IN) {
    case offsetof(struct outer, in):
        pi("case", 1);
        break;
    default:
        pi("case", 0);
    }
    pi("arr3", (long)offsetof(struct with_arr, items[3]));        /* 16 */
    struct outer o;
    pi("live", (long)((char *)&o.tail - (char *)&o));             /* 16 */
    pi("enum_tail", OFF_TAIL);                                     /* 16 */
    return 0;
}
