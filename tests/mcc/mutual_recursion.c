/* mutual recursion and forward-declared helpers */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static int is_even(int n);
static int is_odd(int n);

static int is_even(int n) {
    if (n == 0)
        return 1;
    return is_odd(n - 1);
}

static int is_odd(int n) {
    if (n == 0)
        return 0;
    return is_even(n - 1);
}

/* three-way mutual recursion */
static int a_fn(int n);
static int b_fn(int n);
static int c_fn(int n);

static int a_fn(int n) {
    if (n <= 0) return 1;
    return 2 + b_fn(n - 1);
}

static int b_fn(int n) {
    if (n <= 0) return 10;
    return 1 + c_fn(n - 1);
}

static int c_fn(int n) {
    if (n <= 0) return 100;
    return a_fn(n - 1);
}

/* mutually recursive huffman-like tree walk on an array */
static int pick_a(const int *v, int i, int n);
static int pick_b(const int *v, int i, int n);

static int pick_a(const int *v, int i, int n) {
    if (i >= n)
        return 0;
    if (v[i] % 2 == 0)
        return v[i] + pick_b(v, i + 1, n);
    return pick_a(v, i + 1, n);
}

static int pick_b(const int *v, int i, int n) {
    if (i >= n)
        return 0;
    if (v[i] % 2 == 1)
        return v[i] * 2 + pick_a(v, i + 1, n);
    return pick_b(v, i + 1, n);
}

int main(void) {
    pi("even10", is_even(10));
    pi("even9", is_even(9));
    pi("odd1", is_odd(1));
    pi("odd40", is_odd(40));
    pi("a", a_fn(5));
    pi("b", b_fn(5));
    pi("c", c_fn(5));
    int v[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    pi("pa", pick_a(v, 0, 8));
    pi("pb", pick_b(v, 0, 8));
    return 0;
}
