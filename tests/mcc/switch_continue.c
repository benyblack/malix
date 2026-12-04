/* switch inside loops with continue/break: stack discipline under switch */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* continue inside switch inside loop */
    int i;
    int sum = 0;
    for (i = 0; i < 10; i++) {
        switch (i % 3) {
        case 0:
            continue;
        case 1:
            sum += 1;
            break;
        case 2:
            sum += 2;
            break;
        }
        sum += 100;                  /* must not run for case 0 */
    }
    pi("sum", sum);

    /* same with while */
    i = 0;
    int wsum = 0;
    while (i < 8) {
        i++;
        switch (i & 1) {
        case 0:
            continue;
        default:
            wsum += i;
            break;
        }
        wsum += 1000;
    }
    pi("wsum", wsum);

    /* break inside switch must not exit the loop */
    int count = 0;
    for (i = 0; i < 6; i++) {
        switch (i) {
        case 2:
            break;
        case 4:
            count += 40;
            break;
        default:
            count += 1;
        }
        count += 100;
    }
    pi("count", count);

    /* continue with values pushed before the switch */
    int acc = 0;
    for (i = 1; i <= 5; i++) {
        int doubled = i * 2;
        int tri = i * 3;
        switch (i) {
        case 3:
            continue;
        default:
            break;
        }
        acc += doubled + tri;
    }
    pi("acc", acc);

    /* nested loops, switch in inner, continue outer via depth */
    int grid = 0;
    int a, b;
    for (a = 0; a < 3; a++) {
        for (b = 0; b < 3; b++) {
            switch ((a + b) % 3) {
            case 0:
                continue;
            case 1:
                grid += 1;
                break;
            default:
                grid += 10;
                break;
            }
            grid += 100;
        }
    }
    pi("grid", grid);

    /* switch inside loop with break statement after switch */
    int steps = 0;
    for (i = 0; i < 4; i++) {
        switch (i) {
        case 1:
            steps += 1;
            break;
        default:
            steps += 2;
        }
        if (i == 2)
            continue;
        steps += 50;
    }
    pi("steps", steps);
    return 0;
}
