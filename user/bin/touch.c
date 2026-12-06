#include "ulibc.h"

/* touch: the time of a file's last change set to now, for each file named.
 * A file that is not there is made, empty, and has the time of now with
 * the making. */

int main(int argc, char **argv) {
    if (argc < 2) {
        dprintf(STDERR_FILENO, "usage: touch <file>...\n");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (utime(argv[i], NULL) == 0) {
            continue;
        }
        /* not there, then: made, and left empty */
        int fd = open(argv[i], O_WRONLY | O_CREAT | O_APPEND);
        if (fd < 0) {
            dprintf(STDERR_FILENO, "touch: cannot touch '%s'\n", argv[i]);
            rc = 1;
            continue;
        }
        close(fd);
    }
    return rc;
}
