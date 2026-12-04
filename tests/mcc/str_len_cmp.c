/* strlen, strcmp, strncmp behaviour */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    pi("len0", (long)strlen(""));
    pi("len1", (long)strlen("a"));
    pi("len5", (long)strlen("hello"));
    pi("lenws", (long)strlen("  \t\n"));
    pi("lenesc", (long)strlen("\x01\x02\xff"));
    char buf[20];
    strcpy(buf, "dynamically");
    pi("lend", (long)strlen(buf));
    buf[7] = '\0';
    pi("lent", (long)strlen(buf));
    pi("lend2", (long)strlen(buf + 8));

    /* strcmp: sign and equality */
    pi("eq", strcmp("abc", "abc"));
    pi("lt", strcmp("abc", "abd") < 0);
    pi("gt", strcmp("abd", "abc") > 0);
    pi("pre", strcmp("abc", "abcd") < 0);
    pi("post", strcmp("abcd", "abc") > 0);
    pi("empty1", strcmp("", "a") < 0);
    pi("empty2", strcmp("a", "") > 0);
    pi("emptyeq", strcmp("", ""));
    pi("case", strcmp("Z", "a") < 0);
    pi("dig", strcmp("9", "10") > 0);
    pi("hineg", strcmp("\xff", "a") > 0);   /* char compare is unsigned */
    pi("vbuf", strcmp(buf, "dynamically") != 0);

    /* strncmp */
    pi("n3eq", strncmp("abcdef", "abcxyz", 3));
    pi("n4ne", strncmp("abcdef", "abcxyz", 4) < 0);
    pi("n0", strncmp("a", "b", 0));
    pi("nlong", strncmp("short", "shorter", 100) < 0);
    pi("nlong2", strncmp("shorter", "short", 100) > 0);
    pi("nempty", strncmp("", "", 5));
    pi("nbuf", strncmp(buf, "dynamically", 7));
    pi("npre", strncmp("prefix", "prefix999", 6));

    /* results used in arithmetic */
    int score = 0;
    score += strcmp("x", "x") == 0;
    score += strncmp("abc", "abd", 2) == 0;
    score += strlen("four") == 4;
    pi("score", score);
    return 0;
}
