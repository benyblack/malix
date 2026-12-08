#include "ulibc.h"

static int copy_fd(int fd) {
    static char buf[4096]; /* a page: what one read brings through the kernel */
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        if (write(STDOUT_FILENO, buf, (size_t)n) < 0) {
            return 1;
        }
    }
    return n < 0 ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        return copy_fd(STDIN_FILENO);
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        int fd = open(argv[i], O_RDONLY);
        if (fd < 0) {
            dprintf(STDERR_FILENO, "cat: %s: no such file\n", argv[i]);
            rc = 1;
            continue;
        }
        if (copy_fd(fd) != 0) {
            rc = 1;
        }
        close(fd);
    }
    return rc;
}
