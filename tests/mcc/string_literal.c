/* string literals: identity, concatenation, escapes, indexing */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    /* adjacent string literal concatenation */
    printf("cat=%s\n", "hello, " "world");
    printf("cat=%s\n", "a" "b" "c" "d");
    pi("catlen", (long)strlen("one" "two"));

    /* escapes in literals */
    pi("tab", '\t');
    pi("in_str", (long)strlen("a\tb\nc"));
    printf("nl=[%s]\n", "l1\nl2");
    printf("bs=[%s]\n", "back\\slash");
    printf("q=[%s]\n", "quote\"inside");
    pi("hex_in", (long)strlen("\x41\x42\x43"));

    /* indexing literals */
    const char *s = "index";
    pi("i0", s[0]);
    pi("i4", s[4]);
    pi("i5", s[5]);
    pi("star", *s);

    /* empty and short strings */
    pi("empty", (long)strlen(""));
    pi("empty2", (long)sizeof(""));
    pi("one", (long)sizeof("x"));

    /* literal in expression */
    pi("eq", strcmp("same", "same") == 0);
    pi("ne", strcmp("same", "same!") == 0);
    pi("prefix", strncmp("prefix", "pre", 3) == 0);

    /* strchr on literals */
    const char *hit = strchr("find the needle", 'n');
    pi("hit", (long)(hit - "find the needle"));
    pi("hitchar", *hit);
    const char *miss = strchr("find", 'z');
    pi("miss", (long)(miss == 0));

    /* literal pointers used in tables */
    static const char *msgs[2] = {"ok", "fail"};
    printf("m0=%s m1=%s\n", msgs[0], msgs[1]);
    pi("both", (long)(strlen(msgs[0]) + strlen(msgs[1])));

    /* same literal twice: both index 0 chars identical */
    const char *a = "dup";
    const char *b = "dup";
    pi("dup", (long)(a[0] == b[0] && strcmp(a, b) == 0));

    /* string containing percent and braces for printf passthrough */
    printf("lit=%s\n", "100%% and {} braces");
    pi("esc_q", (long)strlen("\?\'\""));
    /* long literal */
    pi("long", (long)strlen("The quick brown fox jumps over the lazy dog"));
    return 0;
}
