#include "ulibc.h"

/* ls: what is in a directory, a kind, a size and a name on a line; with -l
 * the bits of each file, its size, when it was last changed and its name,
 * as the ls -l of a Unix writes it without the names of an owner, since
 * there is one user.  A link is taken for what it is: an l before its bits,
 * and after its name what it names. */

static char kind_of(uint32_t type) {
    switch (type) {
    case FT_DIR:
        return 'd';
    case FT_DEV:
    case FT_TTY:
        return 'c';
    case FT_LNK:
        return 'l';
    case FT_PIPE:
    case FT_FIFO:
        return 'p';
    case FT_SOCK:
        return 's';
    default:
        return '-';
    }
}

/* What the link PATH names, in OUT, where it is a link and OUT holds it */
static const char *link_target(const char *path, char *out, size_t size) {
    ssize_t n = readlink(path, out, size - 1);
    if (n < 0) {
        return NULL;
    }
    out[n] = '\0';
    return out;
}

static void print_long(const struct malix_stat *st, const char *name, const char *target) {
    char mode[11];
    mode[0] = kind_of(st->type);
    for (int i = 0; i < 9; i++) {
        mode[1 + i] = (st->mode & (1U << (8 - i))) != 0U ? "rwx"[i % 3] : '-';
    }
    mode[10] = '\0';
    struct tm tm;
    char when[40];
    gmtime(st->mtime_ns, &tm);
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
    if (target) {
        printf("%s %8u %s %s -> %s\n", mode, st->size, when, name, target);
    } else {
        printf("%s %8u %s %s\n", mode, st->size, when, name);
    }
}

static void list_dir(const char *path, bool wide) {
    struct malix_stat st;
    if ((wide ? lstat(path, &st) : stat(path, &st)) < 0) {
        dprintf(STDERR_FILENO, "ls: %s: no such file or directory\n", path);
        return;
    }
    if (st.type != FT_DIR) {
        if (wide) {
            char target[300];
            print_long(&st, path, st.type == FT_LNK ? link_target(path, target, sizeof(target)) : NULL);
        } else {
            printf("%-6u %s\n", st.size, path);
        }
        return;
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "ls: cannot open %s\n", path);
        return;
    }

    struct malix_dirent entries[64];
    int count = 0;
    while (count < 64) {
        int r = readdir(fd, (uint32_t)count, &entries[count]);
        if (r <= 0) {
            break;
        }
        count++;
    }
    close(fd);

    /* Simple insertion sort by name */
    for (int i = 1; i < count; i++) {
        struct malix_dirent key = entries[i];
        int j = i - 1;
        while (j >= 0 && strcmp(entries[j].name, key.name) > 0) {
            entries[j + 1] = entries[j];
            j--;
        }
        entries[j + 1] = key;
    }

    size_t plen = strlen(path);
    for (int i = 0; i < count; i++) {
        if (wide) {
            /* what an entry is, its size and its time are in its inode */
            char full[512];
            struct malix_stat es;
            if (plen + strlen(entries[i].name) + 2 > sizeof(full)) {
                dprintf(STDERR_FILENO, "ls: %s: the name is too long\n", entries[i].name);
                continue;
            }
            strcpy(full, path);
            if (plen == 0 || path[plen - 1] != '/') {
                strcat(full, "/");
            }
            strcat(full, entries[i].name);
            if (lstat(full, &es) == 0) {
                char target[300];
                print_long(&es, entries[i].name,
                           es.type == FT_LNK ? link_target(full, target, sizeof(target)) : NULL);
            } else {
                dprintf(STDERR_FILENO, "ls: %s: cannot read what it is\n", entries[i].name);
            }
            continue;
        }
        char kind = kind_of(entries[i].type);
        printf("%c %7u %s%s\n", kind, entries[i].size, entries[i].name,
               entries[i].type == FT_DIR ? "/" : "");
    }
}

int main(int argc, char **argv) {
    bool wide = false;
    int paths = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-l") == 0) {
            wide = true;
        } else {
            paths++;
        }
    }
    if (paths == 0) {
        list_dir(".", wide);
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-l") == 0) {
            continue;
        }
        if (paths > 1) {
            printf("%s:\n", argv[i]);
        }
        list_dir(argv[i], wide);
    }
    return 0;
}
