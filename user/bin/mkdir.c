#include "ulibc.h"

/* mkdir: make a directory.
 *
 *     mkdir [-p] [-m MODE] <dir>...
 *
 * The kernel makes a directory only under one that exists already, so -p
 * makes each directory of the path in turn; the path is cut at each slash
 * and mended again.  -m gives the permission bits of the directory made, in
 * octal as chmod takes them and less the umask; without it a directory is
 * 0777 less the umask.  The directories -p makes on the way are made
 * without the mode: it is the one asked for that has it. */

static uint32_t parse_mode(const char *s, bool *ok) {
    uint32_t v = 0;
    *ok = *s != '\0';
    for (; *s; s++) {
        if (*s < '0' || *s > '7') {
            *ok = false;
        }
        v = (v << 3) | (uint32_t)(*s - '0');
    }
    if (v & ~07777U) {
        *ok = false;
    }
    return v;
}

static int make_parents(char *path, bool have_mode, uint32_t mode) {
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
    return have_mode ? mkdir_mode(path, mode) : mkdir(path);
}

int main(int argc, char **argv) {
    bool parents = false;
    bool have_mode = false;
    uint32_t mode = 0;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] != '\0'; i++) {
        if (strcmp(argv[i], "-p") == 0) {
            parents = true;
        } else if (strcmp(argv[i], "-m") == 0) {
            if (i + 1 >= argc) {
                dprintf(STDERR_FILENO, "mkdir: -m takes a mode\n");
                return 1;
            }
            bool ok;
            mode = parse_mode(argv[++i], &ok);
            if (!ok) {
                dprintf(STDERR_FILENO, "mkdir: invalid mode '%s'\n", argv[i]);
                return 1;
            }
            have_mode = true;
        } else {
            dprintf(STDERR_FILENO, "mkdir: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }
    if (i == argc) {
        dprintf(STDERR_FILENO, "usage: mkdir [-p] [-m MODE] <dir>...\n");
        return 1;
    }
    int rc = 0;
    for (; i < argc; i++) {
        int made = parents ? make_parents(argv[i], have_mode, mode)
                           : (have_mode ? mkdir_mode(argv[i], mode) : mkdir(argv[i]));
        if (made != 0) {
            dprintf(STDERR_FILENO, "mkdir: cannot create '%s'\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}
