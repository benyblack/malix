/* printf conversions: %d %i %u %x %X %o %c %s %% with long-cast args */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    printf("d=%ld\n", (long)42);
    printf("d=%ld\n", (long)-42);
    printf("i=%ld\n", (long)0);
    printf("u=%lu\n", (unsigned long)4000000000u);
    printf("u=%lu\n", (unsigned long)1u);
    printf("x=%lx\n", (unsigned long)0xdeadbeefu);
    printf("x=%lx\n", (unsigned long)0u);
    printf("X=%lX\n", (unsigned long)0xCAFEBABEu);
    printf("o=%lo\n", (unsigned long)0755u);
    printf("o=%lo\n", (unsigned long)0u);
    printf("c=%c%c%c\n", 'a', 'b', 'c');
    printf("c=%c\n", 65);
    printf("c=%c\n", (char)0x7A);
    printf("s=%s\n", "string");
    printf("s=%s\n", "");
    printf("pct=100%%\n");
    printf("mix=%ld %s %c %lu\n", (long)7, "seven", '7', (unsigned long)7u);
    printf("neg=%ld hex=%lx\n", (long)-255, (unsigned long)(unsigned)-255);

    /* consecutive percent signs */
    printf("p2=%s %s\n", "%%", "%%"); /* prints %% literally */
    /* many args in one call: at most 8 total per call (see
     * printf_many_args.c for the 9-argument stack-passing case) */
    printf("many=%ld,%ld,%ld,%ld,%ld,%ld,%ld\n",
           1L, 2L, 3L, 4L, 5L, 6L, 7L);
    /* args computed from expressions */
    int a = 3;
    printf("expr=%ld\n", (long)(a * 100 + 1));
    printf("expr2=%ld\n", (long)strlen("computed"));
    /* same conversion repeatedly */
    printf("r=%ld r=%ld r=%ld\n", (long)a, (long)a + 1, (long)a + 2);
    /* %s with pointers to char arrays */
    char buf[10];
    strcpy(buf, "buffer");
    printf("buf=%s\n", buf);
    printf("buf2=%s\n", buf + 2);
    /* char values above 127 via %c */
    printf("hi=%c%c\n", (char)200, (char)255);
    pi("done", 1);
    return 0;
}
