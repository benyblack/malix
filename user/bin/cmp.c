#include "ulibc.h"

/* cmp: byte-compare two files.  Exit 0 when identical; otherwise report the
 * first differing byte/line (or EOF) and exit 1. */

#define BUF 4096

static int open_or_die(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "cmp: cannot open %s\n", path);
        exit(2);
    }
    return fd;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        dprintf(STDERR_FILENO, "usage: cmp <file1> <file2>\n");
        return 2;
    }

    int fd1 = open_or_die(argv[1]);
    int fd2 = open_or_die(argv[2]);

    static char buf1[BUF];
    static char buf2[BUF];

    long line = 1;
    long byte = 0;
    for (;;) {
        ssize_t n1 = read(fd1, buf1, BUF);
        ssize_t n2 = read(fd2, buf2, BUF);
        if (n1 < 0 || n2 < 0) {
            dprintf(STDERR_FILENO, "cmp: read error\n");
            return 2;
        }
        long n = n1 < n2 ? n1 : n2;
        for (long i = 0; i < n; i++) {
            byte++;
            if (buf1[i] == '\n') {
                line++;
            }
            if (buf1[i] != buf2[i]) {
                dprintf(STDERR_FILENO, "%s %s differ: byte %ld, line %ld\n",
                        argv[1], argv[2], byte, line);
                return 1;
            }
        }
        if (n1 != n2) {
            const char *shorter = n1 < n2 ? argv[1] : argv[2];
            dprintf(STDERR_FILENO, "cmp: EOF on %s after byte %ld, line %ld\n",
                    shorter, byte, line);
            return 1;
        }
        if (n1 == 0) {
            return 0;
        }
    }
}
