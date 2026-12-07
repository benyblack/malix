/* A small function made where it is called, in every part of a loop: what
 * the loop starts with, what it is told by, what it does each turn, and in
 * the body before a break and before a continue.  The way to the end of what
 * was made and the ways of the loop stay apart.  An empty loop is here too:
 * the branch to its condition is not a way to what comes next, although
 * another label is where it goes.  Every loop is bounded by a count of its
 * own or by what it changes. */
#include <ulibc.h>

static long step(long v) {
    return v > 90 ? v / 2 : v * 2 % 97;
}

static long keep(long v) {
    if (v % 7 == 0)
        return 0;
    return v > 90 ? 1 : v + 3;
}

int main(void) {
    long acc = 0;
    for (long n = 0, i = step(3); n < 40; n++, i = step(i) + 1) {
        acc += keep(i);
        if (keep(acc) == 0)
            continue;
        acc += step(acc % 13);
        if (acc > 100000) {
            acc -= step(acc / 7);
            if (acc < 0)
                break;
        }
        for (long m = 0, j = keep(i); m < 10 && j > 0; m++, j = step(j) - 1) {
            acc ^= j;
            if (acc % 3 == 0)
                break;
        }
    }
    for (long n = 0; n < 20 && step(acc % 1000) > 5; n++)
        acc = step(acc) + keep(acc % 31);
    for (long n = 0; n < 20; n++) {
        acc += keep(acc % 51);
        if (step(acc % 100) == 0 || acc >= 1000000)
            break;
    }
    acc += step(acc % 5);
    long e = 0;
    while (e++ < 5)
        ;
    for (; e > 2; e--)
        ;
    printf("acc=%ld e=%ld\n", acc, e);
    return acc == 57 && e == 2 ? 0 : 1;
}
