/* How a function begins and ends depends on the size of its frame: up to 512
 * bytes the pair of fp and lr is stored and loaded back by one instruction
 * that carries the size, and above that by a subtract and an add.  The count
 * of the load is signed, and 512 is one past what it reaches upwards: a frame
 * of exactly 512 bytes is taken down with a load and an add, or sp comes away
 * 512 bytes lower than the caller left it, and the caller's own end then
 * restores what is not its own.  The three sizes round that line are here,
 * 496, 512 and 528 bytes, as the generator lays them out today, each called
 * from a function with a frame of its own, and a frame of 512 bytes in a
 * function that calls too. */
#include <ulibc.h>

/* each calls nothing: its scalars are in x17 down, nothing is saved, and the
 * frame is the pair and the array */
static long at496(long v) {
    char b[480];
    long s = 0;
    for (long i = 0; i < 480; i++) {
        b[i] = (char)(v * 3 + i);
    }
    for (long i = 0; i < 480; i++) {
        s += b[i];
    }
    return s + b[479];
}

static long at512(long v) {
    char b[496];
    long s = 0;
    for (long i = 0; i < 496; i++) {
        b[i] = (char)(v * 5 + i);
    }
    for (long i = 0; i < 496; i++) {
        s += b[i];
    }
    return s + b[495];
}

static long at528(long v) {
    char b[512];
    long s = 0;
    for (long i = 0; i < 512; i++) {
        b[i] = (char)(v * 7 + i);
    }
    for (long i = 0; i < 512; i++) {
        s += b[i];
    }
    return s + b[511];
}

/* one that calls: v and i are kept in two registers of its own, saved in the
 * frame, and the frame is the pair, those two, and the array.  It is called
 * from two places, that it stay a function of its own */
static long at512c(long v) {
    char b[480];
    for (long i = 0; i < 480; i++) {
        b[i] = (char)(v + i);
    }
    return memcmp(b, b, 480) == 0 ? (long)b[0] + b[479] : -1;
}

/* a frame of its own, whose end runs on the sp each of those left */
static long over(long v) {
    long t[8];
    for (int i = 0; i < 8; i++) {
        t[i] = v + i;
    }
    long r = at496(v) + at512(v) * 2 + at528(v) * 3 + at512c(v) * 5;
    for (int i = 0; i < 8; i++) {
        r += t[i];
    }
    return r;
}

int main(void) {
    long acc = 0;
    for (long v = -3; v < 4; v++) {
        acc += over(v);
    }
    acc += at496(acc % 101) + at512(acc % 103) * 2 + at528(acc % 107) * 3;
    acc += at512c(acc % 97) * 5;
    printf("acc=%ld\n", acc);
    return acc == 3052961 ? 0 : 1;
}
