#include "ulibc.h"

int main(int argc, char **argv) {
    bool newline = true;
    int start = 1;
    if (argc > 1 && strcmp(argv[1], "-n") == 0) {
        newline = false;
        start = 2;
    }
    /* The words go out with their newline as one write: nothing that another
     * process writes to the same terminal then comes between a word and the
     * end of its line.  A line longer than the buffer goes out in pieces. */
    char buf[512];
    size_t n = 0;
    for (int i = start; i < argc; i++) {
        size_t len = strlen(argv[i]);
        if (n + len + 2 > sizeof(buf)) {
            write(STDOUT_FILENO, buf, n);
            n = 0;
        }
        if (i > start) {
            buf[n++] = ' ';
        }
        if (len > sizeof(buf) - n) {
            /* a word longer than the whole buffer */
            write(STDOUT_FILENO, argv[i], len);
            continue;
        }
        memcpy(buf + n, argv[i], len);
        n += len;
    }
    if (newline) {
        buf[n++] = '\n';
    }
    if (n > 0) {
        write(STDOUT_FILENO, buf, n);
    }
    return 0;
}
