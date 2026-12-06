/* __attribute__((aligned(N))): on a type, on global objects (after the
 * declarator or among the specifiers) and on a function; and noreturn */
#include <ulibc.h>
#include <stddef.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct rec { char c; int i; } __attribute__((aligned(16)));
struct __attribute__((aligned(32))) big { char c; };
struct __attribute__((packed, aligned(8))) pkt { char a; long b; char z; };

static char buf[13] __attribute__((aligned(64)));
static int  table[3] __attribute__((aligned(4096)));
__attribute__((aligned(64))) static long lead;
static struct rec recs[2] __attribute__((aligned(8)));

static int __attribute__((aligned(64))) aligned_fn(int x) { return x * 3; }

__attribute__((noreturn)) static void done(int code);

static void done(int code) { exit(code); }

int main(void) {
    pi("rec_size", (long)sizeof(struct rec));                     /* 16 */
    pi("rec_align", (long)_Alignof(struct rec));                  /* 16 */
    pi("rec_i", (long)offsetof(struct rec, i));                   /* 4 */
    pi("big_size", (long)sizeof(struct big));                     /* 32 */
    pi("pkt_size", (long)sizeof(struct pkt));                     /* 16 */
    pi("pkt_b", (long)offsetof(struct pkt, b));                   /* 1 */
    pi("pkt_align", (long)_Alignof(struct pkt));                  /* 8 */
    pi("buf_align", (long)((unsigned long)buf & 63));             /* 0 */
    pi("table_align", (long)((unsigned long)table & 4095));       /* 0 */
    pi("lead_align", (long)((unsigned long)&lead & 63));          /* 0 */
    pi("recs_align", (long)((unsigned long)recs & 7));            /* 0 */
    pi("fn_align", (long)((unsigned long)aligned_fn & 63));       /* 0 */
    pi("fn_value", aligned_fn(5));                                /* 15 */
    struct rec lr;
    lr.c = 1;
    lr.i = 2;
    pi("local_align", (long)((unsigned long)&lr & 15));           /* 0 */
    pi("local_i", (long)((char *)&lr.i - (char *)&lr));           /* 4 */
    if (buf[0] != 0) {
        done(1);                                                  /* noreturn */
    }
    pi("ok", 1);
    return 0;
}
