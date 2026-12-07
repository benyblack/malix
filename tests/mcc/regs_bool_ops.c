/* bool values: what compound assignments make of them, what a call brings
 * back, and where they go as integers */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static bool is_odd(long v) {
    return v & 1;
}

static bool toggle(bool b) {
    return !b;
}

static bool yes(void) {
    return 5; /* made 1 by the return's conversion */
}

int main(void) {
    bool b = false;
    pi("b0", b);
    b += 1;
    pi("b1", b);
    b += 1;
    pi("b2", b); /* still 1 */
    b -= 1;
    pi("b3", b);
    b |= 2;
    pi("b4", b);
    b &= 0;
    pi("b5", b);
    b ^= 5;
    pi("b6", b);
    b = is_odd(7);
    pi("b7", b);
    b = is_odd(8);
    pi("b8", b);
    pi("b9", (long)toggle(true) + (long)toggle(false) * 10);
    bool c = b == false;
    pi("c", c);
    pi("c2", c + b + 1);
    pi("y", yes());
    pi("y2", (int)yes() * 3 + is_odd(3));
    bool arr[4];
    arr[0] = is_odd(3);
    arr[1] = 0;
    arr[2] = b + 1;
    arr[3] = yes();
    pi("arr", arr[0] * 1000 + arr[1] * 100 + arr[2] * 10 + arr[3]);
    int total = 0;
    for (int k = 0; k < 10; k++) {
        bool odd = is_odd(k);
        odd ^= (k % 3 == 0);
        odd += k > 7;
        total = total * 2 + odd;
        total %= 1000;
    }
    pi("total", total);
    bool x = true, y = false;
    x = x && y;
    y = x || !y;
    pi("xy", (long)x * 10 + y);
    pi("sz", (long)sizeof(bool) * 100 + (long)sizeof(arr));
    return 0;
}
