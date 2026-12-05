/* __asm__: the statements the kernel is written with, run for their
 * results.  Operands are read ("r"), written ("=r", "=&r") and read and
 * written ("+r", "+&r"); "%2" names an x register and "%w2" a w register;
 * numeric labels belong to one statement; memory, the flags and registers
 * that carry no operand are clobbered. */
#include <ulibc.h>
#include <stdint.h>
#include <stddef.h>

/* the spin lock of kernel/spinlock.c, as it stands there */
static volatile uint32_t locked;

static int lock(void) {
    uint32_t tmp = 0;
    uint32_t status = 0;
    __asm__ volatile("sevl\n\t"
                     "1:\n\t"
                     "wfe\n\t"
                     "2:\n\t"
                     "ldaxr %w0, [%2]\n\t"
                     "cbnz %w0, 1b\n\t"
                     "stlxr %w1, %w3, [%2]\n\t"
                     "cbnz %w1, 2b\n\t"
                     : "=&r"(tmp), "=&r"(status)
                     : "r"(&locked), "r"(1U)
                     : "memory");
    return (int)tmp + (int)status;
}

static void unlock(void) {
    __asm__ volatile("stlr wzr, [%0]\n\tsev\n\t" :: "r"(&locked) : "memory");
}

/* an exchange on one word: a loop of two labels that turns until it succeeds */
static uint32_t xchg(volatile uint32_t *p, uint32_t v) {
    uint32_t old = 0;
    uint32_t st = 0;
    __asm__ volatile("1:\n\t"
                     "ldaxr %w0, [%2]\n\t"
                     "stlxr %w1, %w3, [%2]\n\t"
                     "cbnz %w1, 1b\n\t"
                     : "=&r"(old), "=&r"(st)
                     : "r"(p), "r"(v)
                     : "memory");
    return old;
}

/* the kernel reads the physical counter, cntpct_el0, which a user process
 * may not read; the virtual one is the same to this test */
static uint64_t ticks(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static uint64_t frequency(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static uint32_t add32(uint32_t a, uint32_t b) {
    uint32_t r;
    __asm__("add %w0, %w1, %w2" : "=r"(r) : "r"(a), "r"(b));
    return r;
}

static int32_t inc32(int32_t a) {
    __asm__ volatile("add %w0, %w0, #1" : "+r"(a));
    return a;
}

static uint64_t add64(uint64_t a) {
    __asm__ volatile("add %0, %0, #5;\n\tnop" : "+r"(a));
    return a;
}

/* eight operands: the output and all seven inputs in registers of their own */
static uint32_t eight(uint32_t a, uint32_t b, uint32_t c, uint32_t d,
                      uint32_t e, uint32_t f, uint32_t g) {
    uint32_t r;
    __asm__("add %w0, %w1, %w2\n\t"
            "sub %w0, %w0, %w3\n\t"
            "eor %w0, %w0, %w4\n\t"
            "and %w0, %w0, %w5\n\t"
            "orr %w0, %w0, %w6\n\t"
            "bic %w0, %w0, %w7"
            : "=&r"(r) : "r"(a), "r"(b), "r"(c), "r"(d), "r"(e), "r"(f), "r"(g));
    return r;
}

/* a loop inside the statement: "2f" forward to the shift, "1b" back to the test */
static uint32_t popcount(uint32_t v) {
    uint32_t n = 0;
    __asm__ volatile("1:\n\t"
                     "tbz %w1, #0, 2f\n\t"
                     "add %w0, %w0, #1\n\t"
                     "2:\n\t"
                     "lsr %w1, %w1, #1\n\t"
                     "cbnz %w1, 1b"
                     : "+r"(n), "+r"(v) : : "cc");
    return n;
}

static unsigned calls;
static uint32_t three(void) {
    calls++;
    return 3;
}
static uint32_t four(void) {
    calls++;
    return 4;
}

/* operands that are calls: each is made once */
static uint32_t from_calls(void) {
    uint32_t r;
    __asm__ volatile("add %w0, %w1, %w2" : "=r"(r) : "r"(three()), "r"(four()));
    return r;
}

/* the flags the statement sets are gone when it ends */
static uint32_t higher(uint32_t a, uint32_t b) {
    uint32_t r;
    __asm__("cmp %w1, %w2\n\tcset %w0, hi" : "=r"(r) : "r"(a), "r"(b) : "cc");
    return r ? a : b;
}

/* Instructions of the .S files' repertoire that the kernel does not write,
 * run for their values: both go through one encoder */
static int32_t load_byte_w(const signed char *p) {
    int32_t v;
    __asm__ volatile("ldrsb %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}

static int32_t load_half_w(const int16_t *p) {
    int32_t v;
    __asm__ volatile("ldrsh %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}

static int64_t load_byte_x(const signed char *p) {
    int64_t v;
    __asm__ volatile("ldrsb %0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}

static int64_t load_half_x(const int16_t *p) {
    int64_t v;
    __asm__ volatile("ldrsh %0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}

static uint64_t widen(uint32_t x) {
    uint64_t r;
    __asm__("uxtw %0, %w1" : "=r"(r) : "r"(x));
    return r;
}

static uint32_t rotate(uint32_t x) {
    __asm__("ror %w0, %w0, #9" : "+r"(x));
    return x;
}

static uint32_t product(uint32_t a, uint32_t b) {
    uint32_t r;
    __asm__("mul %w0, %w1, %w2" : "=r"(r) : "r"(a), "r"(b));
    return r;
}

static uint64_t increment_if(uint64_t a, uint32_t c) {
    uint64_t r;
    __asm__("cmp %w2, #0\n\t"
            "cinc %0, %1, eq\n\t"
            "cinv %0, %0, ne\n\t"
            "cneg %0, %0, mi"
            : "=&r"(r) : "r"(a), "r"(c) : "cc");
    return r;
}

static uint32_t g_word;
static uint8_t g_byte;
static uint16_t g_half;
static uint64_t g_quad;
struct pair {
    uint32_t lo;
    uint32_t hi;
};
static struct pair g_pair;

static void store_word(uint32_t *p) {
    __asm__ volatile("mov %w0, #9" : "=r"(*p));
}

int main(void) {
    /* the lock, taken and left twice */
    locked = 0;
    int first = lock();
    unsigned held = (unsigned)locked;
    printf("lock %d %u\n", first, held);
    unlock();
    int second = lock();
    held = (unsigned)locked;
    printf("lock %d %u\n", second, held);
    unlock();
    printf("locked %u\n", (unsigned)locked);

    /* the counter runs at a rate; what it reads is a property, not a value */
    uint64_t f = frequency();
    uint64_t t1 = ticks();
    uint64_t t2 = ticks();
    printf("counter %d %d %d\n", f > 0, t1 <= t2, (t2 - t1) < 0x10000000UL);

    volatile uint32_t word = 7;
    unsigned old1 = xchg(&word, 99U);
    unsigned old2 = xchg(&word, 5U);
    printf("xchg %u %u %u\n", old1, old2, (unsigned)word);

    printf("add32 %u %u\n", add32(0xFFFFFFFFU, 2U), add32(1000U, 2000U));
    printf("inc32 %d %d\n", inc32(0x7FFFFFFF), inc32(-5));
    printf("add64 %u\n", (unsigned)add64(0xFFFFFFFFFFFFFFFFUL));
    printf("eight %u\n", eight(1U, 2U, 3U, 4U, 5U, 6U, 7U));
    printf("popcount %u %u %u %u\n", popcount(0U), popcount(0xFFFFFFFFU), popcount(0x10101U), popcount(0x80000000U));
    unsigned summed = from_calls();
    printf("calls %u %u\n", summed, (unsigned)calls);
    unsigned hi1 = higher(3U, 9U);
    unsigned hi2 = higher(9U, 3U);
    printf("higher %u %u\n", hi1, hi2);

    /* what a written operand may be: a global of each width, a member, a
     * place a pointer names, a local of each width */
    __asm__ volatile("mov %w0, #200" : "=r"(g_byte));
    __asm__ volatile("mov %w0, #40000" : "=r"(g_half));
    __asm__ volatile("mov %w0, #60000" : "=r"(g_word));
    __asm__ volatile("mov %0, #-1" : "=r"(g_quad));
    __asm__ volatile("mov %w0, #77" : "=r"(g_pair.hi));
    __asm__ volatile("mov %w0, #66" : "=r"(g_pair.lo));
    store_word(&g_word);
    signed char c = -3;
    short s = -300;
    int i = -70000;
    __asm__ volatile("add %w0, %w0, #1" : "+r"(c));
    __asm__ volatile("add %w0, %w0, #1" : "+r"(s));
    __asm__ volatile("add %w0, %w0, #1" : "+r"(i));
    __asm__ volatile("add %w0, %w0, #1; add %w0, %w0, #1" : "+r"(i));
    printf("widths %u %u %u %x %u %u %u\n", (unsigned)g_byte, (unsigned)g_half,
           (unsigned)g_word, (unsigned)(g_quad >> 16), (unsigned)g_pair.hi,
           (unsigned)g_pair.lo, (unsigned)c);
    printf("locals %d %d\n", (int)s, i);

    /* the spellings, a statement that reads and writes nothing, and the
     * clobbers that are nothing to a compiler */
    asm("nop");
    __asm__("nop");
    __asm("nop");
    __asm__ volatile("nop");
    __asm__ __volatile__("nop");
    __asm__ volatile("" ::: "memory");
    __asm__ volatile("nop // a comment of 100%%\n\tdsb sy\n\tdmb ishst\n\tisb\n\tyield"
                     ::: "memory", "cc", "x5", "x17");
    /* a cache line to the point of coherency, then a barrier and an event:
     * what a write makes visible with */
    __asm__ volatile("dc cvac, %0\n\tdsb sy\n\tsev\n\t" :: "r"(&g_word) : "memory");
    uint32_t k = 0;
    __asm__ volatile("mov %w0, #0" : "=r"(k));

    /* statements among the labels and jumps of the function: each has its
     * own "1:" */
    int again = 0;
back:
    __asm__ volatile("add %w0, %w0, #1\n\t1:\n\tnop" : "+r"(again));
    if (again < 3) {
        goto back;
    }
    int total = 0;
    for (int n = 0; n < 3; n++) {
        switch (n) {
        case 0:
            __asm__ volatile("mov %w0, #10" : "=r"(k));
            break;
        case 1:
            __asm__ volatile("1:\n\tmov %w0, #20" : "=r"(k));
            break;
        default:
            __asm__ volatile("mov %w0, #30" : "=r"(k));
            break;
        }
        total += (int)k;
    }
    printf("flow %d %d %u\n", again, total, (unsigned)k);

    /* the encoder's other instructions, for what they compute */
    static const signed char bytes[2] = {-2, 3};
    static const int16_t halves[2] = {-300, 400};
    printf("loads %d %d %d %d %d %d\n", load_byte_w(bytes), load_byte_w(bytes + 1), load_half_w(halves),
           load_half_w(halves + 1), (int)load_byte_x(bytes + 1), (int)load_half_x(halves));
    printf("bits %u %u %u %u\n", (unsigned)widen(0x80000001U), rotate(0x12345678U), rotate(1U),
           product(0x10000U, 0x10001U));
    uint64_t r1 = increment_if(10, 0);
    uint64_t r2 = increment_if(10, 1);
    uint64_t r3 = increment_if(0, 0);
    printf("cond %u %u %u\n", (unsigned)r1, (unsigned)r2, (unsigned)r3);
    return 0;
}
