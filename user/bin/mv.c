#include "ulibc.h"

/* mv: a file under another name.
 *
 *     mv <source> <destination>
 *
 * The file is not copied: the name is changed in one step, so that a file
 * which takes the name of another is never half there and half not.  A
 * destination which is a directory takes the file under its own name.  The
 * two names must be on one filesystem. */

static const char *leaf_of(const char *path) {
    const char *leaf = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (*p == '/') {
            leaf = p + 1;
        }
    }
    return leaf;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        dprintf(STDERR_FILENO, "usage: mv <source> <destination>\n");
        return 2;
    }
    const char *src = argv[1];
    const char *dst = argv[2];
    struct malix_stat st;
    if (stat(dst, &st) == 0 && st.type == FT_DIR) {
        static char joined[512];
        size_t dlen = strlen(dst);
        const char *leaf = leaf_of(src);
        if (dlen + strlen(leaf) + 2 > sizeof(joined)) {
            dprintf(STDERR_FILENO, "mv: cannot move %s: the name is too long\n", src);
            return 1;
        }
        strcpy(joined, dst);
        if (dlen == 0 || dst[dlen - 1] != '/') {
            strcat(joined, "/");
        }
        strcat(joined, leaf);
        dst = joined;
    }
    if (rename(src, dst) < 0) {
        dprintf(STDERR_FILENO, "mv: cannot move %s to %s\n", src, dst);
        return 1;
    }
    return 0;
}
