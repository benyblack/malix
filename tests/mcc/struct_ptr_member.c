/* member access: s.m, s->m, nested chains, arrays of structs, -> walking */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct Node {
    struct Node *next;
    struct Node *prev;
    int value;
};

struct Wrapper {
    struct Node node;
    int tag;
};

struct Node2 {
    int *data;
    struct Node2 *link;
};

int main(void) {
    struct Node a, b, c;
    a.value = 1;
    b.value = 2;
    c.value = 3;
    a.next = &b;
    a.prev = 0;
    b.next = &c;
    b.prev = &a;
    c.next = 0;
    c.prev = &b;

    pi("v1", a.value);
    pi("v2", a.next->value);
    pi("v3", a.next->next->value);
    pi("v4", c.prev->prev->value);
    pi("v5", a.next->prev->value);
    pi("v6", (*a.next).value);
    pi("v7", (*a.next).next->value);

    /* walk the list */
    struct Node *n = &a;
    int total = 0;
    while (n) {
        total += n->value;
        n = n->next;
    }
    pi("total", total);

    /* backwards */
    n = &c;
    int back = 0;
    while (n) {
        back = back * 10 + n->value;
        n = n->prev;
    }
    pi("back", back);

    /* member of member through array of wrappers */
    struct Wrapper ws[2];
    ws[0].node.value = 10;
    ws[0].node.next = &ws[1].node;
    ws[0].tag = 1;
    ws[1].node.value = 20;
    ws[1].node.next = 0;
    ws[1].tag = 2;
    pi("w0", ws[0].node.next->value);
    pi("w1", ws[0].node.value + ws[0].tag);
    pi("w2", ws[1].node.prev ? ws[1].node.prev->value : -1);

    struct Wrapper *wp = ws;
    pi("w3", wp->node.next->value);
    pi("w4", wp->node.next->next ? 0 : 99);
    wp->node.next->value += 5;
    pi("w5", ws[1].node.value);

    /* pointers stored in members */
    int x = 42;
    struct Node2 n1, n2;
    n1.data = &x;
    n1.link = &n2;
    n2.data = 0;
    n2.link = 0;
    pi("p1", *n1.data);
    pi("p2", n1.link ? 1 : 0);
    pi("p3", n1.link->data == 0);
    *n1.data += 1;
    pi("p4", x);
    struct Node2 *np = &n1;
    pi("p5", *np->data);
    pi("p6", (*np->data) * 2);
    np->link->link = np;
    pi("p7", np->link->link->data == np->data);
    return 0;
}
