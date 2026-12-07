/* the member of a struct a call returns: read from where the call put the
 * struct, in the frame of the caller, with calls around it, in an argument,
 * and through a pointer to the function */
#include <ulibc.h>

struct pt {
    long x, y;
    int tag;
    long path[3];
};

union cell {
    long q;
    int halves[2];
};

static long calls;

static struct pt mk(long a) {
    calls++;
    struct pt p;
    p.x = a;
    p.y = a * 10 + 1;
    p.tag = (int)(a % 7);
    p.path[0] = a;
    p.path[1] = a + 1;
    p.path[2] = a + 2;
    return p;
}

static long twice(long v) {
    calls++;
    return v * 2;
}

static long take(long a, long b, long c) {
    return a * 100 + b * 10 + c;
}

static union cell cell_of(long a) {
    union cell c;
    c.q = 0;
    c.halves[0] = (int)a;
    c.halves[1] = (int)(a >> 32);
    return c;
}

static struct pt (*const mkp)(long) = mk;

int main(void) {
    long acc = 0;
    acc += mk(3).x;
    acc += mk(twice(4)).y;
    acc += take(mk(5).x, mk(6).y, mk(7).tag);
    acc += mk(1).path[2] + mk(2).path[twice(1) % 3];
    acc += twice(mk(8).y) + mk(twice(9)).x;
    acc += mkp(11).y - mkp(12).x;
    acc += (long)cell_of(0x100000002L).halves[0] + cell_of(0x300000004L).halves[1];
    acc += cell_of(-1L).q % 1000;
    /* the struct the call returns is the caller's own: the next call does
     * not write over one still being read */
    acc += mk(20).x * mk(21).y + mk(22).y * mk(23).x;
    printf("acc=%ld calls=%ld\n", acc, calls);
    return 0;
}
