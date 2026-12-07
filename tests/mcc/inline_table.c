/* A function every call of which is made where it is called is not made at
 * all, unless something else comes to it: here a table of pointers, an
 * initializer, and a function that returns one of them.  The calls made in
 * their callers do not count for that. */
#include <ulibc.h>

static long calls;

static long twice(long v) {
    calls++;
    return v * 2;
}

static long square(long v) {
    calls++;
    return v * v;
}

static long neg(long v) {
    calls++;
    return -v;
}

struct op {
    const char *name;
    long (*fn)(long);
};

static long (*const table[])(long) = {twice, square, neg, twice};
static const struct op ops[] = {{"twice", twice}, {"square", square}, {"neg", neg}};

static long (*pick(long i))(long) {
    return i & 1 ? square : twice;
}

int main(void) {
    /* made here, all three */
    long acc = twice(1) + square(2) + neg(3);
    /* and come to through the table */
    for (int i = 0; i < 4; i++) {
        acc += table[i](i + 4);
    }
    for (int i = 0; i < 3; i++) {
        acc += ops[i].fn(i) * 10 + (long)ops[i].name[0];
    }
    acc += pick(0)(7) + pick(1)(8);
    long (*p)(long) = neg;
    acc += p(9) + p(acc & 3);
    printf("acc=%ld calls=%ld\n", acc, calls);
    return acc == 443 && calls == 14 ? 0 : 1;
}
