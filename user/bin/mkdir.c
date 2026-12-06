#include "ulibc.h"

/* The kernel makes a directory only under one that exists already, so -p
 * makes each directory of the path in turn; the path is cut at each slash
 * and mended again */
static int make_parents(char *path) {
    for (char *p = path; *p; p++) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        struct malix_stat st;
        int ok = (stat(path, &st) == 0 && st.type == FT_DIR) || mkdir(path) == 0;
        *p = '/';
        if (!ok) {
            return -1;
        }
    }
    struct malix_stat st;
    if (stat(path, &st) == 0 && st.type == FT_DIR) {
        return 0;
    }
    return mkdir(path);
}

int main(int argc, char **argv) {
    bool parents = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] != '\0'; i++) {
        if (strcmp(argv[i], "-p") == 0) {
            parents = true;
        } else {
            dprintf(STDERR_FILENO, "mkdir: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }
    if (i == argc) {
        dprintf(STDERR_FILENO, "usage: mkdir [-p] <dir>...\n");
        return 1;
    }
    int rc = 0;
    for (; i < argc; i++) {
        bool ok = parents ? make_parents(argv[i]) == 0 : mkdir(argv[i]) == 0;
        if (!ok) {
            dprintf(STDERR_FILENO, "mkdir: cannot create '%s'\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}
