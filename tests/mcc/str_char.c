/* strchr, strcpy, strncpy, strcat, atoi */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* strchr */
    const char *s = "hello, world";
    const char *h = strchr(s, 'o');
    pi("h1", (long)(h - s));
    h = strchr(h + 1, 'o');
    pi("h2", (long)(h - s));
    pi("h3", (long)(strchr(s, 'z') == 0));
    pi("h4", (long)(strchr(s, 'h') == s));
    /* strchr for the terminator returns pointer to NUL */
    h = strchr(s, '\0');
    pi("h5", (long)(h - s));
    pi("h6", *h);
    pi("h7", (long)(strchr("AAA", 'A') - "AAA"));
    /* searching for a value beyond char range: 300 & 0xFF */
    h = strchr("abc", 300);
    pi("h8", (long)(h == 0));

    /* strcpy: returns destination, copies NUL */
    char dst[16];
    char *r = strcpy(dst, "copied");
    printf("d=%s\n", dst);
    pi("r1", (long)(r == dst));
    pi("r2", (long)strlen(dst));
    char dst2[8];
    strcpy(dst2, "");
    pi("r3", (long)strlen(dst2));

    /* strncpy: pads with NUL when src shorter */
    char pad[10];
    strncpy(pad, "abc", 10);
    pi("p1", (long)strlen(pad));
    pi("p2", pad[5]);
    pi("p3", pad[9]);
    /* strncpy truncates without NUL when src longer than n */
    char trunc[4];
    strncpy(trunc, "abcdef", 3);
    trunc[3] = '\0';
    printf("t=%s\n", trunc);
    /* strncpy with n = exact length */
    char exact[4];
    strncpy(exact, "xyz", 4);
    printf("x=%s\n", exact);
    pi("x3", exact[3]);
    strncpy(exact, "xyz", 3);
    pi("x3b", exact[3]);             /* not written this time */
    pi("x0", exact[0]);
    pi("x1", exact[1]);
    pi("x2", exact[2]);

    /* strcat */
    char cat[24];
    strcpy(cat, "one");
    strcat(cat, "-two");
    strcat(cat, "-three");
    printf("cat=%s\n", cat);
    pi("catlen", (long)strlen(cat));
    char empty[8] = "";
    strcat(empty, "x");
    pi("e", empty[0]);

    /* atoi */
    pi("a1", atoi("42"));
    pi("a2", atoi("-17") < 0);
    pi("a3", atoi("0"));
    pi("a4", atoi("+5"));
    pi("a5", atoi("  99"));
    pi("a6", atoi("12abc"));
    pi("a7", atoi("abc"));
    pi("a8", atoi("-2147483648"));
    pi("a9", atoi("2147483647"));
    return 0;
}
