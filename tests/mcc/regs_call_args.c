/* calls with local variables for arguments, calls nested in the arguments,
 * and variables carried across all of it: in loops, in conditions and as
 * the operands of comparisons */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long ncalls;

static long f3(long a, long b, long c) {
    ncalls++;
    return a * 100 + b * 10 + c;
}

static long g1(long a) {
    ncalls++;
    return a + 1;
}

static long fact(long n) {
    return n <= 1 ? 1 : n * fact(n - 1);
}

int main(void) {
    long a = 1, b = 2, c = 3, acc = 0;
    for (int k = 0; k < 6; k++) {
        acc += f3(a, g1(b), c + f3(a, b, g1(c)));
        a = g1(a) + k;
        b = f3(b, c, a) % 50;
        c = acc % 7;
        pi("k", acc + a * 1000 + b * 100 + c);
        if (f3(a, b, c) % 2 == 0) {
            acc += 1;
        } else if (g1(a) > f3(0, 0, c)) {
            acc -= 2;
        }
        while (b > 20) {
            b = g1(b) - 25;
            c += b;
        }
    }
    pi("end", acc + a + b + c);
    pi("calls", ncalls);

    long x = 5, y = -7, z = 11;
    pi("t1", f3(x, f3(y, z, g1(x)), g1(y)));
    pi("t2", f3(g1(f3(x, y, z)), x + y, fact(5)));
    pi("t3", f3(x, y, z) + f3(z, y, x) * 2 - f3(y, x, z));
    pi("t4", g1(f3(f3(x, y, z), g1(y), f3(z, z, x))));
    pi("t5", fact(x) + fact(6) * g1(z) + fact(3 + (int)(y < 0)));

    bool r = f3(x, y, z) > 1000;
    long m = r ? x : z;
    for (long i = 0; i < 3; i++) {
        m = g1(m) * (f3(x, i, z) % 13) - (f3(i, y, x) > 0 ? 1 : 0);
        r = !r;
        pi("m", m + (long)r * 1000);
    }
    pi("mz", m + z + (long)r);
    return 0;
}
