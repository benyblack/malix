/* preprocessor miscellany: continuations, comments, directive spacing */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

/* line continuation in macro body */
#define CONT(a, b) ((a) * (b) \
                    + (a) \
                    - (b))
/* continued expression */
#define LONGSUM (1 + 2 \
                 + 3 + 4 \
                 + 5)

/* continued string literal via macro (adjacent literals joined later) */
#define TWO_PART "abc" \
                 "def"

/* comment inside a macro definition */
#define WITH_COMMENT (5 /* five */ + 1)

/* block comment spanning lines */
/* start
   more
   end */
#define AFTER_COMMENT 8

/* directive variants: spacing before #, spaces after # */
   #  define SPACED_DIRECTIVE 77

#define FUNC_C(x) (#x)

#if defined(MCC_TEST_NO_ERROR_GUARD)
#error should not trigger
#endif

#define GUARDED 1

#if defined(GUARDED)
#define GUARD_OK 1
#endif

int main(void) {
    pi("cont", CONT(6, 7));
    pi("longsum", LONGSUM);
    printf("twopart=%s\n", TWO_PART);
    pi("withc", WITH_COMMENT);
    pi("after", AFTER_COMMENT);
    pi("spaced", SPACED_DIRECTIVE);
    pi("guard", GUARD_OK);

    /* comment handling around strings: // inside a string must survive */
    printf("s=%s\n", "has // inside");
    printf("s=%s\n", "has /* inside");
    pi("strlen", (long)strlen("has // inside"));
    /* string after // comment on same line */
    pi("trail", 1); // comment at end of line
    /* comment between tokens */
    pi(/* tag */ "between", /* value */ 2);

    /* stringize */
    printf("fs=%s\n", FUNC_C(test));

    /* multi-line string content kept verbatim across continuation */
    printf("ml=%s\n", "line one \
continues here");
    pi("mllen", (long)strlen("line one \
continues here"));

    /* token pasting across continuation */
#define PASTE_ACROSS(a, b) a \
## b
    int PASTE_ACROSS(val, ue) = 12;
    pi("value", value);
    pi("end", 0);
    return 0;
}
