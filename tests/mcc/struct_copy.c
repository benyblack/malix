/* struct copy/assignment: flat, nested, arrays of structs, via pointers */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

struct Point {
    int x;
    int y;
};

struct Line {
    struct Point a;
    struct Point b;
};

struct Data {
    int id;
    long value;
    char name[8];
    struct Point origin;
};

int main(void) {
    struct Point p1, p2;
    p1.x = 3;
    p1.y = 4;
    p2 = p1;
    pi("c1", p2.x * 100 + p2.y);
    p2.x = 30;
    pi("c2", p1.x);                  /* p1 unchanged */
    pi("c3", p2.x);

    /* self assignment */
    p1 = p1;
    pi("c4", p1.x + p1.y);

    /* chain assignment */
    struct Point p3;
    p3 = p2 = p1;
    pi("c5", p3.x * 100 + p3.y);

    /* nested struct copy */
    struct Line l1;
    l1.a.x = 1;
    l1.a.y = 2;
    l1.b.x = 3;
    l1.b.y = 4;
    struct Line l2 = l1;
    l2.a.x = 111;
    pi("n1", l1.a.x);
    pi("n2", l2.a.x);
    pi("n3", l2.b.x + l2.b.y);

    /* large struct (with array member) copy */
    struct Data d1;
    d1.id = 7;
    d1.value = -5000000000L;
    strcpy(d1.name, "seven");
    d1.origin.x = 9;
    d1.origin.y = 10;
    struct Data d2;
    d2 = d1;
    d2.name[0] = 'S';
    pi("d1", d1.name[0]);
    pi("d2", d2.name[0]);
    pi("d3", strcmp(d2.name, "Seven"));
    pi("d4", (long)(d2.value == d1.value));
    d2.origin = l1.a;
    pi("d5", d2.origin.y);

    /* arrays of structs: element copy both ways */
    struct Point arr[3];
    arr[0].x = 1;
    arr[0].y = 1;
    arr[1].x = 2;
    arr[1].y = 2;
    arr[2] = arr[0];
    arr[0] = arr[1];
    pi("a0", arr[0].x);
    pi("a2", arr[2].x);

    /* copy through pointers */
    struct Point *pp = &arr[0];
    struct Point *pq = &arr[2];
    *pq = *pp;
    pi("t0", arr[2].y);
    pp->x = 50;
    pp->y = 60;
    pi("t1", arr[0].x);
    pi("t2", arr[0].y);

    /* struct inside struct inside array */
    struct Line ls[2];
    ls[0].a = p1;
    ls[1].b = ls[0].a;
    pi("s0", ls[1].b.y);
    struct Line *lp = &ls[0];
    struct Line copy = *lp;
    pi("s1", copy.a.x);
    return 0;
}
