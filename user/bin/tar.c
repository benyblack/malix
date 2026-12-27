#include "ulibc.h"

/* tar: pack a tree into an archive, in the ustar form.
 *
 *     tar -c -f ARCHIVE [-C DIR] NAME...
 *     tar -t -f ARCHIVE
 *
 * The archive is the same for the same files, every time and on every
 * system: the names in the order given, and inside a directory in the
 * order of strcmp; the owner 0 and no name; the time the epoch; the
 * permission bits as the files have them.  That is what GNU tar writes
 * with
 *
 *     tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner \
 *         --format=ustar --hard-dereference
 *
 * to the byte, and those options are accepted here as what this tar is.
 * The kernel's image holds an archive of the system's own files, and an
 * image built on Malix must be the one built on the host: so the bytes
 * cannot be left to a convention that differs. */

#define BLOCK  512
#define RECORD (20 * BLOCK)   /* GNU tar's blocking factor: 20 blocks */

static int ofd = -1;
static uint8_t obuf[64 * 1024];
static size_t olen;      /* what the buffer holds, not yet written */
static uint64_t ototal;  /* what the archive has come to, written and buffered */

static void usage(void) {
    dprintf(STDERR_FILENO, "usage: tar -c -f ARCHIVE [-C DIR] NAME...\n");
    dprintf(STDERR_FILENO, "       tar -t -f ARCHIVE\n");
    exit(2);
}

static void out(const void *p, size_t n) {
    const uint8_t *s = (const uint8_t *)p;
    ototal += n;
    while (n > 0) {
        size_t take = sizeof(obuf) - olen;
        if (take > n) {
            take = n;
        }
        memcpy(obuf + olen, s, take);
        olen += take;
        s += take;
        n -= take;
        if (olen == sizeof(obuf)) {
            if (write(ofd, obuf, olen) != (ssize_t)olen) {
                dprintf(STDERR_FILENO, "tar: write error\n");
                exit(2);
            }
            olen = 0;
        }
    }
}

static void out_zero(size_t n) {
    static const uint8_t zeros[BLOCK];
    while (n > 0) {
        size_t take = n < BLOCK ? n : BLOCK;
        out(zeros, take);
        n -= take;
    }
}

/* an octal number, right-aligned in digits characters and followed by a
 * NUL, as the header has it; the checksum ends in NUL and a space instead */
static void put_octal(uint8_t *field, int digits, uint64_t v) {
    for (int i = digits - 1; i >= 0; i--) {
        field[i] = (uint8_t)('0' + (v & 7));
        v >>= 3;
    }
    field[digits] = '\0';
}

static bool get_octal(const uint8_t *field, int digits, uint64_t *v) {
    uint64_t n = 0;
    for (int i = 0; i < digits; i++) {
        uint8_t c = field[i];
        if (c == '\0' || c == ' ') {
            break;
        }
        if (c < '0' || c > '7') {
            return false;
        }
        n = (n << 3) | (uint64_t)(c - '0');
    }
    *v = n;
    return true;
}

/* The header of one entry: its name, bits, size and kind; and for a link,
 * LINK, what it names, in the hundred characters the format keeps for it */
static void write_header(const char *name, uint32_t mode, uint64_t size, char type,
                         const char *link) {
    uint8_t hb[BLOCK];
    memset(hb, 0, sizeof(hb));
    size_t n = strlen(name);
    if (n > 99 || (link && strlen(link) > 99)) {
        dprintf(STDERR_FILENO, "tar: %s: a name of %lu characters; the ustar format holds 100\n",
                name, (uint64_t)n);
        exit(2);
    }
    memcpy(hb, name, n);
    if (link) {
        memcpy(hb + 157, link, strlen(link));
    }
    put_octal(hb + 100, 7, mode & 07777);
    put_octal(hb + 108, 7, 0);
    put_octal(hb + 116, 7, 0);
    put_octal(hb + 124, 11, size);
    put_octal(hb + 136, 11, 0);
    memset(hb + 148, ' ', 8);
    hb[156] = (uint8_t)type;
    memcpy(hb + 257, "ustar\0" "00", 8);
    uint64_t sum = 0;
    for (int i = 0; i < BLOCK; i++) {
        sum += hb[i];
    }
    put_octal(hb + 148, 6, sum);
    hb[155] = ' ';
    out(hb, BLOCK);
}

/* A link: a header of the kind of a link, with what it names in the place
 * the format keeps for it, and nothing after it.  GNU tar writes the same
 * for a link it does not go through. */
static void archive_link(const char *path, const char *name, const struct malix_stat *st) {
    char target[101];
    ssize_t n = readlink(path, target, sizeof(target));
    if (n < 0 || n > 99) {
        dprintf(STDERR_FILENO, "tar: %s: a link naming more than 100 characters, or none\n", path);
        exit(2);
    }
    target[n] = '\0';
    write_header(name, st->mode, 0, '2', target);
}

static void archive_file(const char *path, const char *name, const struct malix_stat *st) {
    write_header(name, st->mode, st->size, '0', NULL);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "tar: %s: cannot open\n", path);
        exit(2);
    }
    static uint8_t buf[64 * 1024];
    uint64_t left = st->size;
    while (left > 0) {
        size_t want = left < sizeof(buf) ? (size_t)left : sizeof(buf);
        ssize_t n = read(fd, buf, want);
        if (n <= 0) {
            dprintf(STDERR_FILENO, "tar: %s: read error\n", path);
            exit(2);
        }
        out(buf, (size_t)n);
        left -= (uint64_t)n;
    }
    close(fd);
    out_zero((BLOCK - (st->size % BLOCK)) % BLOCK);
}

static char *join(const char *dir, const char *leaf) {
    size_t a = strlen(dir), b = strlen(leaf);
    char *s = (char *)malloc(a + b + 2);
    if (!s) {
        dprintf(STDERR_FILENO, "tar: out of memory\n");
        exit(2);
    }
    memcpy(s, dir, a);
    s[a] = '/';
    memcpy(s + a + 1, leaf, b + 1);
    return s;
}

static void sort_names(char **v, int n) {
    /* insertion sort: a directory holds tens of names */
    for (int i = 1; i < n; i++) {
        char *key = v[i];
        int j = i - 1;
        while (j >= 0 && strcmp(v[j], key) > 0) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = key;
    }
}

static void archive_path(const char *path, const char *name);

static void archive_dir(const char *path, const char *name) {
    int dfd = open(path, O_RDONLY);
    if (dfd < 0) {
        dprintf(STDERR_FILENO, "tar: %s: cannot open\n", path);
        exit(2);
    }
    struct malix_stat st;
    if (lstat(path, &st) != 0) {
        dprintf(STDERR_FILENO, "tar: %s: cannot stat\n", path);
        exit(2);
    }
    size_t n = strlen(name);
    char *dname = (char *)malloc(n + 2);
    if (!dname) {
        dprintf(STDERR_FILENO, "tar: out of memory\n");
        exit(2);
    }
    memcpy(dname, name, n);
    dname[n] = '/';
    dname[n + 1] = '\0';
    write_header(dname, st.mode, 0, '5', NULL);

    char **names = NULL;
    int count = 0, cap = 0;
    struct malix_dirent de;
    for (uint32_t i = 0; readdir(dfd, i, &de) > 0; i++) {
        if (strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0) {
            continue;
        }
        if (count == cap) {
            int ncap = cap ? cap * 2 : 64;
            char **nv = (char **)realloc(names, (size_t)ncap * sizeof(char *));
            if (!nv) {
                dprintf(STDERR_FILENO, "tar: out of memory\n");
                exit(2);
            }
            names = nv;
            cap = ncap;
        }
        names[count++] = join(name, de.name);
    }
    close(dfd);
    sort_names(names, count);
    for (int i = 0; i < count; i++) {
        char *child_path = join(path, names[i] + n + (n ? 1 : 0));
        archive_path(child_path, names[i]);
        free(child_path);
    }
    for (int i = 0; i < count; i++) {
        free(names[i]);
    }
    free(names);
    free(dname);
}

/* one operand: a file's contents, a directory and everything below it, or a
 * link as the link it is: the last name is not gone through */
static void archive_path(const char *path, const char *name) {
    struct malix_stat st;
    if (lstat(path, &st) != 0) {
        dprintf(STDERR_FILENO, "tar: %s: cannot stat\n", path);
        exit(2);
    }
    if (st.type == FT_DIR) {
        archive_dir(path, name);
    } else if (st.type == FT_FILE) {
        archive_file(path, name, &st);
    } else if (st.type == FT_LNK) {
        archive_link(path, name, &st);
    } else {
        dprintf(STDERR_FILENO, "tar: %s: not a file or a directory\n", path);
        exit(2);
    }
}

/* The names are taken in the order they stand, each in the directory the
 * -C options before it have brought tar to; a -C is relative to the one
 * before it, as GNU tar reads them */
static void create(const char *archive, int argc, char **argv) {
    int names = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-C") != 0 && strcmp(argv[i], "--directory") != 0) {
            names++;
        }
    }
    if (names == 0) {
        dprintf(STDERR_FILENO, "tar: nothing to archive\n");
        exit(2);
    }

    /* the archive is made where tar was started, whatever -C comes after */
    ofd = open_mode(archive, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (ofd < 0) {
        dprintf(STDERR_FILENO, "tar: %s: cannot create\n", archive);
        exit(2);
    }
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-C") == 0 || strcmp(a, "--directory") == 0) {
            if (++i >= argc) {
                dprintf(STDERR_FILENO, "tar: -C needs a directory\n");
                exit(2);
            }
            if (chdir(argv[i]) != 0) {
                dprintf(STDERR_FILENO, "tar: %s: cannot change directory\n", argv[i]);
                exit(2);
            }
            continue;
        }
        /* the name without the slashes at its end: "./" for "." itself */
        char clean[PATH_MAX];
        size_t l = strlen(a);
        if (l == 0 || l >= sizeof(clean)) {
            dprintf(STDERR_FILENO, "tar: %s: not a name\n", a);
            exit(2);
        }
        memcpy(clean, a, l + 1);
        while (l > 1 && clean[l - 1] == '/') {
            clean[--l] = '\0';
        }
        archive_path(clean, clean);
    }
    out_zero(2 * BLOCK);
    size_t tail = (size_t)((RECORD - (ototal % RECORD)) % RECORD);
    out_zero(tail);
    if (olen > 0 && write(ofd, obuf, olen) != (ssize_t)olen) {
        dprintf(STDERR_FILENO, "tar: write error\n");
        exit(2);
    }
    close(ofd);
}

static void list(const char *archive) {
    int fd = open(archive, O_RDONLY);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "tar: %s: cannot open\n", archive);
        exit(2);
    }
    static uint8_t hb[BLOCK];
    for (;;) {
        ssize_t n = read(fd, hb, BLOCK);
        if (n < 0) {
            dprintf(STDERR_FILENO, "tar: %s: read error\n", archive);
            exit(2);
        }
        if (n != BLOCK) {
            break;
        }
        bool zero = true;
        for (int i = 0; i < BLOCK; i++) {
            if (hb[i] != 0) {
                zero = false;
                break;
            }
        }
        if (zero) {
            break;
        }
        char name[101];
        memcpy(name, hb, 100);
        name[100] = '\0';
        puts(name);
        uint64_t size = 0;
        get_octal(hb + 124, 11, &size);
        size_t pad = (size_t)((BLOCK - (size % BLOCK)) % BLOCK);
        /* past the contents: no lseek, so read and drop */
        static uint8_t sink[BLOCK];
        for (uint64_t left = size + pad; left > 0;) {
            size_t take = left < BLOCK ? (size_t)left : BLOCK;
            if (read(fd, sink, take) != (ssize_t)take) {
                break;
            }
            left -= take;
        }
    }
    close(fd);
}

/* The GNU options that say what this tar is by itself, and change nothing
 * here: accepted, that the one line GNU tar is given works on Malix */
static bool is_what_this_tar_is(const char *a) {
    static const char *const ours[] = {
        "--sort=name", "--numeric-owner", "--format=ustar", "--hard-dereference",
        "--mtime=@0", "--owner=0", "--group=0",
    };
    for (size_t i = 0; i < sizeof(ours) / sizeof(ours[0]); i++) {
        if (strcmp(a, ours[i]) == 0) {
            return true;
        }
    }
    return false;
}

int main(int argc, char **argv) {
    bool create_mode = false, list_mode = false;
    const char *archive = NULL;
    char **rest = (char **)malloc((size_t)argc * sizeof(char *));
    int nrest = 0;
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (strcmp(a, "-C") == 0 || strcmp(a, "--directory") == 0) {
            /* -C stands among the names and holds for the ones after it,
             * as GNU tar reads it: it goes to them with its directory */
            if (i + 1 >= argc) {
                usage();
            }
            rest[nrest++] = a;
            rest[nrest++] = argv[++i];
        } else if (strncmp(a, "--", 2) == 0) {
            /* the long options: two that say what to do, and the rest
             * that say what this tar already is */
            if (strcmp(a, "--create") == 0) {
                create_mode = true;
            } else if (strcmp(a, "--list") == 0) {
                list_mode = true;
            } else if (strncmp(a, "--file=", 7) == 0) {
                archive = a + 7;
            } else if (!is_what_this_tar_is(a)) {
                usage();
            }
        } else if (a[0] == '-' && a[1] != '\0') {
            /* short options, bundled or each with its own argument */
            for (int j = 1; a[j]; j++) {
                switch (a[j]) {
                case 'c':
                    create_mode = true;
                    break;
                case 't':
                    list_mode = true;
                    break;
                case 'f':
                    if (a[j + 1]) {
                        archive = a + j + 1;
                    } else if (i + 1 < argc) {
                        archive = argv[++i];
                    } else {
                        usage();
                    }
                    j = (int)strlen(a) - 1;
                    break;
                default:
                    usage();
                }
            }
        } else {
            rest[nrest++] = a;
        }
    }
    if (create_mode == list_mode || !archive) {
        usage();
    }
    if (list_mode) {
        list(archive);
        return 0;
    }
    create(archive, nrest, rest);
    return 0;
}
