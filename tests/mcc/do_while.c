/* do-while loops: body always runs once, continue targets the condition */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int i = 0;
    do {
        pi("iter", i);
        i++;
    } while (i < 3);
    pi("after", i);

    /* false condition: body executes exactly once */
    int runs = 0;
    do {
        runs++;
    } while (0);
    pi("once", runs);

    /* do-while with continue: jumps to condition check */
    i = 0;
    int sum = 0;
    do {
        i++;
        if (i % 2 == 0)
            continue;
        sum += i;
    } while (i < 6);
    pi("sum", sum);
    pi("i2", i);

    /* nested do-while */
    int a = 0;
    int acc = 0;
    do {
        int b = 0;
        do {
            b++;
            if (b == 3)
                continue;
            acc += b;
        } while (b < 5);
        a++;
    } while (a < 2);
    pi("nested", acc);

    /* do-while with break */
    int guard = 0;
    do {
        guard++;
        if (guard == 4)
            break;
    } while (guard < 100);
    pi("break4", guard);

    /* do-while(false) with continue: continue jumps to while(0) -> exits */
    int c = 0;
    do {
        c++;
        continue;
    } while (0);
    pi("cont_once", c);

    /* countdown style */
    int n = 10;
    int steps = 0;
    do {
        n /= 2;
        steps++;
    } while (n > 0);
    pi("halvings", steps);
    pi("n_final", n);
    return 0;
}
