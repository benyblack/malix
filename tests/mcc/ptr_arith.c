/* pointer arithmetic: ++/--, +/-n, differences, multi-level addressing */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    int arr[10];
    int i;
    for (i = 0; i < 10; i++) {
        arr[i] = i * i;
    }

    /* *p++ walking */
    int *p = arr;
    int sum = 0;
    while (p < arr + 10) {
        sum += *p++;
    }
    pi("sum", sum);

    /* p + n and n + p and indexing from offset base */
    p = arr + 3;
    pi("at3", *p);
    pi("p2", *(p + 2));
    pi("p2b", p[2]);
    pi("back", *(p - 2));
    pi("rev", 5 [arr]);              /* unusual but valid: arr[5] */

    /* pointer difference */
    pi("diff", (long)(arr + 9 - p));
    pi("diff2", (long)(p - arr));

    /* ++/-- on pointer */
    int *q = arr;
    q++;
    ++q;
    pi("q", *q);
    q--;
    pi("q2", *q);
    pi("q3", *--q);
    pi("q4", *q);

    /* long pointer arithmetic over long array */
    long larr[5] = {0L, 10L, 20L, 30L, 40L};
    long *lp = larr + 4;
    pi("l4", *lp);
    lp -= 3;
    pi("l1", *lp);
    pi("ldiff", (long)(lp - larr));

    /* char pointer stepping */
    char buf[24];
    strcpy(buf, "step.by.step");
    char *cp = buf;
    int dots = 0;
    while (*cp) {
        if (*cp == '.')
            dots++;
        cp++;
    }
    pi("dots", dots);
    pi("atend", (long)(cp - buf));

    /* pointer to struct member arithmetic */
    struct P {
        int a;
        long b;
        char c;
    };
    struct P ps[4];
    struct P *sp = ps;
    pi("ssize", (long)(sizeof(struct P)));
    pi("sstep", (long)((char *)(sp + 1) - (char *)sp));
    pi("slast", (long)((char *)&ps[3] - (char *)&ps[0]));
    (&ps[2])->b = 77;
    pi("s2", ps[2].b);
    pi("s2addr", (long)((&ps[2]) - ps));

    /* void* round trip */
    void *vp = &arr[5];
    pi("void", *(int *)vp);
    pi("void2", (long)(((int *)vp) - arr));
    return 0;
}
