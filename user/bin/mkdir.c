#include "ulibc.h"

int main(int argc, char **argv) {
    if (argc < 2) {
        dprintf(STDERR_FILENO, "usage: mkdir <dir>...\n");
        return 1;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (mkdir(argv[i]) < 0) {
            dprintf(STDERR_FILENO, "mkdir: cannot create '%s'\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}
