/* A small static function is made where it is called.  Its return is the
 * storing of what it returns and the way to the end of what was made; from
 * inside an if, a loop, a case or a block, with and without braces, where
 * what comes after it in the body must not run.  The smallest are made where
 * they are read, from wherever they are called; the others, each of one
 * call, where the whole file was read. */
#include <ulibc.h>

static long calls;

/* made where they are read */
static long sign(long v) {
    if (v < 0)
        return -1;
    return v ? 1 : 0;
}

static long last(long v) {
    /* the return is the last statement at the top of the body: no way to the
     * end is made */
    v = v * 2 + 1;
    return v;
}

static long wrap(long a, long b) {
    /* a return in a loop, and the way out of the loop when there is none */
    while (a > 0) {
        a -= b;
        if (a == 1) {
            return a * 7;
        }
    }
    return a;
}

static long classify(long v) {
    /* returns from cases, and one from inside a case */
    switch (v & 3) {
    case 0:
        return 100;
    case 1:
        break;
    case 2:
        if (v > 8) {
            return sign(v);
        }
        return 7;
    default:
        calls += 2;
    }
    return v + 1000;
}

static long nested(long v) {
    /* a return inside a branch inside a loop inside a branch, and one in the
     * body of a do, after which the loop would go on */
    if (v > 0) {
        for (long i = 1; i < 5; i++) {
            if (v % i == 0) {
                return i * 1000 + v;
            }
        }
    } else {
        do {
            if (v < -50)
                return -5;
            v *= 2;
        } while (v < 0);
    }
    return 3;
}

static long mix(long a, long b) {
    /* the small ones one in another: made here, and this where it is called */
    long s = sign(a) * 2 + last(b) - sign(b - a);
    if (sign(s) < 0)
        return -last(s);
    return s + last(s % 7);
}

int main(void) {
    long acc = 0;
    long vals[6] = {-9, 0, 4, 7, 12, 101};
    for (int i = 0; i < 6; i++) {
        long v = vals[i];
        acc += sign(v);
        acc += acc * (sign(v - 5) > 0 ? 2 : 3) + last(v) * (last(last(v)) & 1);
        printf("v=%ld acc=%ld calls=%ld\n", v, acc, calls);
    }
    acc = acc * 3 + (classify(acc % 23) > 500 ? nested(acc % 12 - 3) : wrap(acc % 40, 3));
    acc += mix(6, 9) + mix(9, 6) + sign(sign(sign(-3)));
    long t[4];
    t[0] = sign(-1) * last(3);
    t[1] = last(5) + sign(t[0]);
    t[sign(1)] = mix(30, 3) * last(3) + last(-9);
    t[3] = mix(t[0], t[1]) + t[sign(0)];
    for (int i = 0; i < 4; i++)
        acc += t[i];
    printf("acc=%ld calls=%ld\n", acc, calls);
    return acc == -24132 && calls == 0 ? 0 : 1;
}
