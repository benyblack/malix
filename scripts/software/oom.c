/* Uses all the memory there is, a page at a time, and says how far it got.
   The count of MiB to touch is the first argument, 490 without one. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    size_t want = argc > 1 ? (size_t)atoi(argv[1]) : 490;
    char *p = malloc(want << 20);
    if (!p) { write(2, "malloc failed\n", 14); return 1; }
    char line[64];
    for (size_t mb = 0; mb < want; mb++) {
        char *q = p + (mb << 20);
        for (size_t off = 0; off < (1UL << 20); off += 4096) q[off] = (char)mb;
        if ((mb + 1) % 64 == 0 || mb + 1 == want) {
            int n = snprintf(line, sizeof line, "touched %zu MiB\n", mb + 1);
            write(1, line, n);
        }
    }
    return 0;
}
