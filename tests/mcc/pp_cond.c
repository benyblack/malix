/* preprocessor conditionals: #if/#ifdef/#ifndef/#elif/#else with defined() */
#include <ulibc.h>

#define FEAT_A 1
#define FEAT_B 0
#define FEAT_C 2
/* FEAT_D undefined */
#define USELESS_1

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

#if FEAT_A
#define MODE 1
#else
#define MODE 0
#endif

#if FEAT_B
#error FEAT_B must stay 0
#endif

#if !defined(FEAT_D)
#define HAVE_D 0
#else
#define HAVE_D 1
#endif

#if defined(FEAT_A) && defined(FEAT_C)
#define COMBO (100 + FEAT_C)
#endif

#if FEAT_C == 2
#define GRADE 20
#elif FEAT_C == 1
#define GRADE 10
#else
#define GRADE 0
#endif

#if GRADE >= 20
#if FEAT_A
#define FINAL (GRADE + 1)
#else
#define FINAL GRADE
#endif
#endif

#if 0
#error never happens
#elif 1
#define ELIF_HIT 7
#else
#define ELIF_HIT 0
#endif

#ifndef FEAT_A
#error FEAT_A should be defined
#endif

#ifndef FEAT_D
#define FEAT_D_DEFAULTED 9
#endif

#ifdef USELESS_1
#define USELESS_2 3
#endif

/* arithmetic in #if: hex, octal, unary minus, comparisons, logical ops */
#if 0x10 == 16
#define H1 1
#endif
#if 010 == 8
#define H2 1
#endif
#if -1 < 0
#define H3 1
#endif
#if (2 + 3) * 2 == 10 && 1 || 0
#define H4 1
#endif
#if 4 / 2 == 2 && 5 % 3 == 2
#define H5 1
#endif
#if (!defined(NOT_THERE)) && defined(FEAT_A)
#define H6 1
#endif

int main(void) {
    pi("mode", MODE);
    pi("have_d", HAVE_D);
    pi("combo", COMBO);
    pi("grade", GRADE);
    pi("final", FINAL);
    pi("elif", ELIF_HIT);
    pi("dflt", FEAT_D_DEFAULTED);
    pi("useless", USELESS_2);
    pi("h1", H1);
    pi("h2", H2);
    pi("h3", H3);
    pi("h4", H4);
    pi("h5", H5);
    pi("h6", H6);

    /* conditional code selection at function scope */
#if MODE
    pi("runtime", MODE * 10);
#else
    pi("runtime", -1);
#endif

    /* nested conditional with #ifdef inside #if */
#if defined(FEAT_A)
#ifdef FEAT_B
    pi("nest", FEAT_B);
#else
    pi("nest", -2);
#endif
#endif
    return 0;
}
