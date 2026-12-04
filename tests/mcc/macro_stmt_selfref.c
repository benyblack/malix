/* statement macros, multi-statement bodies, self-referential macros,
 * and #undef redefinition */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

#define SWAP(a, b, tmp) do { (tmp) = (a); (a) = (b); (b) = (tmp); } while (0)
#define CHECK(cond, name) if (!(cond)) { printf("check %s failed\n", name); }
#define LOOP10(body) for (int li = 0; li < 10; li++) { body; }
#define BUMP_IF_ODD(x) if ((x) % 2) { continue; } else { (x)++; }

/* self-referential macros stop expanding at their own name; the blue-paint
 * rule is observable by stringizing the expansion (the residual identifier
 * appears verbatim in the string) */
#define SELF (1 + SELF)
#define ping pong
#define pong ping

/* #undef and redefinition */
#define TEMP 1
#undef TEMP
#define TEMP 2
#undef NOT_DEFINED_ANYWAY
#define REUSED(x) ((x) + 1)
#undef REUSED
#define REUSED(x) ((x) * 2)

#define XSTR(x) STR(x)
#define STR(x) #x

/* macro expanding to a declaration + statement */
#define DECL_INT(name, init) int name = (init); pi(#name, name)

static int do_swap(int a, int b) {
    int tmp;
    SWAP(a, b, tmp);
    return a * 100 + b;
}

int main(void) {
    int x = 1, y = 2, t;
    SWAP(x, y, t);
    pi("sw1", x);
    pi("sw2", y);
    SWAP(x, x, t);
    pi("sw3", x);

    /* statement macro inside if/else (do-while wrapper keeps it one stmt) */
    if (x == 2)
        SWAP(x, y, t);
    else
        x = 9;
    pi("sw4", x);
    pi("sw5", y);

    pi("swapfn", do_swap(3, 4));

    CHECK(1 == 1, "always");
    CHECK(1 == 2, "never");

    int total = 0;
    LOOP10(total += li);
    pi("loop", total);
    LOOP10(LOOP10(total++));
    pi("loop2", total);

    /* macro with continue inside a loop */
    int i;
    int sum = 0;
    for (i = 0; i < 8; i++) {
        BUMP_IF_ODD(sum)
    }
    pi("bump", sum);

    /* self-referential macros: expansion stops at itself */
    printf("self=%s\n", XSTR(SELF));
    printf("ping=%s\n", XSTR(ping));

    /* redefinition results */
    pi("temp", TEMP);
    pi("reused", REUSED(10));

    DECL_INT(declared, 55);
    DECL_INT(other, -3);
    pi("end", 1);
    return 0;
}
