/* #include of a local header plus system headers from the sysroot */
#include <ulibc.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "mcc_test_local.h"

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    pi("fromlocal", mcc_test_value);
    pi("fromfn", mcc_test_helper(21));

    /* fixed-width types from <stdint.h> */
    int8_t i8 = -100;
    uint8_t u8 = 200;
    int16_t i16 = -30000;
    uint16_t u16 = 60000;
    int32_t i32 = -2000000000;
    uint32_t u32 = 4000000000u;
    int64_t i64 = -5000000000LL;
    uint64_t u64 = 18000000000000000000ULL;
    pi("i8", (long)i8);
    pi("u8", (long)u8);
    pi("i16", (long)i16);
    pi("u16", (long)u16);
    pi("i32", (long)i32);
    printf("u32=%lu\n", (unsigned long)u32);
    printf("i64=%lld\n", i64);
    printf("u64=%llu\n", (unsigned long long)u64);

    /* limits macros */
    printf("max8=%ld\n", (long)INT8_MAX);
    printf("min32=%ld\n", (long)INT32_MIN);
    printf("maxu32=%lu\n", (unsigned long)UINT32_MAX);
    printf("max64=%lld\n", INT64_MAX);
    printf("maxu64=%llu\n", (unsigned long long)UINT64_MAX);

    /* bool and size_t */
    bool b = true;
    pi("b", b);
    pi("b2", !b);
    size_t sz = sizeof(long);
    pi("sz", (long)sz);
    size_t big = (size_t)-1;
    printf("big=%lu\n", (unsigned long)big);
    pi("sizeof_size_t", (long)sizeof(size_t));

    /* NULL from stddef */
    void *np = NULL;
    pi("null", (long)(np == 0));
    pi("null2", (long)(NULL == (char *)0));

    /* local header twice: include guard works, macros unchanged */
    pi("twice", MCC_TEST_GUARD_MACRO + mcc_test_value);

    /* arithmetic across width classes */
    pi("mix", (long)(i8 + i16 + 1));
    pi("mix2", (long)(u8 + u16));
    printf("mix3=%lu\n", (unsigned long)(u32 + u32));
    pi("cast", (long)(int8_t)300);
    pi("cast2", (long)(uint16_t)-5);
    return 0;
}
