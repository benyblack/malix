/* arrays of pointers: to strings, to ints, to functions; jagged data */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static long f1(long x) {
    return x + 1;
}

static long f2(long x) {
    return x * 2;
}

static long f3(long x) {
    return x * x;
}

static int g1 = 10;
static int g2 = 20;
static int g3 = 30;

int main(void) {
    /* array of string pointers */
    const char *names[4];
    names[0] = "alpha";
    names[1] = "beta";
    names[2] = "gamma";
    names[3] = "delta";
    int i;
    int lens = 0;
    for (i = 0; i < 4; i++) {
        lens += (int)strlen(names[i]);
    }
    pi("lens", lens);
    printf("n1=%s\n", names[1]);
    pi("cmp", strcmp(names[0], "alpha") == 0);

    /* static initialized table of strings */
    static const char *colors[3] = {"red", "green", "blue"};
    for (i = 0; i < 3; i++) {
        printf("c%d=%s\n", i, colors[i]);
    }
    pi("clen", (long)(strlen(colors[0]) + strlen(colors[1]) + strlen(colors[2])));

    /* array of pointers to variables */
    int *ptrs[3];
    ptrs[0] = &g1;
    ptrs[1] = &g2;
    ptrs[2] = &g3;
    pi("p", *ptrs[0] + *ptrs[1] + *ptrs[2]);
    *ptrs[1] += 5;
    pi("p2", g2);
    int local = 7;
    ptrs[0] = &local;
    *ptrs[0] = 99;                   /* same effect via single deref */
    pi("p3", local);

    /* array of pointers into a buffer (jagged offsets) */
    char buf[16];
    strcpy(buf, "abc:def:ghi");
    char *fields[3];
    fields[0] = buf;
    fields[1] = buf + 4;
    fields[2] = buf + 8;
    printf("f=%s|%s|%s\n", fields[0], fields[1], fields[2]);
    fields[1][0] = 'D';
    printf("f=%s\n", buf);

    /* array of function pointers */
    long (*fns[3])(long) = {f1, f2, f3};
    long acc = 0;
    for (i = 0; i < 3; i++) {
        acc += fns[i](i + 3);
    }
    pi("fns", acc);
    pi("fnsz", (long)sizeof(fns));
    pi("fnsz1", (long)sizeof(fns[0]));

    /* pointers into 2D rows */
    int grid[2][2] = {{1, 2}, {3, 4}};
    int *rows[2];
    rows[0] = grid[0];
    rows[1] = grid[1];
    pi("grid", rows[0][1] * 100 + rows[1][0] * 10 + rows[1][1]);
    return 0;
}
