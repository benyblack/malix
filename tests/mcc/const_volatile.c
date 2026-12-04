/* const and volatile qualified objects */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static const int limit = 100;
static volatile int vcounter = 0;
static volatile long vlong = 40;
static const long big_const = 1234567890123L;
static const char *const fixed_msg = "immutable";
static const int table[4] = {3, 1, 4, 1};

int main(void) {
    const int local = 5;
    pi("l", local);
    const long ll = -9L;
    pi("ll", ll);

    /* volatile reads/writes: each access must really happen */
    vcounter = 1;
    pi("v1", vcounter);
    vcounter += 2;
    pi("v2", vcounter);
    vcounter++;
    pi("v3", vcounter);
    int snapshot = vcounter;
    vcounter = snapshot * 10;
    pi("v4", vcounter);
    vlong = vlong * 2;
    pi("vl", vlong);

    /* volatile in a loop: forces memory ops every iteration */
    int i;
    for (i = 0; i < 3; i++) {
        vcounter = vcounter + i;
    }
    pi("v5", vcounter);

    /* const globals */
    pi("lim", limit);
    pi("big", big_const % 1000000007L);
    printf("msg=%s\n", fixed_msg);
    pi("msglen", (long)strlen(fixed_msg));
    pi("tab", table[0] * 1000 + table[1] * 100 + table[2] * 10 + table[3]);

    /* const pointer to non-const, non-const pointer to const */
    int mutable = 7;
    const int *cp = &mutable;
    pi("cp", *cp);
    mutable = 8;
    pi("cp2", *cp);
    int *const np = &mutable;
    *np = 9;
    pi("np", mutable);
    const int *const cpp = &mutable;
    pi("cpp", *cpp);

    /* volatile pointer */
    volatile int *vp = &mutable;
    *vp = 10;
    pi("vp", mutable);

    /* casts away volatile for read */
    pi("cast", (long)(*(volatile int *)&mutable));
    return 0;
}
