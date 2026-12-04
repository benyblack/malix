/* for loops: all clause shapes, continue, nested */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int i;
    int sum = 0;
    for (i = 0; i < 5; i++) {
        sum += i;
    }
    pi("sum", sum);
    pi("i", i);

    /* declaration in for-init */
    int prod = 1;
    for (int j = 1; j <= 6; j++) {
        prod *= j;
    }
    pi("fact6", prod);

    /* empty init and incr */
    i = 0;
    for (; i < 3;) {
        i++;
    }
    pi("i2", i);

    /* infinite for with break */
    int n = 0;
    for (;;) {
        n++;
        if (n == 5)
            break;
    }
    pi("inf", n);

    /* continue in for: incr clause still runs (critical) */
    int odds = 0;
    for (i = 0; i < 10; i++) {
        if (i % 2 == 0)
            continue;
        odds++;
    }
    pi("odds", odds);
    pi("i3", i);

    /* multiple expressions via comma */
    int a, b;
    int pairs = 0;
    for (a = 0, b = 8; a < b; a++, b--) {
        pairs++;
    }
    pi("pairs", pairs);
    pi("meet", a * 100 + b);

    /* nested for with break/continue */
    int total = 0;
    for (i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
            if (j == i)
                continue;
            if (j > i)
                break;
            total += i * 10 + j;
        }
    }
    pi("nested", total);

    /* loop var modified in body */
    int skipped = 0;
    for (i = 0; i < 10; i++) {
        if (i == 3) {
            i = 6;
            skipped++;
            continue;
        }
        skipped += 1;
    }
    pi("skip", skipped);
    pi("i4", i);

    /* reverse loop */
    int rev = 0;
    for (i = 9; i >= 0; i--) {
        rev = rev * 10 + (i % 10);
    }
    pi("rev", rev);

    /* long counter loop */
    long l;
    long lsum = 0;
    for (l = 1000000000000L; l < 1000000000010L; l++) {
        lsum += l % 1000;
    }
    pi("lsum", lsum);

    /* char loop counter */
    char c;
    int ccount = 0;
    for (c = 0; c < 100; c++) {
        if (c % 16 == 15)
            ccount++;
    }
    pi("ccount", ccount);

    /* unsigned counter */
    unsigned u;
    int ucount = 0;
    for (u = 0xfffffff0u; u > 8u; u += 3u) {
        ucount++;
    }
    pi("ucount", ucount);
    return 0;
}
