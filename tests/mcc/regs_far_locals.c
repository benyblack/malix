/* local storage far from the frame pointer: offsets past the 12 bits an
 * instruction's immediate has, read and written with other values in the
 * registers, and reached through pointers too */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

static unsigned char pattern(long i) {
    return (unsigned char)(i * 7 + 1);
}

struct far {
    int head;
    char pad[5000];
    long tail;
    char pad2[300];
    short last;
    unsigned char bytes[4096];
    unsigned long very_last;
};

int main(void) {
    unsigned char big[9000];
    long sum = 0;
    for (long i = 0; i < 9000; i++) {
        big[i] = pattern(i);
        sum += big[i];
    }
    pi("sum", sum);
    pi("b0", big[0]);
    pi("b4095", big[4095]);
    pi("b4096", big[4096]);
    pi("b8191", big[8191]);
    pi("b8999", big[8999]);
    big[8192] = 200;
    pi("w", big[8192] + big[4096] * 2 + big[0] * 3);
    pi("w2", big[8500] * big[8600] + big[8999] - big[8192]);
    unsigned char *e = big + 9000;
    pi("back", e[-1] + e[-4096] + e[-4097] + e[-9000]);
    e[-5000] = 9;
    pi("backw", big[4000] + e[-9000]);

    long lbuf[1200];
    for (long i = 0; i < 1200; i++) {
        lbuf[i] = i * i - 3 * i;
    }
    pi("l511", lbuf[511]);
    pi("l512", lbuf[512]);
    pi("l1024", lbuf[1024]);
    pi("l1199", lbuf[1199]);
    lbuf[1000] = 42;
    pi("lfar", lbuf[1000] + lbuf[511] + lbuf[1199] * 2);
    long *q = lbuf;
    q[1001] = 7;
    pi("q", q[1001] + *(q + 1100) + q[17]);
    pi("qneg", (q + 1100)[-1001]);
    short sb[3000];
    sb[2999] = -300;
    sb[2048] = 2048;
    sb[1] = 1;
    pi("s", sb[2999] + sb[2048] * 2 + sb[1] * 3);

    struct far f;
    f.head = 1;
    f.tail = 0x1122334455667788L;
    f.last = -300;
    f.bytes[0] = 2;
    f.bytes[4095] = 3;
    f.very_last = 0xfedcba9876543210UL;
    pi("head", f.head);
    pi("tail", f.tail);
    pi("last", f.last);
    pi("bytes", f.bytes[0] * 100 + f.bytes[4095]);
    pu("vl", f.very_last);
    pi("fv", f.tail % 1000 + f.last + f.head + f.bytes[4095] * 2);
    memset(f.pad, 1, sizeof(f.pad));
    pi("pad", f.pad[0] + f.pad[4999] + f.bytes[17]);
    return 0;
}
