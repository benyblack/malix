/*
 * rt_linux.c - minimal freestanding runtime over raw Linux AArch64 syscalls.
 * Used to (a) link mcc-host natively in the container and (b) run
 * Malix's programs natively during development: the build tools among them,
 * which are tried against GNU make and GNU tar here before Malix runs them.
 * Static link only (-nostdlib -static): no libc, no dynamic loader.
 *
 * The functions are those of Malix's library, and its header says what they
 * are: this includes user/lib/ulibc.h, so that gcc checks every definition
 * below against the words mcc compiles a program with.
 */
#include <stddef.h>
#include <stdarg.h>
#include "ulibc.h"

#define LS_GETCWD     17
#define LS_MKDIRAT    34
#define LS_UNLINKAT   35
#define LS_SYMLINKAT  36
#define LS_CHDIR      49
#define LS_FCHMODAT   53
#define LS_OPENAT     56
#define LS_CLOSE      57
#define LS_GETDENTS64 61
#define LS_LSEEK      62
#define LS_READ       63
#define LS_WRITE      64
#define LS_NEWFSTATAT 79
#define LS_READLINKAT 78
#define LS_UTIMENSAT  88
#define LS_EXIT_GROUP 94
#define LS_KILL       129
#define LS_RT_SIGACTION 134
#define LS_GETPID     172
#define LS_BRK        214
#define LS_CLONE      220
#define LS_MMAP       222
#define LS_EXECVE     221
#define LS_WAIT4      260

#define AT_FDCWD (-100L)
#define AT_SYMLINK_NOFOLLOW 0x100

void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);

static long sys_call(long num, long a0, long a1, long a2, long a3, long a4,
                     long a5) {
    register long x8 __asm__("x8") = num;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ __volatile__("svc #0"
                         : "=r"(x0)
                         : "r"(x8), "0"(x0), "r"(x1), "r"(x2), "r"(x3),
                           "r"(x4), "r"(x5)
                         : "memory", "cc");
    return x0;
}

ssize_t read(int fd, void *buf, size_t n) {
    return (ssize_t)sys_call(LS_READ, fd, (long)buf, (long)n, 0, 0, 0);
}

ssize_t write(int fd, const void *buf, size_t n) {
    return (ssize_t)sys_call(LS_WRITE, fd, (long)buf, (long)n, 0, 0, 0);
}

/* open with what a new file gets, its permission bits: the mode goes to
 * Linux as it is, for the host's umask to take from it */
int open_mode(const char *path, uint32_t flags, uint32_t mode) {
    /* the flag values are Linux's, the six a Malix program passes through
     * this runtime; the rest are Malix's numbers and mean nothing here */
    long hflags = (long)(flags & 3u);
    if (flags & O_CREAT) {
        hflags |= 0x40;
    }
    if (flags & O_EXCL) {
        hflags |= 0x80;
    }
    if (flags & O_TRUNC) {
        hflags |= 0x200;
    }
    if (flags & O_APPEND) {
        hflags |= 0x400;
    }
    if (flags & O_NONBLOCK) {
        hflags |= 0x800;
    }
    if (flags & O_DIRECTORY) {
        hflags |= 0x4000;
    }
    return (int)sys_call(LS_OPENAT, AT_FDCWD, (long)path, hflags, (long)(mode & 07777u), 0, 0);
}

/* open with the Malix/Linux flag values.  A file this makes gets 0666 less
 * the umask, as the open of Malix's library gives it: the same number goes
 * to Linux, and the host's umask takes its share */
int open(const char *path, uint32_t flags) {
    return open_mode(path, flags, 0666u);
}

int unlink(const char *path) {
    return (int)sys_call(LS_UNLINKAT, AT_FDCWD, (long)path, 0, 0, 0, 0);
}

void exit(int code) {
    sys_call(LS_EXIT_GROUP, code, 0, 0, 0, 0, 0);
    for (;;) {
    }
}

/* ---- files, as Malix's library tells of them ---- */

struct linux_stat {
    uint64_t dev;
    uint64_t ino;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint64_t rdev;
    uint64_t pad1;
    int64_t  size;
    int32_t  blksize;
    int32_t  pad2;
    int64_t  blocks;
    int64_t  atime;
    int64_t  atime_nsec;
    int64_t  mtime;
    int64_t  mtime_nsec;
    int64_t  ctime;
    int64_t  ctime_nsec;
    uint32_t unused[2];
};

static int stat_of(const char *path, struct malix_stat *st, long flags) {
    struct linux_stat ls;
    long r = sys_call(LS_NEWFSTATAT, AT_FDCWD, (long)path, (long)&ls, flags, 0, 0);
    if (r < 0) {
        return (int)r;
    }
    uint32_t kind = ls.mode & 0170000u;
    uint32_t type = FT_FILE;
    if (kind == 0040000u) {
        type = FT_DIR;
    } else if (kind == 0010000u) {
        type = FT_PIPE;
    } else if (kind == 0140000u) {
        type = FT_SOCK;
    } else if (kind == 0020000u || kind == 0060000u) {
        type = FT_DEV;
    } else if (kind == 0120000u) {
        type = FT_LNK;
    }
    st->type     = type;
    st->size     = (uint32_t)ls.size;
    st->ino      = (uint32_t)ls.ino;
    st->mode     = ls.mode & 07777u;
    st->mtime_ns = (uint64_t)ls.mtime * 1000000000ul + (uint64_t)ls.mtime_nsec;
    return 0;
}

int stat(const char *path, struct malix_stat *st) {
    return stat_of(path, st, 0);
}

/* the last name taken for what it is, a link included */
int lstat(const char *path, struct malix_stat *st) {
    return stat_of(path, st, AT_SYMLINK_NOFOLLOW);
}

/* what the link PATH names, in BUF as far as SIZE holds it: how many
 * characters that is, as Linux's call says it and Malix's */
ssize_t readlink(const char *path, char *buf, size_t size) {
    return (ssize_t)sys_call(LS_READLINKAT, AT_FDCWD, (long)path, (long)buf, (long)size, 0, 0);
}

/* a link at LINKPATH, naming TARGET */
int symlink(const char *target, const char *linkpath) {
    return (int)sys_call(LS_SYMLINKAT, (long)target, AT_FDCWD, (long)linkpath, 0, 0, 0);
}

int mkdir_mode(const char *path, uint32_t mode) {
    return (int)sys_call(LS_MKDIRAT, AT_FDCWD, (long)path, (long)(mode & 07777u), 0, 0, 0);
}

int mkdir(const char *path) {
    return mkdir_mode(path, 0777u);
}

int chmod(const char *path, uint32_t mode) {
    return (int)sys_call(LS_FCHMODAT, AT_FDCWD, (long)path, (long)(mode & 07777u), 0, 0, 0);
}

struct linux_timespec {
    int64_t sec;
    int64_t nsec;
};

int utime(const char *path, const uint64_t *mtime_ns) {
    /* Linux takes two times, of access and of modification, where Malix
     * keeps one: both are set to it */
    struct linux_timespec ts[2];
    struct linux_timespec *times = NULL;
    if (mtime_ns) {
        ts[0].sec  = ts[1].sec  = (int64_t)(*mtime_ns / 1000000000ul);
        ts[0].nsec = ts[1].nsec = (int64_t)(*mtime_ns % 1000000000ul);
        times = ts;
    }
    return (int)sys_call(LS_UTIMENSAT, AT_FDCWD, (long)path, (long)times, 0, 0, 0);
}

int chdir(const char *path) {
    return (int)sys_call(LS_CHDIR, (long)path, 0, 0, 0, 0, 0);
}

/* Malix's getcwd says 0 for a path written; Linux says how long it is */
int getcwd(char *buf, size_t size) {
    long r = sys_call(LS_GETCWD, (long)buf, (long)size, 0, 0, 0, 0);
    return r < 0 ? (int)r : 0;
}

/* readdir(fd, index, entry) names the INDEXth entry of a directory on every
 * call, where Linux hands a directory out once, as a stream: the entries of
 * a directory are read out in full when its first entry is asked for, and
 * kept for the descriptor until it is closed.  Their size and number are
 * had by asking after each by name, under the directory the process is in,
 * as the build tools read directories: by a path from where they are, and
 * without a chdir while one is open */
struct dirlist {
    int                  fd;
    uint32_t             n;
    struct malix_dirent *ents;
    struct dirlist      *next;
};

static struct dirlist *dirlists;

static struct dirlist *dirlist_of(int fd) {
    for (struct dirlist *dl = dirlists; dl; dl = dl->next) {
        if (dl->fd == fd) {
            return dl;
        }
    }
    return NULL;
}

struct linux_dirent64 {
    uint64_t ino;
    int64_t  off;
    uint16_t reclen;
    uint8_t  type;
    char     name[];
};

/* The kind Linux tells of an entry, in Malix's words: 0, which is a file
 * system that says nothing, comes back as a file, to be asked after */
static uint32_t direntry_type(uint8_t t) {
    switch (t) {
    case 2:  return FT_DIR;
    case 3:  return FT_DEV;
    case 4:  return FT_DEV;
    case 6:  return FT_SOCK;
    case 10: return FT_LNK;
    default: return FT_FILE;
    }
}

static int dirlist_build(int fd) {
    /* from the first entry again, where an earlier asking left off */
    sys_call(LS_LSEEK, fd, 0, 0, 0, 0, 0);

    uint32_t cap = 32;
    struct malix_dirent *ents = (struct malix_dirent *)malloc(cap * sizeof(*ents));
    if (!ents) {
        return -ENOMEM;
    }
    uint32_t n = 0;

    char cwd[PATH_MAX];
    cwd[0] = '\0';
    getcwd(cwd, sizeof(cwd));
    size_t cwdlen = strlen(cwd);

    uint8_t buf[4096];
    for (;;) {
        long got = sys_call(LS_GETDENTS64, fd, (long)buf, (long)sizeof(buf), 0, 0, 0);
        if (got < 0) {
            return (int)got;
        }
        if (got == 0) {
            break;
        }
        for (long off = 0; off < got; ) {
            long left = got - off;
            if (left < 24) {
                break;
            }
            struct linux_dirent64 *de = (struct linux_dirent64 *)(buf + off);
            if (de->reclen < 24 || de->reclen > left) {
                break;
            }
            off += de->reclen;
            /* the name ends inside its record, or it is none */
            const char *name = (const char *)de->name;
            size_t room = (size_t)(de->reclen - 19);
            size_t len = 0;
            while (len + 1 < room && name[len] != '\0') {
                len++;
            }
            if (len + 1 > room || len == 0 || len >= NAME_MAX) {
                continue;
            }
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                continue;
            }
            if (n == cap) {
                struct malix_dirent *more = (struct malix_dirent *)realloc(ents, (size_t)cap * 2 * sizeof(*ents));
                if (!more) {
                    return -ENOMEM;
                }
                ents = more;
                cap *= 2;
            }
            struct malix_dirent *e = &ents[n];
            memset(e, 0, sizeof(*e));
            e->type = direntry_type(de->type);
            memcpy(e->name, name, len + 1);
            if (cwdlen + 1 + len < sizeof(cwd)) {
                cwd[cwdlen] = '/';
                memcpy(cwd + cwdlen + 1, name, len + 1);
                struct malix_stat st;
                if (stat(cwd, &st) == 0) {
                    e->ino  = st.ino;
                    e->size = st.size;
                    if (de->type == 0) {
                        e->type = st.type;
                    }
                }
            }
            n++;
        }
    }

    struct dirlist *dl = dirlist_of(fd);
    if (!dl) {
        dl = (struct dirlist *)malloc(sizeof(*dl));
        if (!dl) {
            return -ENOMEM;
        }
        dl->fd = fd;
        dl->next = dirlists;
        dirlists = dl;
    }
    dl->n = n;
    dl->ents = ents;
    return 0;
}

int readdir(int fd, uint32_t index, struct malix_dirent *de) {
    struct dirlist *dl = dirlist_of(fd);
    if (index == 0 || !dl) {
        int rc = dirlist_build(fd);
        if (rc != 0) {
            return rc;
        }
        dl = dirlist_of(fd);
    }
    if (index >= dl->n) {
        return 0;
    }
    memcpy(de, &dl->ents[index], sizeof(*de));
    return 1;
}

int close(int fd) {
    for (struct dirlist **pp = &dirlists; *pp; pp = &(*pp)->next) {
        if ((*pp)->fd == fd) {
            *pp = (*pp)->next;
            break;
        }
    }
    return (int)sys_call(LS_CLOSE, fd, 0, 0, 0, 0, 0);
}

/* ---- processes ---- */

pid_t fork(void) {
    /* clone makes the child fork does, in a copy of this address space,
     * and tells its parent when it ends (SIGCHLD), as waitpid expects */
    return (pid_t)sys_call(LS_CLONE, 17L, 0, 0, 0, 0, 0);
}

int exec(const char *path, char *const argv[]) {
    /* Linux wants an environment with them.  A Malix program has none, so
     * the one given here is empty: what a program runs with is the same */
    char *const noenv[1] = { NULL };
    return (int)sys_call(LS_EXECVE, (long)path, (long)argv, (long)noenv, 0, 0, 0);
}

/* Linux keeps a status as the signal in its low seven bits and the code in
 * the next eight; Malix as the code itself, or 128 and the signal */
static int malix_status(int w) {
    if (w == 0xffff) {
        return 0xffff;
    }
    if ((w & 0x7f) == 0x7f) {
        return 0x7f00 | ((w >> 8) & 0x7f);
    }
    if ((w & 0x7f) == 0) {
        return (w >> 8) & 0x7f;
    }
    return 128 + (w & 0x7f);
}

pid_t waitpid(pid_t pid, int *status, int options) {
    int w = 0;
    long r = sys_call(LS_WAIT4, (long)pid, (long)&w, (long)options, 0, 0, 0);
    if (r < 0) {
        return (pid_t)r;
    }
    if (status) {
        *status = malix_status(w);
    }
    return (pid_t)r;
}

pid_t getpid(void) {
    return (pid_t)sys_call(LS_GETPID, 0, 0, 0, 0, 0, 0);
}

int kill(pid_t pid, int sig) {
    return (int)sys_call(LS_KILL, (long)pid, (long)sig, 0, 0, 0, 0);
}

struct linux_sigaction {
    void         *handler;
    unsigned long flags;
    void         *restorer;
    unsigned long mask;
};

/* The end of a handler, which Linux has a program bring of its own */
__asm__(
    ".text\n"
    ".global rt_sigreturn\n"
    "rt_sigreturn:\n"
    "    mov x8, #139\n"
    "    svc #0\n"
);
extern void rt_sigreturn(void);

sighandler_t signal(int sig, sighandler_t handler) {
    struct linux_sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.handler  = (void *)handler;
    sa.flags    = 0x04000000UL; /* SA_RESTORER */
    sa.restorer = (void *)rt_sigreturn;
    struct linux_sigaction old;
    long r = sys_call(LS_RT_SIGACTION, (long)sig, (long)&sa, (long)&old, 8, 0, 0);
    if (r < 0) {
        return (sighandler_t)-1;
    }
    return (sighandler_t)old.handler;
}

/* ---- heap: simple brk-bump allocator (mcc never frees live data) ---- */

static long cur_brk_storage;

static void *sys_sbrk(long inc) {
    if (cur_brk_storage == 0) {
        cur_brk_storage = (long)sys_call(LS_BRK, 0, 0, 0, 0, 0, 0);
        if (cur_brk_storage < 0) {
            return (void *)-1L;
        }
    }
    if (inc == 0) {
        return (void *)cur_brk_storage;
    }
    long target = cur_brk_storage + inc;
    long res = (long)sys_call(LS_BRK, target, 0, 0, 0, 0, 0);
    if (res != target) {
        return (void *)-1L;
    }
    long old = cur_brk_storage;
    cur_brk_storage = res;
    return (void *)old;
}

void *malloc(size_t size) {
    if (size > 0x40000000UL) {
        return NULL;
    }
    size = (size + 15UL) & ~15UL;
    void *p = sys_sbrk((long)(size + 16));
    if (p == (void *)-1L) {
        return NULL;
    }
    *(size_t *)p = size;
    return (uint8_t *)p + 16;
}

void *calloc(size_t nmemb, size_t size) {
    size_t total = nmemb * size;
    void *p = malloc(total);
    if (p) {
        memset(p, 0, total);
    }
    return p;
}

void free(void *ptr) {
    (void)ptr;
}

void *realloc(void *ptr, size_t size) {
    if (!ptr) {
        return malloc(size);
    }
    if (size == 0) {
        return NULL;
    }
    void *np = malloc(size);
    if (!np) {
        return NULL;
    }
    size_t old = *(size_t *)((uint8_t *)ptr - 16);
    if (old > size) {
        old = size;
    }
    memcpy(np, ptr, old);
    return np;
}

/* ---- string/memory ---- */

void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *dd = (uint8_t *)d;
    const uint8_t *ss = (const uint8_t *)s;
    while (n--) {
        *dd++ = *ss++;
    }
    return d;
}

void *memmove(void *d, const void *s, size_t n) {
    uint8_t *dd = (uint8_t *)d;
    const uint8_t *ss = (const uint8_t *)s;
    if (dd < ss) {
        while (n--) {
            *dd++ = *ss++;
        }
    } else if (dd > ss) {
        dd += n;
        ss += n;
        while (n--) {
            *--dd = *--ss;
        }
    }
    return d;
}

void *memset(void *d, int c, size_t n) {
    uint8_t *dd = (uint8_t *)d;
    while (n--) {
        *dd++ = (uint8_t)c;
    }
    return d;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    while (n--) {
        if (*pa != *pb) {
            return (int)*pa - (int)*pb;
        }
        pa++;
        pb++;
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    while (n && *a && *a == *b) {
        a++;
        b++;
        n--;
    }
    if (n == 0) {
        return 0;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *strchr(const char *s, int c) {
    while (*s) {
        if (*s == (char)c) {
            return (char *)s;
        }
        s++;
    }
    return c == 0 ? (char *)s : NULL;
}

char *strcpy(char *d, const char *s) {
    char *r = d;
    while ((*d++ = *s++) != 0) {
    }
    return r;
}

char *strcat(char *d, const char *s) {
    char *r = d;
    while (*d) {
        d++;
    }
    while ((*d++ = *s++) != 0) {
    }
    return r;
}

char *strncpy(char *d, const char *s, size_t n) {
    size_t i = 0;
    for (; i < n && s[i]; i++) {
        d[i] = s[i];
    }
    for (; i < n; i++) {
        d[i] = '\0';
    }
    return d;
}

int atoi(const char *s) {
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    int sign = 1;
    if (*s == '-') {
        sign = -1;
        s++;
    } else if (*s == '+') {
        s++;
    }
    int v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return sign * v;
}

/* ---- formatted output ---- */

/* The printf of Malix's library, as it stands in user/lib/ulibc.c, that a
 * program prints the same on either: width, the pad and the side, l and ll,
 * d i u o x X c s and %%.  Copied, as the two are not one file */

struct out_buf {
    int    fd;
    char   data[256];
    size_t len;
};

static void ob_flush(struct out_buf *ob) {
    if (ob->len > 0) {
        write(ob->fd, ob->data, ob->len);
        ob->len = 0;
    }
}

static void ob_putc(struct out_buf *ob, char c) {
    ob->data[ob->len++] = c;
    if (ob->len == sizeof(ob->data)) {
        ob_flush(ob);
    }
}

static void ob_puts(struct out_buf *ob, const char *s) {
    while (*s) {
        ob_putc(ob, *s++);
    }
}

static void ob_uint(struct out_buf *ob, uint64_t val, int base, bool upper,
                    int width, char pad, bool left_align) {
    static const char lo[] = "0123456789abcdef";
    static const char hi[] = "0123456789ABCDEF";
    const char *digits = upper ? hi : lo;
    char tmp[32];
    int n = 0;

    if (val == 0) {
        tmp[n++] = '0';
    } else {
        while (val > 0) {
            tmp[n++] = digits[val % (uint64_t)base];
            val /= (uint64_t)base;
        }
    }

    if (!left_align) {
        for (int i = n; i < width; i++) {
            ob_putc(ob, pad);
        }
    }
    for (int i = n - 1; i >= 0; i--) {
        ob_putc(ob, tmp[i]);
    }
    if (left_align) {
        for (int i = n; i < width; i++) {
            ob_putc(ob, ' ');
        }
    }
}

static void vdprintf(int fd, const char *fmt, va_list ap) {
    struct out_buf ob;
    ob.fd = fd;
    ob.len = 0;

    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            ob_putc(&ob, *fmt);
            continue;
        }
        fmt++;
        bool left = false;
        char pad = ' ';
        int width = 0;
        if (*fmt == '-') {
            left = true;
            fmt++;
        }
        if (*fmt == '0' && !left) {
            pad = '0';
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (*fmt - '0');
            fmt++;
        }
        bool is_long = false;
        if (*fmt == 'l') {
            is_long = true;
            fmt++;
            if (*fmt == 'l') {
                fmt++;
            }
        }
        switch (*fmt) {
        case 'c':
            ob_putc(&ob, (char)va_arg(ap, int));
            break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int len = (int)strlen(s);
            if (!left) {
                for (int i = len; i < width; i++) ob_putc(&ob, ' ');
            }
            ob_puts(&ob, s);
            if (left) {
                for (int i = len; i < width; i++) ob_putc(&ob, ' ');
            }
            break;
        }
        case 'd':
        case 'i': {
            int64_t v = is_long ? va_arg(ap, int64_t) : (int64_t)va_arg(ap, int);
            uint64_t uv;
            if (v < 0) {
                ob_putc(&ob, '-');
                uv = (uint64_t)(-(v + 1)) + 1UL;
                if (width > 0) width--;
            } else {
                uv = (uint64_t)v;
            }
            ob_uint(&ob, uv, 10, false, width, pad, left);
            break;
        }
        case 'u': {
            uint64_t v = is_long ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
            ob_uint(&ob, v, 10, false, width, pad, left);
            break;
        }
        case 'o': {
            uint64_t v = is_long ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
            ob_uint(&ob, v, 8, false, width, pad, left);
            break;
        }
        case 'x': {
            uint64_t v = is_long ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
            ob_uint(&ob, v, 16, false, width, pad, left);
            break;
        }
        case 'X': {
            uint64_t v = is_long ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
            ob_uint(&ob, v, 16, true, width, pad, left);
            break;
        }
        case '%':
            ob_putc(&ob, '%');
            break;
        default:
            ob_putc(&ob, '%');
            if (*fmt) ob_putc(&ob, *fmt);
            break;
        }
    }
    ob_flush(&ob);
}

void putchar(char c) {
    write(STDOUT_FILENO, &c, 1);
}

void puts(const char *s) {
    /* The line goes out as one write: nothing that another process writes
     * to the same terminal then comes between the text and its newline */
    char buf[512];
    size_t n = strlen(s);
    if (n < sizeof(buf)) {
        memcpy(buf, s, n);
        buf[n] = '\n';
        write(STDOUT_FILENO, buf, n + 1);
        return;
    }
    write(STDOUT_FILENO, s, n);
    putchar('\n');
}

void dprintf(int fd, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vdprintf(fd, fmt, ap);
    va_end(ap);
}

void printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vdprintf(STDOUT_FILENO, fmt, ap);
    va_end(ap);
}
