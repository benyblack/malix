/* pointers in registers: members through them, chains of them, elements at
 * an index, a pointer stepped along an array, and one that changes inside
 * a loop that calls */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct node {
    long v;
    struct node *next;
    int tag;
    char name[8];
};

static struct node *advance(struct node *p) {
    return p ? p->next : 0;
}

static long walk(struct node *p) {
    long s = 0;
    int n = 0;
    while (p) {
        s += p->v * p->tag;
        p = p->next;
        n++;
    }
    return s + n;
}

static long fill(int *q, int n, int step) {
    int *end = q + n;
    long sum = 0;
    while (q < end) {
        *q = step;
        sum += *q;
        q++;
        step += 3;
    }
    return sum;
}

int main(void) {
    struct node a, b, c, d;
    a.v = 1;
    a.tag = 2;
    a.next = &b;
    b.v = 3;
    b.tag = 4;
    b.next = &c;
    c.v = 5;
    c.tag = 6;
    c.next = &d;
    d.v = 7;
    d.tag = 8;
    d.next = 0;
    for (int k = 0; k < 3; k++) {
        struct node *p = &a;
        p->v += k;
        p = p->next;
        p->tag += k * 10;
        p = advance(p);
        p->name[0] = (char)('a' + k);
        p->next->v = p->v * 2 + k;
        pi("k", a.v + b.tag * 100 + c.name[0] + d.v * 1000);
    }
    pi("walk", walk(&a));
    pi("walk2", walk(advance(&a)));

    struct node *q = &b;
    q = advance(q);
    pi("q", q->v * 10 + q->next->tag + (*q).tag);
    long *vp = &q->v;
    *vp += 100;
    pi("vp", q->v + walk(&a));

    int arr[10];
    pi("fill", fill(arr, 10, 1));
    int *ip = arr, *jp = arr + 5;
    pi("idx", ip[3] + jp[-2] * 10 + *(ip + 9) + jp[4] * 100);
    for (int k = 0; k < 5; k++) {
        ip = arr + k;
        *ip = k;
        jp = ip + 1;
        *jp += 100;
        pi("s", arr[0] + arr[1] * 10 + arr[2] * 100 + arr[3] * 1000 + arr[4] * 10000 +
                 arr[5] * 100000 + (jp - ip));
    }

    unsigned char *cp = (unsigned char *)arr;
    cp[0] = 0x11;
    cp[1] = 0x22;
    cp[4] = 0x33;
    short *sp = (short *)arr;
    sp[3] = -2;
    pi("bytes", arr[0] + arr[2] * 1000 + sp[3]);

    /* a pointer that changes in a loop that calls, and one that must not */
    int *moving = arr, *fixed = arr + 9;
    long acc = 0;
    for (int k = 0; k < 6; k++) {
        acc += *moving;
        moving = moving + (k % 2 == 0 ? 2 : 1);
        acc += fill(fixed - 1, 1, k) + *fixed;
        pi("m", acc + (moving - arr) * 1000);
    }
    return 0;
}
