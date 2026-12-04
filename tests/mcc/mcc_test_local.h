/* local include used by pp_include_local.c: exercises #include "..." with
 * guards and macros */
#ifndef MCC_TEST_LOCAL_H
#define MCC_TEST_LOCAL_H

static const int mcc_test_value = 33;

static int mcc_test_helper(int x) {
    return x + mcc_test_value;
}

#define MCC_TEST_GUARD_MACRO 7

#endif /* MCC_TEST_LOCAL_H */
