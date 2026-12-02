#include "ulibc.h"

int main(int argc, char **argv) {
    if (argc < 2) {
        dprintf(STDERR_FILENO, "usage: touch <file>...\n");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        int fd = open(argv[i], O_WRONLY | O_CREAT);
        if (fd < 0) {
            dprintf(STDERR_FILENO, "touch: cannot touch '%s'\n", argv[i]);
            rc = 1;
            continue;
        }
        close(fd);
    }
    return rc;
}
