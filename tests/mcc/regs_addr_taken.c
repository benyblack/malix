/* variables whose address is taken, next to ones whose is not, in the same
 * functions: through &, through a compound literal, through a pointer to a
 * member, and only on some paths */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void swap(long *p, long *q) {
    long t = *p;
    *p = *q;
    *q = t;
}

static long bump(long *p) {
    (*p)++;
    return *p * 2;
}

static long both(int *a, int b, int *c, int d) {
    *a += b;
    b = *a - d;
    *c = b * 2;
    d = *c + 1;
    return a[0] + b + *c + d;
}

struct rec {
    long v;
    int n;
    struct rec *next;
};

static long chain(struct rec *r) {
    long s = 0;
    while (r) {
        s += r->v * r->n;
        r = r->next;
    }
    return s;
}

int main(void) {
    long x = 1, y = 2, z = 3, w = 4;
    long keep = 0;
    for (int k = 0; k < 5; k++) {
        swap(&x, &y);
        z = z + x;
        w += y;
        keep = bump(&z) - w;
        pi("k", x * 1000 + y * 100 + z * 10 + w + keep);
    }
    pi("end", x + y + z + w + keep);

    int p = 5, q = 7, r = 9;
    pi("both", both(&p, q, &r, p + 1));
    pi("both2", both(&q, r, &p, q));
    pi("pqr", p * 100 + q * 10 + r);

    /* a pointer to a member, and the pointer next to it */
    struct rec a, b, c;
    a.v = 1;
    a.n = 2;
    a.next = &b;
    b.v = 3;
    b.n = 4;
    b.next = &c;
    c.v = 5;
    c.n = 6;
    c.next = 0;
    long *vp = &a.v;
    *vp += 10;
    struct rec *walk = a.next;
    walk->n = 40;
    pi("chain", chain(&a));
    pi("walk", walk->v + walk->next->n + (*walk).n + walk->next->v);

    /* a compound literal of scalar type: its address taken, used at once */
    int *lit = &(int){5};
    *lit += 1;
    int plain = *lit * 2;
    pi("lit", *lit + plain);
    long total = plain;
    for (int k = 0; k < 3; k++) {
        total += bump(&(long){k * 100});
    }
    pi("total", total);

    /* the address taken on one path only: the variable is in memory, and
     * the others around it are not */
    long maybe = 7, beside = 1;
    for (int k = 0; k < 6; k++) {
        beside += k;
        if (k % 3 == 0) {
            pi("m", bump(&maybe));
        } else {
            maybe *= 2;
        }
        maybe -= beside;
    }
    pi("maybe", maybe + beside);

    /* an array and a pointer to it: the array is in memory, the pointer
     * need not be */
    int arr[6];
    int *ap = arr;
    for (int k = 0; k < 6; k++) {
        *ap++ = k * k;
    }
    ap = &arr[1];
    pi("arr", ap[0] + ap[2] * 10 + arr[5] + (ap - arr));
    pi("sum", arr[0] + arr[1] + arr[2] + arr[3] + arr[4] + arr[5]);
    return 0;
}
