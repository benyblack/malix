/* loop edge cases: empty bodies, continue as last statement, loop vars */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* empty loop body via ';' */
    int i = 0;
    while (i++ < 5)
        ;
    pi("empty_while", i);

    for (i = 0; i < 5; i++)
        ;
    pi("empty_for", i);

    /* empty braces with complex condition */
    int n = 0;
    while ((n += 2) < 10) {
    }
    pi("brace", n);

    /* continue as last statement of body */
    int sum = 0;
    for (i = 0; i < 8; i++) {
        if (i % 2)
            continue;
        sum += i;
        continue;
    }
    pi("sum", sum);

    /* for loop with only condition (side effect in body) */
    i = 7;
    for (; i > 0; i /= 2) {
        pi("halve", i);
    }

    /* loop with no condition variable change: break at 3 */
    int spins = 0;
    for (int k = 0;; k++) {
        spins++;
        if (k == 3)
            break;
    }
    pi("spins", spins);

    /* while with assignment in condition */
    int buf[6] = {9, 8, 7, 6, 5, 4};
    int idx = 0;
    int val;
    int got = 0;
    while ((val = buf[idx]) > 5) {
        got += val;
        idx++;
    }
    pi("got", got);
    pi("idx", idx);

    /* nested empty-ish loops with counter conditions */
    int a = 0;
    int b;
    while (a < 3) {
        b = 0;
        while (++b < 3)
            ;
        a += b;
    }
    pi("ab", a);

    /* infinite loop with return-free exit via break from switch */
    int guard = 0;
    for (;;) {
        guard++;
        switch (guard) {
        case 5:
            break;
        default:
            continue;
        }
        break;
    }
    pi("guard", guard);
    return 0;
}
