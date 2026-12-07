/* calls of more than eight arguments, with calls inside the arguments, with
 * values in the scratch registers around them, and through a pointer to a
 * function that a call finds */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long ncalls;

static long id(long v) {
    ncalls++;
    return v;
}

static long add12(long a, long b, long c, long d, long e, long f, long g, long h, long i,
                  long j, long k, long l) {
    return a + b * 2 + c + d + e + f + g + h + i * 3 + j + k + l;
}

static long tri(long a, long b, long c) {
    return a * 100 + b * 10 + c;
}

typedef long fn12_t(long, long, long, long, long, long, long, long, long, long, long, long);

static fn12_t *getp(void) {
    ncalls++;
    return add12;
}

int main(void) {
    long acc = 0;
    for (int i = 0; i < 3; i++) {
        acc += add12(i, i + 1, i + 2, id(i + 3), i + 4, i + 5, i + 6, i + 7, i + 8, id(i + 9),
                     i + 10, i + 11);
        acc = acc * 2 - id(i);
    }
    pi("acc", acc);
    pi("calls", ncalls);
    pi("t", tri(1, 2, 3) + add12(id(1), id(2), 3, 4, 5, 6, 7, 8, 9, 10, 11, id(12)) * 3 -
                  tri(4, 5, 6));
    pi("n", tri(id(1), id(2), id(3)) * tri(id(4), id(5), id(6)));

    fn12_t *fp = add12;
    pi("fp", fp(1, id(2), 3, 4, 5, 6, 7, 8, 9, 10, id(11), 12));
    pi("fp2", (*fp)(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12) + id(1));
    pi("fp3", fp(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12));
    /* the pointer itself found by a call, then twelve arguments, three of
     * them with calls */
    pi("getp", getp()(1, id(2), 3, 4, 5, 6, 7, 8, 9, 10, id(11), id(12)));
    pi("getp2", getp()(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12));

    /* nine to eleven arguments, on the edge of the registers */
    pi("n9", add12(1, 2, 3, 4, 5, 6, 7, 8, id(9), 0, 0, 0));
    pi("n8", add12(1, 2, 3, 4, 5, 6, 7, id(8), 0, 0, 0, 0));
    pi("n11", add12(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, id(11), 0) + id(1000) * 0);
    long a = 5, b = 6, c = 7;
    pi("live", a + (b * (c + add12(id(1), 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, id(12)))) -
                   (a - b) * (c - add12(id(1), id(2), 3, 4, 5, 6, 7, 8, 9, 10, 11, 12)));
    pi("calls", ncalls);
    return 0;
}
