/* compound assignments through *p, a[i], s.m, s->m and mixed chains */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct Inner {
    int x;
    int y;
};

struct Outer {
    struct Inner in;
    int z;
    int *p;
};

struct Node2 {
    struct Node2 *next;
    int val;
};

int main(void) {
    int arr[5] = {10, 20, 30, 40, 50};
    int *p = arr;

    *p += 1;
    pi("deref0", arr[0]);
    p[1] += 2;
    pi("idx1", arr[1]);
    *(p + 2) *= 3;
    pi("deref2", arr[2]);
    *&arr[3] -= 5;
    pi("addr3", arr[3]);
    (*p) += 100;
    pi("paren", arr[0]);

    struct Outer o;
    o.in.x = 1;
    o.in.y = 2;
    o.z = 3;
    int q = 9;
    o.p = &q;

    o.in.x += 10;
    pi("sm", o.in.x);
    o.in.y *= 5;
    pi("sm2", o.in.y);
    o.z <<= 4;
    pi("sm3", o.z);
    *o.p += 1;
    pi("sp", q);

    struct Outer *op = &o;
    op->in.x -= 3;
    pi("arrow", o.in.x);
    op->in.y /= 2;
    pi("arrow2", o.in.y);
    op->z %= 7;
    pi("arrow3", o.z);
    *op->p ^= 15;
    pi("deref_arrow", q);

    /* (*p).m form and p->m chains through a list */
    struct Node2 n2, n1;
    n1.next = 0;
    n1.val = 5;
    n2.next = &n1;
    n2.val = 10;
    struct Node2 *np = &n2;
    (*np).val += 1;
    pi("parenm", n2.val);
    np->next->val += 2;
    pi("chain", n1.val);
    (*np).next->val *= 10;
    pi("parenchain", n1.val);
    np = np->next;
    np->val += 100;
    pi("step", n1.val);

    /* nested: pointer inside struct inside array */
    struct Outer oa[2];
    oa[0].in.x = 1;
    oa[1].in.x = 2;
    int t1 = 10, t2 = 20;
    oa[0].p = &t1;
    oa[1].p = &t2;
    oa[0].p[0] += 5;
    oa[1].in.x *= 9;
    pi("oa0", t1);
    pi("oa1", oa[1].in.x);
    struct Outer *oap = oa;
    oap[1].p[0] <<= 1;
    pi("oa2", t2);
    pi("done", 0);
    return 0;
}
