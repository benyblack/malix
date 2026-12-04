/* calloc zeroing and realloc growth/shrink semantics */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* calloc returns zeroed memory */
    int *z = (int *)calloc(10, sizeof(int));
    pi("z1", z[0] + z[9]);
    int i;
    int allzero = 1;
    for (i = 0; i < 10; i++) {
        if (z[i] != 0) {
            allzero = 0;
        }
    }
    pi("z2", allzero);
    for (i = 0; i < 10; i++) {
        z[i] = i * 3;
    }
    pi("z3", z[3] + z[7]);

    /* realloc grow: data preserved */
    int *g = (int *)realloc(z, 20 * sizeof(int));
    pi("g1", g[3] + g[7]);
    for (i = 10; i < 20; i++) {
        g[i] = i * 3;
    }
    int sum = 0;
    for (i = 0; i < 20; i++) {
        sum += g[i];
    }
    pi("g2", sum);

    /* realloc(NULL, n) behaves like malloc */
    char *n = (char *)realloc(0, 32);
    pi("n1", (long)(n != 0));
    strcpy(n, "fresh");
    printf("n=%s\n", n);

    /* realloc shrink: prefix preserved */
    char *s = (char *)realloc(n, 8);
    printf("s=%s\n", s);
    pi("s2", (long)strlen(s));

    /* realloc to same or smaller sizes repeatedly */
    char *r = (char *)malloc(8);
    strcpy(r, "1234567");
    int ok = 1;
    int sz;
    for (sz = 16; sz <= 64; sz *= 2) {
        r = (char *)realloc(r, (unsigned long)sz);
        if (strncmp(r, "1234567", 7) != 0) {
            ok = 0;
        }
    }
    pi("r", ok);
    free(r);
    free(g);
    pi("end", 1);
    return 0;
}
