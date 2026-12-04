/* nested loops: break/continue interplay between levels */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* continue in outer, break in inner */
    int i, j;
    int trace = 0;
    for (i = 0; i < 5; i++) {
        if (i == 1)
            continue;
        for (j = 0; j < 5; j++) {
            if (j == 3)
                break;
            trace = trace * 10 + j;
        }
    }
    pi("trace", trace);

    /* triple nesting */
    int count = 0;
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            int k;
            for (k = 0; k < 3; k++) {
                count++;
                if (count == 13)
                    break;
            }
        }
    }
    pi("count", count);

    /* break only exits inner loop */
    int outer_hits = 0;
    for (i = 0; i < 10; i++) {
        for (j = 0; j < 10; j++) {
            if (j > 2)
                break;
        }
        outer_hits += j;             /* j == 3 after inner break */
    }
    pi("outer", outer_hits);

    /* while inside for with continue in both */
    int total = 0;
    for (i = 0; i < 6; i++) {
        if (i % 2 == 1)
            continue;
        j = 0;
        while (j < 6) {
            j++;
            if (j % 2 == 0)
                continue;
            total += i * 10 + j;
        }
    }
    pi("mixed", total);

    /* do-while nested in while */
    int a = 0;
    int acc = 0;
    while (a < 3) {
        int b = 0;
        do {
            b++;
            if (b == 2)
                break;
            acc += b;
        } while (b < 10);
        a++;
    }
    pi("dw", acc);

    /* early exit from deep nesting via flag */
    int found = -1;
    int grid[3][3];
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            grid[i][j] = i * 3 + j + 1;
        }
    }
    for (i = 0; i < 3 && found < 0; i++) {
        for (j = 0; j < 3; j++) {
            if (grid[i][j] == 7) {
                found = i * 10 + j;
                break;
            }
        }
    }
    pi("found", found);

    /* nested loops over chars */
    char c1, c2;
    int pairs2 = 0;
    for (c1 = 'a'; c1 < 'd'; c1++) {
        for (c2 = c1; c2 < 'd'; c2++) {
            pairs2++;
        }
    }
    pi("pairs2", pairs2);
    return 0;
}
