/* logical negation: of constants, which the compiler folds, and of values
 * whose low 32 bits say nothing (a pointer or a long that is nonzero only
 * above them) */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    pi("n1", !5);
    pi("n2", !0);
    pi("n3", !-1);
    pi("n4", !!7);
    pi("n5", !(3 > 2));
    pi("n6", !(0 == 0));
    pi("n7", !'\0');
    pi("n8", !'a');
    pi("n9", (long)(!(long)1));
    pi("n10", (long)(!0xffffffffffffffffUL));
    pi("mix", (!3) + (!0) * 10 + (!-7) * 100 + (!!2) * 1000);
    pi("mix2", (!3) * (7 % 4) + (!0) * (long)sizeof(long));

    long big = 0x100000000L;
    pi("p1", !big);
    pi("p2", !(big - 0x100000000L));
    pi("p3", !(-big));
    pi("p4", !!big);
    unsigned long ul = 1UL << 40;
    pi("p5", !ul);
    pi("p6", !(ul >> 40));
    int *p = (int *)0x100000000L; /* never read: only compared and negated */
    pi("p7", !p);
    pi("p8", !(p == 0));
    pi("p9", !(p != 0));
    pi("p10", !(*&p == (int *)0));
    int arr[3] = {0, 0, 0};
    pi("a1", !arr[1]);
    arr[1] = 1;
    pi("a2", !arr[1]);
    bool b = !5;
    pi("b1", b);
    pi("b2", !b);
    pi("b3", (long)!!b);
    for (long k = 0; k < 3; k++) {
        pi("k", (!k) * 100 + (!!k) * 10 + (!(!k)));
        long w = k * 0x100000000L;
        pi("l", (!w) + (!!w) * 7);
    }
    return 0;
}
