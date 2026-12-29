#include "ulibc.h"

/* chmod: change the permission bits of files.
 *
 *     chmod [-R] MODE <file>...
 *
 * MODE is octal, 07777 at the most, or changes to the bits a file has, for
 * some of who it answers: [ugoa]*[+-=][rwx], a few of these apart by commas.
 * -R goes down every directory named.  The bits are enforced now, at every
 * open, exec and rename, so a script made with echo is run after a chmod. */

static const char *mode_text;
static bool is_change;

static bool parse_octal(const char *s, uint32_t *mode) {
    uint32_t v = 0;
    if (*s == '\0') {
        return false;
    }
    for (; *s; s++) {
        if (*s < '0' || *s > '7') {
            return false;
        }
        v = (v << 3) | (uint32_t)(*s - '0');
    }
    *mode = v;
    return (v & ~07777U) == 0;
}

/* one [ugoa][+-=][rwx]: what it makes of the bits MODE */
static bool parse_change(const char *s, uint32_t *mode) {
    uint32_t who = 0;
    for (; *s == 'u' || *s == 'g' || *s == 'o' || *s == 'a'; s++) {
        who |= (*s == 'u') ? 04700 : (*s == 'g') ? 02070 : (*s == 'o') ? 01007 : 07777;
    }
    if (who == 0) {
        who = 0777;    /* no one named: the three classes, and the other bits kept */
    }
    char op = *s++;
    if (op != '+' && op != '-' && op != '=') {
        return false;
    }
    uint32_t bits = 0;
    for (; *s; s++) {
        if (*s == 'r') {
            bits |= 0444;
        } else if (*s == 'w') {
            bits |= 0222;
        } else if (*s == 'x') {
            bits |= 0111;
        } else {
            return false;
        }
    }
    bits &= who;
    if (op == '+') {
        *mode |= bits;
    } else if (op == '-') {
        *mode &= ~bits;
    } else {
        *mode = (*mode & ~who) | bits;
    }
    return true;
}

/* the octal word, or each change of the list, made of the bits MODE */
static bool parse_mode(const char *s, uint32_t *mode) {
    if (!is_change) {
        return parse_octal(s, mode);
    }
    for (;;) {
        char one[NAME_MAX];
        size_t n = 0;
        while (*s && *s != ',' && n < sizeof(one) - 1) {
            one[n++] = *s++;
        }
        one[n] = '\0';
        if (!parse_change(one, mode)) {
            return false;
        }
        if (*s == '\0') {
            return true;
        }
        if (*s != ',') {
            return false;
        }
        s++;
    }
}

/* what a file of the bits NOW is given */
static uint32_t bits_for(uint32_t now) {
    return parse_mode(mode_text, &now) ? (now & 07777) : now;
}

static int apply(const char *path, bool recurse, int depth);

static int apply_tree(const char *dir, bool recurse, int depth) {
    int fd = open(dir, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    int rc = 0;
    static char sub[PATH_MAX];
    size_t n = strlen(dir);
    if (n + 2 >= sizeof(sub)) {
        close(fd);
        return -1;
    }
    memcpy(sub, dir, n + 1);
    if (sub[n - 1] != '/') {
        sub[n++] = '/';
        sub[n] = '\0';
    }
    for (uint32_t i = 0;; i++) {
        struct malix_dirent de;
        if (readdir(fd, i, &de) < 0) {
            break;
        }
        if (strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0) {
            continue;
        }
        if (n + strlen(de.name) >= sizeof(sub)) {
            rc = -1;
            continue;
        }
        strcpy(sub + n, de.name);
        if (apply(sub, recurse, depth + 1) < 0) {
            dprintf(STDERR_FILENO, "chmod: cannot change '%s'\n", sub);
            rc = -1;
        }
    }
    close(fd);
    return rc;
}

static int apply(const char *path, bool recurse, int depth) {
    struct malix_stat st;
    if (stat(path, &st) < 0) {
        return -1;
    }
    if (chmod(path, bits_for(st.mode)) < 0) {
        return -1;
    }
    if (recurse && st.type == FT_DIR && depth < 16) {
        return apply_tree(path, recurse, depth);
    }
    return 0;
}

int main(int argc, char **argv) {
    bool recurse = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] != '\0'; i++) {
        if (strcmp(argv[i], "-R") == 0) {
            recurse = true;
        } else {
            dprintf(STDERR_FILENO, "chmod: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }
    if (i + 1 >= argc) {
        dprintf(STDERR_FILENO, "usage: chmod [-R] MODE <file>...\n");
        return 1;
    }
    mode_text = argv[i];
    is_change = !(mode_text[0] >= '0' && mode_text[0] <= '7');
    uint32_t probe = 0;
    if (!parse_mode(mode_text, &probe)) {
        dprintf(STDERR_FILENO, "chmod: invalid mode '%s'\n", mode_text);
        return 1;
    }
    int rc = 0;
    for (i++; i < argc; i++) {
        if (apply(argv[i], recurse, 0) < 0) {
            dprintf(STDERR_FILENO, "chmod: cannot change '%s'\n", argv[i]);
            rc = 1;
        }
    }
    return rc;
}
