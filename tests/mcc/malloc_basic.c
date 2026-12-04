/* malloc/free: basic patterns, reuse, alignment */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    void *p1 = malloc(100);
    pi("n1", (long)(p1 != 0));
    pi("a1", (long)(((unsigned long)p1 & 7UL) == 0)); /* well aligned */
    memset(p1, 7, 100);
    unsigned char *b1 = (unsigned char *)p1;
    pi("v1", b1[0] + b1[50] + b1[99]);
    free(p1);

    /* successive allocations do not alias the live one */
    void *p2 = malloc(8);
    void *p3 = malloc(8);
    pi("d1", (long)(p2 != p3));
    memset(p2, 1, 8);
    memset(p3, 2, 8);
    unsigned char *b2 = (unsigned char *)p2;
    unsigned char *b3 = (unsigned char *)p3;
    pi("d2", b2[0] + b3[0]);
    free(p2);
    free(p3);

    /* many small allocations stay independent */
    char *slots[8];
    int i;
    for (i = 0; i < 8; i++) {
        slots[i] = (char *)malloc(16);
        strcpy(slots[i], "slot");
        slots[i][4] = (char)('0' + i);
        slots[i][5] = '\0';
    }
    int ok = 1;
    for (i = 0; i < 8; i++) {
        if (slots[i][4] != (char)('0' + i)) {
            ok = 0;
        }
    }
    pi("ok", ok);
    for (i = 0; i < 8; i++) {
        free(slots[i]);
    }

    /* malloc sizes: 1 byte, big block */
    char *tiny = (char *)malloc(1);
    *tiny = 'z';
    pi("t", *tiny);
    free(tiny);
    long *wide = (long *)malloc(64 * sizeof(long));
    memset(wide, 0, 64 * sizeof(long));
    int k;
    for (k = 0; k < 64; k++) {
        wide[k] = k * 2;
    }
    long wsum = 0;
    for (k = 0; k < 64; k++) {
        wsum += wide[k];
    }
    pi("w", wsum);
    free(wide);
    pi("end", 1);
    return 0;
}
