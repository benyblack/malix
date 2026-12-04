/* recursion: classic functions, deep recursion, tail-style loops */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long fact(int n) {
    if (n <= 1)
        return 1;
    return n * fact(n - 1);
}

static long fib(int n) {
    if (n < 2)
        return n;
    return fib(n - 1) + fib(n - 2);
}

static long gcd(long a, long b) {
    if (b == 0)
        return a;
    return gcd(b, a % b);
}

static int sum_to(int n) {
    if (n == 0)
        return 0;
    return n + sum_to(n - 1);
}

/* deep recursion: 500 frames */
static int depth_sum(int n) {
    if (n <= 0)
        return 0;
    return 1 + depth_sum(n - 1);
}

/* recursion with two accumulators */
static int ackermann(int m, int n) {
    if (m == 0)
        return n + 1;
    if (n == 0)
        return ackermann(m - 1, 1);
    return ackermann(m - 1, ackermann(m, n - 1));
}

/* recursion through a pointer parameter */
static long str_len_recur(const char *s) {
    if (!*s)
        return 0;
    return 1 + str_len_recur(s + 1);
}

/* divide and conquer */
static long pow2(int n) {
    if (n == 0)
        return 1;
    if (n % 2 == 0) {
        long h = pow2(n / 2);
        return h * h;
    }
    return 2 * pow2(n / 2) * pow2(n / 2);
}

int main(void) {
    pi("fact5", fact(5));
    pi("fact10", fact(10));
    pi("fact12", fact(12));
    pi("fib10", fib(10));
    pi("fib15", fib(15));
    pi("fib20", fib(20));
    pi("gcd1", gcd(48, 36));
    pi("gcd2", gcd(17, 5));
    pi("gcd3", gcd(1071L, 462L));
    pi("sum100", sum_to(100));
    pi("depth500", depth_sum(500));
    pi("ack", ackermann(2, 3));
    pi("ack2", ackermann(3, 3));
    pi("slen", str_len_recur("recursion!"));
    pi("pow10", pow2(10));
    pi("pow16", pow2(16));
    return 0;
}
