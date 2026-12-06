/* shifts promote each operand to int first: a char or short from memory
 * is not shifted in its own narrow width */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static unsigned char bytes[4] = { 0x34, 0x12, 0xF0, 0x01 };
static unsigned short shorts[2] = { 0x1234, 0x8000 };
static signed char sbytes[2] = { -2, 100 };
struct S { unsigned char b; unsigned short h; };
static struct S s = { 0x12, 0xABCD };

int main(void) {
    pi("byte_shl4", (long)(bytes[1] << 4));                  /* 288 */
    pi("byte_shl8", (long)(bytes[1] << 8));                  /* 4608 */
    pi("byte_shl24", (long)(bytes[2] << 24));                /* 0xF0000000 as unsigned: -268435456 */
    pi("byte_shl24u", (long)((unsigned long)bytes[2] << 24)); /* 4026531840 */
    pi("byte_shr", (long)(bytes[2] >> 4));                   /* 15 */
    pi("short_shl", (long)(shorts[0] << 8));                 /* 0x123400 = 1193040 */
    pi("short_shl16", (long)(shorts[1] << 16));              /* 0x80000000 as unsigned */
    pi("short_shl16u", (long)((unsigned long)shorts[1] << 16)); /* 2147483648 */
    pi("short_shr", (long)(shorts[0] >> 4));                 /* 0x123 = 291 */
    pi("sbyte_shl", (long)(sbytes[0] << 4));                 /* -32 */
    pi("sbyte_shr", (long)(sbytes[0] >> 1));                 /* -1 */
    pi("sbyte_shr8", (long)(sbytes[1] >> 3));                /* 12 */
    pi("member_shl", (long)(s.b << 12));                     /* 0x12000 = 73728 */
    pi("member_shl2", (long)(s.h << 4));                     /* 0xABCD0 = 703696 */
    pi("member_shr", (long)(s.h >> 8));                      /* 0xAB = 171 */
    int sh = 12;
    pi("member_vshl", (long)(s.b << sh));                    /* 73728 */
    pi("const_shl", (long)((unsigned char)0x12 << 8));       /* 4608 */
    pi("paren_shl", (long)((unsigned char)(bytes[0] + 1) << 8)); /* 0x3500 = 13568 */
    pi("u32_shl", (long)(0x12345678u << 8));                 /* 0x34567800 = 878342144 */
    pi("u32_shl8_2", (long)((unsigned int)bytes[2] << 28));  /* 0xF0000000 unsigned = 4026531840 */
    pi("int_shl", (long)((int)bytes[2] << 28));              /* negative: -268435456 */
    return 0;
}
