/* goto: forward and backward jumps across blocks, labels, retry loops */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* forward goto skipping code */
    int x = 1;
    goto skip;
    x = 100;
    pi("never", x);
skip:
    pi("skipped", x);

    /* backward goto: retry loop */
    int tries = 0;
    int ok = 0;
    int attempt = 1;
retry:
    tries++;
    if (attempt == 2 || attempt == 5) {
        ok++;
        attempt++;
        if (attempt <= 5)
            goto retry;
    } else {
        attempt++;
        if (attempt <= 5)
            goto retry;
    }
    pi("tries", tries);
    pi("ok", ok);

    /* goto out of nested loops */
    int i, j;
    int product = 1;
    for (i = 1; i <= 5; i++) {
        for (j = 1; j <= 5; j++) {
            product *= i * j;
            if (product > 500)
                goto out;
        }
    }
out:
    pi("product", product);
    pi("at", i * 10 + j);

    /* goto into a loop body? (legal only within function; skip that) */
    /* sequential labels */
    int state = 0;
    goto three;
one:
    state += 1;
    goto done;
two:
    state += 2;
    goto one;
three:
    state += 3;
    goto two;
done:
    pi("state", state);

    /* goto inside if inside loop */
    int sum = 0;
    for (i = 0; i < 20; i++) {
        if (i * i > 50)
            goto found;
        sum += i;
    }
found:
    pi("sum", sum);
    pi("i", i);

    /* label at the very end of a function body (jump to it) */
    goto tail;
    pi("nope", 0);
tail:
    pi("tail", 1);
    return 0;
}
