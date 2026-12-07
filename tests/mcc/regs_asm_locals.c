/* __asm__ with local variables for operands: read and written ("+r"),
 * written ("=&r"), of narrow types through "%w", in loops with other values
 * live around, and with a memory clobber */
#include <ulibc.h>
#include <stdint.h>
#include <stddef.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static uint32_t shared;

int main(void) {
    long x = 5, y = 7, z = 9, out = 0;
    __asm__ volatile("add %0, %0, #3" : "+r"(x));
    __asm__ volatile("add %0, %0, %1" : "+r"(y) : "r"(z));
    __asm__ volatile("add %0, %1, #1" : "=&r"(out) : "r"(z));
    pi("xyz", x * 10000 + y * 100 + z * 10 + out);

    int i = 100;
    unsigned char uc = 250;
    short s = -300;
    uint32_t u = 0xffffffffu;
    __asm__ volatile("add %w0, %w0, #5" : "+r"(i));
    __asm__ volatile("add %w0, %w0, #1" : "+r"(uc));
    __asm__ volatile("sub %w0, %w0, #1" : "+r"(s));
    __asm__ volatile("add %w0, %w0, #2" : "+r"(u));
    pi("narrow", i * 1000000 + uc * 10000 + (s + 1000) * 10 + (long)(u % 5));

    for (int k = 0; k < 4; k++) {
        __asm__ volatile("sub %0, %0, #1" : "+r"(z));
        x += z;
        y = x * 2 + k;
        __asm__ volatile("add %w0, %w0, #1" : "+r"(i));
        __asm__ volatile("add %0, %0, %1" : "+r"(out) : "r"(y));
        pi("k", x * 1000 + y * 10 + z + i % 7 + out % 11);
    }
    pi("end", x + y + z + out + i + uc + s + (long)(u % 1000));

    /* the statement stores through a pointer of its own: memory is clobbered */
    uint32_t tmp = 0, status = 0;
    __asm__ volatile("mov %w0, #7\n\t"
                     "str %w0, [%1]"
                     : "=&r"(tmp)
                     : "r"(&shared)
                     : "memory");
    pi("shared", (long)shared * 10 + tmp);

    /* the exchange of kernel/spinlock.c: two outputs, a loop of one label */
    __asm__ volatile("1:\n\t"
                     "ldaxr %w0, [%2]\n\t"
                     "add %w0, %w0, #1\n\t"
                     "stlxr %w1, %w0, [%2]\n\t"
                     "cbnz %w1, 1b"
                     : "=&r"(tmp), "=&r"(status)
                     : "r"(&shared)
                     : "memory");
    pi("lock", (long)shared * 10 + status + tmp);

    /* a register clobbered that carries no operand, and plain values that
     * have to come through it */
    long keep = 1;
    for (int k = 0; k < 3; k++) {
        keep = keep * 3 + k;
        __asm__ volatile("mov x9, #0\n\t"
                         "add x10, x9, #4\n\t"
                         "add %0, %0, x10"
                         : "+r"(x)
                         :
                         : "x9", "x10", "cc", "memory");
        pi("keep", keep * 100 + x % 97);
    }
    return 0;
}
