/* while loops with continue: increment placement matters */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int i = 0;
    int sum = 0;
    while (i < 10) {
        i++;
        if (i % 2 == 0)
            continue;
        sum += i;
    }
    pi("oddsum", sum);
    pi("i", i);

    /* continue at loop end: must re-test condition */
    int n = 0;
    int count = 0;
    while (n < 5) {
        n++;
        if (n % 2 == 1)
            continue;
        count++;
    }
    pi("evens", count);

    /* continue in while(1) with explicit break */
    i = 0;
    int total = 0;
    while (1) {
        i++;
        if (i > 7)
            break;
        if (i == 3)
            continue;
        total += i;
    }
    pi("total", total);
    pi("iters", i);

    /* nested while with continue in inner only */
    int a = 0, b;
    int acc = 0;
    while (a < 3) {
        a++;
        b = 0;
        while (b < 5) {
            b++;
            if (b == 2)
                continue;
            acc += a * 10 + b;
        }
    }
    pi("nested", acc);

    /* continue before complex tail work */
    int values = 0;
    i = 0;
    while (i < 100) {
        i++;
        if (i % 7 != 0)
            continue;
        values++;
    }
    pi("by7", values);

    /* continue with condition re-evaluated: no infinite loop */
    int k = 10;
    int steps = 0;
    while (k > 0) {
        k -= 3;
        steps++;
        if (k == 4)
            continue;
        steps += 10;
    }
    pi("steps", steps);
    return 0;
}
