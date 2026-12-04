/* object-like macros: constants, strings, expressions, nesting */
#include <ulibc.h>

#define ZERO 0
#define ONE 1
#define TEN 10
#define NEG -5
#define BIG 1000000L
#define HEXV 0xDEAD
#define OCTV 0777
#define CHARV 'x'
#define STRV "object macro"
#define STRQ "quo\"ted"
#define TWO (ONE + ONE)
#define FOUR (TWO * TWO)
#define HUNDRED (TEN * TEN)
#define NESTED FOUR
#define SPACED    42
#define EXPR ((1 + 2) * (3 + 4))

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int table[TEN];

int main(void) {
    pi("one", ONE);
    pi("ten", TEN);
    pi("neg", NEG);
    pi("big", BIG);
    pi("hex", HEXV);
    pi("oct", OCTV);
    pi("char", CHARV);
    printf("str=%s\n", STRV);
    printf("strq=%s\n", STRQ);
    pi("two", TWO);
    pi("four", FOUR);
    pi("hundred", HUNDRED);
    pi("nested", NESTED);
    pi("spaced", SPACED);
    pi("expr", EXPR);
    pi("zero", ZERO);

    /* macros in expressions and array indexing */
    int arr[TEN];
    int i;
    for (i = ZERO; i < TEN; i++) {
        arr[i] = i * TWO;
    }
    pi("arr", arr[TEN - ONE]);
    pi("sz", (long)sizeof(table));
    pi("sz2", (long)sizeof(arr) / (long)sizeof(arr[0]));

    /* macros with arithmetic in comparisons and conditions */
    if (TWO + TWO == FOUR) {
        pi("cmp", 1);
    }
    switch (TEN / TWO) {
    case FOUR + ONE:
        pi("sw", 5);
        break;
    default:
        pi("sw", 0);
        break;
    }

    /* macro in macro argument position */
    pi("arg", FOUR * HUNDRED);
    printf("arg=%s %ld\n", STRV, (long)FOUR);

    /* object macro expanding to a call suffix */
#define CALL pi("callmac", 77)
    CALL;
    pi("end", ZERO);
    return 0;
}
