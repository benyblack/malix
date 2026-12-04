/* static functions, forward declarations, prototypes, definitions */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

/* forward declarations with parameter names differing from the definition */
static long helper(int w, long x);
static int twice(int v);

/* prototype without parameter names */
static int no_names(int, int);

/* declaration repeated before definition */
static int twice(int v);

static long helper(int w, long x) {
    return w * 2 + x;
}

static int twice(int v) {
    return v + v;
}

static int no_names(int a, int b) {
    return a * 10 + b;
}

/* static function calling another static function defined later */
static int outer(int n);

static int inner(int n) {
    return n - 1;
}

static int outer(int n) {
    return inner(inner(n)) + 1;
}

/* static recursive function */
static int triangle(int n) {
    if (n <= 0)
        return 0;
    return n + triangle(n - 1);
}

/* void function with early return */
static void cond_print(int x) {
    if (x < 0) {
        printf("neg %ld\n", (long)x);
        return;
    }
    printf("pos %ld\n", (long)x);
}

/* function used only via pointer must still be emitted */
static int unused_directly(int x) {
    return x * 3;
}

int main(void) {
    pi("h", helper(3, 100));
    pi("t", twice(21));
    pi("nn", no_names(4, 5));
    pi("o", outer(10));
    pi("tri", triangle(7));
    cond_print(-5);
    cond_print(5);
    pi("chain", twice(twice(twice(1))));
    pi("mix", helper(twice(2), helper(1, 0)));
    int (*via_ptr)(int) = unused_directly;
    pi("ptr", via_ptr(5));
    return 0;
}
