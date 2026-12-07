/* volatile variables: local and global, of several types, each access to
 * the memory it names: next to plain ones, in loops, through a pointer, and
 * const volatile */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static volatile long counter;
static volatile int ready;
static const volatile int fixed = 9;

static int ticks(volatile int *p, int n) {
    int sum = 0;
    for (int k = 0; k < n; k++) {
        (*p)++;
        sum += *p + k;
        counter += *p;
    }
    return sum;
}

static long mixed(volatile unsigned v, long plain) {
    volatile short sv = -300;
    long acc = plain;
    for (int k = 0; k < 4; k++) {
        v += 1000000000u;
        sv = (short)(sv - k * 7);
        plain += v % 1000;
        acc = acc * 2 + sv;
    }
    return plain + acc + (long)(v % 97) + sv;
}

int main(void) {
    volatile int v = 0;
    volatile long lv = 5;
    volatile unsigned char c = 200;
    int plain = 3;
    long other = 1;
    for (int k = 0; k < 5; k++) {
        v++;
        lv += k;
        c = (unsigned char)(c + 7);
        plain = v + k;
        other = other * 2 + lv % 3;
        counter = counter + 1;
        pi("k", v + lv * 10 + c + plain * 100 + other % 1000);
    }
    pi("end", v + lv + c + plain + other + counter + fixed);

    volatile int arr[3] = {1, 2, 3};
    arr[1] = v;
    arr[2] = arr[0] + arr[1];
    pi("arr", arr[0] + arr[1] * 10 + arr[2] * 100);

    volatile long *lp = &lv;
    *lp += 100;
    lp = &counter;
    *lp -= 1;
    pi("lp", lv + counter);

    ready = 0;
    pi("t", ticks(&v, 4));
    pi("t2", ticks(&ready, 3));
    pi("after", v + ready + counter);

    pi("m", mixed(4000000000u, 7));
    pi("m2", mixed(5, -3));

    /* volatile read twice where a plain one could be read once */
    volatile int twice = 10;
    int sum = twice + twice;
    pi("twice", sum + twice * 2);

    /* a volatile char and a plain one, the volatile one written by its
     * own value through a pointer */
    volatile char vc = 'a';
    char pc = 'A';
    volatile char *vcp = &vc;
    *vcp = (char)(*vcp + 2);
    pc = (char)(pc + 1);
    pi("chars", vc + pc * 1000);
    return 0;
}
