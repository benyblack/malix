#include "ulibc.h"

/* cp: copy files.
 *
 *     cp [-p] <source> <destination>
 *     cp [-p] <source>... <directory>
 *     cp [-pr] <source>... <directory>
 *
 * A copy is a new file with the source's permission bits, less the umask,
 * as POSIX has it; with -p they are the source's own, and the time of the
 * copy is the source's.  A directory is copied with everything below it
 * only when -r is given. */

#define BUF 64 * 1024

static void usage(void) {
    dprintf(STDERR_FILENO, "usage: cp [-p] <source> <destination>\n");
    dprintf(STDERR_FILENO, "       cp [-p] [-r] <source>... <directory>\n");
    exit(2);
}

static void cannot(const char *what, const char *path) {
    dprintf(STDERR_FILENO, "cp: cannot %s %s\n", what, path);
}

static bool is_dir(const char *path) {
    struct malix_stat st;
    return stat(path, &st) == 0 && st.type == FT_DIR;
}

/* the path of NAME inside DIR: DIR/NAME, or DIR itself for an empty name */
static char *in_dir(const char *dir, const char *name) {
    size_t a = strlen(dir), b = strlen(name);
    while (a > 1 && dir[a - 1] == '/') {
        a--;
    }
    char *s = (char *)malloc(a + b + 2);
    if (!s) {
        dprintf(STDERR_FILENO, "cp: out of memory\n");
        exit(2);
    }
    memcpy(s, dir, a);
    s[a] = '/';
    memcpy(s + a + 1, name, b + 1);
    return s;
}

/* the last component of a path */
static const char *base_name(const char *path) {
    const char *b = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' && p[1] != '\0') {
            b = p + 1;
        }
    }
    return b;
}

static int copy_file(const char *src, const char *dst, const struct malix_stat *st, bool keep) {
    int sfd = open(src, O_RDONLY);
    if (sfd < 0) {
        cannot("open", src);
        return 1;
    }
    int dfd = open_mode(dst, O_WRONLY | O_CREAT | O_TRUNC, st->mode);
    if (dfd < 0) {
        cannot("create", dst);
        close(sfd);
        return 1;
    }
    static char buf[BUF];
    uint64_t left = st->size;
    while (left > 0) {
        size_t want = left < sizeof(buf) ? (size_t)left : sizeof(buf);
        ssize_t n = read(sfd, buf, want);
        if (n < 0) {
            dprintf(STDERR_FILENO, "cp: %s: read error\n", src);
            close(sfd);
            close(dfd);
            return 1;
        }
        if (n == 0) {
            break;
        }
        ssize_t w = write(dfd, buf, (size_t)n);
        if (w != n) {
            dprintf(STDERR_FILENO, "cp: %s: write error\n", dst);
            close(sfd);
            close(dfd);
            return 1;
        }
        left -= (uint64_t)n;
    }
    close(sfd);
    if (close(dfd) < 0) {
        cannot("write", dst);
        return 1;
    }
    if (keep) {
        chmod(dst, st->mode);
        utime(dst, &st->mtime_ns);
    }
    return 0;
}

/* A link is copied as the link it is, naming what the one copied names: not
 * as a copy of what it names. */
static int copy_link(const char *src, const char *dst) {
    static char target[512];
    ssize_t n = readlink(src, target, sizeof(target) - 1);
    if (n < 0) {
        cannot("read the link", src);
        return 1;
    }
    target[n] = '\0';
    if (symlink(target, dst) < 0) {
        cannot("create link", dst);
        return 1;
    }
    return 0;
}

static int copy_tree(const char *src, const char *dst, const struct malix_stat *st, bool keep) {
    if (mkdir_mode(dst, st->mode) != 0) {
        cannot("create directory", dst);
        return 1;
    }
    if (keep) {
        chmod(dst, st->mode);
    }
    int dfd = open(src, O_RDONLY);
    if (dfd < 0) {
        cannot("open", src);
        return 1;
    }
    struct malix_dirent de;
    int rc = 0;
    for (uint32_t i = 0; rc == 0 && readdir(dfd, i, &de) > 0; i++) {
        if (strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0) {
            continue;
        }
        char *s = in_dir(src, de.name);
        char *d = in_dir(dst, de.name);
        struct malix_stat cst;
        /* the last name is taken for what it is: a link of the tree is copied
         * as the link it is, as cp -r of GNU's copies one */
        if (lstat(s, &cst) != 0) {
            cannot("stat", s);
            rc = 1;
        } else if (cst.type == FT_DIR) {
            rc = copy_tree(s, d, &cst, keep);
        } else if (cst.type == FT_FILE) {
            rc = copy_file(s, d, &cst, keep);
        } else if (cst.type == FT_LNK) {
            rc = copy_link(s, d);
        } else {
            dprintf(STDERR_FILENO, "cp: %s: not a file or a directory\n", s);
            rc = 1;
        }
        free(s);
        free(d);
    }
    close(dfd);
    if (rc == 0 && keep) {
        utime(dst, &st->mtime_ns);
    }
    return rc;
}

static int copy_one(const char *src, const char *dst, bool recursive, bool keep) {
    struct malix_stat st;
    if (stat(src, &st) != 0) {
        cannot("stat", src);
        return 1;
    }
    if (st.type == FT_DIR) {
        if (!recursive) {
            dprintf(STDERR_FILENO, "cp: %s is a directory (give -r to copy it)\n", src);
            return 1;
        }
        if (is_dir(dst)) {
            char *d = in_dir(dst, base_name(src));
            int rc = copy_tree(src, d, &st, keep);
            free(d);
            return rc;
        }
        return copy_tree(src, dst, &st, keep);
    }
    if (st.type != FT_FILE) {
        dprintf(STDERR_FILENO, "cp: %s: not a file\n", src);
        return 1;
    }
    if (is_dir(dst)) {
        char *d = in_dir(dst, base_name(src));
        int rc = copy_file(src, d, &st, keep);
        free(d);
        return rc;
    }
    return copy_file(src, dst, &st, keep);
}

int main(int argc, char **argv) {
    bool keep = false, recursive = false;
    const char **paths = (const char **)malloc((size_t)argc * sizeof(char *));
    int npaths = 0;
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            for (int j = 1; a[j]; j++) {
                if (a[j] == 'p') {
                    keep = true;
                } else if (a[j] == 'r' || a[j] == 'R') {
                    recursive = true;
                } else {
                    usage();
                }
            }
        } else {
            paths[npaths++] = a;
        }
    }
    if (npaths < 2) {
        usage();
    }
    const char *dst = paths[npaths - 1];
    if (npaths > 2 && !is_dir(dst)) {
        dprintf(STDERR_FILENO, "cp: %s is not a directory\n", dst);
        return 1;
    }
    int rc = 0;
    for (int i = 0; i < npaths - 1; i++) {
        if (copy_one(paths[i], dst, recursive, keep) != 0) {
            rc = 1;
        }
    }
    return rc;
}
