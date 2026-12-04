/* static locals: persistence across calls, shared between call sites */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int next_id(void) {
    static int counter = 100;
    return counter++;
}

static long running_total(long v) {
    static long total;
    total += v;
    return total;
}

static int fib_memo(int n) {
    static int memo[16];
    if (n < 2)
        return n;
    if (memo[n])
        return memo[n];
    memo[n] = fib_memo(n - 1) + fib_memo(n - 2);
    return memo[n];
}

static int local_reset_demo(void) {
    static int persistent;
    int fresh = 0;
    persistent++;
    fresh++;
    return persistent * 10 + fresh;
}

int main(void) {
    pi("id1", next_id());
    pi("id2", next_id());
    pi("id3", next_id());

    pi("tot1", running_total(10));
    pi("tot2", running_total(20));
    pi("tot3", running_total(30));

    pi("fib10", fib_memo(10));
    pi("fib12", fib_memo(12));
    pi("fib15", fib_memo(15));

    pi("d1", local_reset_demo());
    pi("d2", local_reset_demo());

    /* static local array persists and is zero-initialized once */
    static int scratch[4];
    int i;
    for (i = 0; i < 4; i++) {
        scratch[i] += 1;
    }
    pi("s", scratch[0] + scratch[1] + scratch[2] + scratch[3]);

    /* static local struct with initializer */
    static struct {
        int a;
        char name[6];
    } entry = {7, "entry"};
    pi("e", entry.a);
    printf("e=%s\n", entry.name);
    entry.a += 3;
    pi("e2", entry.a);
    return 0;
}
