/*
 * rt_linux.c - minimal freestanding runtime over raw Linux AArch64 syscalls.
 * Used to (a) link mcc-host natively in the container and (b) run
 * mcc-produced userland programs natively during development.
 * Static link only (-nostdlib -static): no libc, no dynamic loader.
 */
#include <stddef.h>
#include <stdarg.h>

typedef unsigned char  uint8_t;
typedef unsigned int   uint32_t;
typedef unsigned long  uint64_t;
typedef long           int64_t;
typedef unsigned long  size_t;
typedef long           ssize_t;

#define SYS_GETCWD   17
#define SYS_UNLINKAT 35
#define SYS_OPENAT   56
#define SYS_CLOSE    57
#define SYS_READ     63
#define SYS_WRITE    64
#define SYS_EXIT     93
#define SYS_EXIT_GROUP 94
#define SYS_BRK      214
#define SYS_MMAP     222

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
    return (ssize_t)sys_call(SYS_READ, fd, (long)buf, (long)n, 0, 0, 0);
}

ssize_t write(int fd, const void *buf, size_t n) {
    return (ssize_t)sys_call(SYS_WRITE, fd, (long)buf, (long)n, 0, 0, 0);
}

int close(int fd) {
    return (int)sys_call(SYS_CLOSE, fd, 0, 0, 0, 0, 0);
}

int unlink(const char *path) {
    return (int)sys_call(SYS_UNLINKAT, -100L /* AT_FDCWD */, (long)path, 0, 0, 0, 0);
}

void exit(int code) {
    sys_call(SYS_EXIT_GROUP, code, 0, 0, 0, 0, 0);
    for (;;) {
    }
}

void _exit(int code) {
    sys_call(SYS_EXIT_GROUP, code, 0, 0, 0, 0, 0);
    for (;;) {
    }
}

/* open with what a new file gets, its permission bits: the mode goes to
 * Linux as it is, for the host's umask to take from it */
int open_mode(const char *path, uint32_t flags, uint32_t mode) {
    long hflags = (long)(flags & 3u);
    if (flags & 0x40u) {
        hflags |= 0x40;
    }
    if (flags & 0x80u) {
        hflags |= 0x80;
    }
    if (flags & 0x200u) {
        hflags |= 0x200;
    }
    if (flags & 0x400u) {
        hflags |= 0x400;
    }
    return (int)sys_call(SYS_OPENAT, -100L, (long)path, hflags, (long)(mode & 07777u), 0, 0);
}

/* open with the Malix/Linux flag values.  A file this makes gets 0666 less
 * the umask, as the open of Malix's library gives it: the same number goes
 * to Linux, and the host's umask takes its share */
int open(const char *path, uint32_t flags, ...) {
    return open_mode(path, flags, 0666u);
}

/* ---- heap: simple brk-bump allocator (mcc never frees live data) ---- */

static long cur_brk_storage;

static void *sys_sbrk(long inc) {
    if (cur_brk_storage == 0) {
        cur_brk_storage = (long)sys_call(SYS_BRK, 0, 0, 0, 0, 0, 0);
        if (cur_brk_storage < 0) {
            return (void *)-1L;
        }
    }
    if (inc == 0) {
        return (void *)cur_brk_storage;
    }
    long target = cur_brk_storage + inc;
    long res = (long)sys_call(SYS_BRK, target, 0, 0, 0, 0, 0);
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

/* ---- formatted output (%d %i %u %o %x %X %c %s %p %%), with l, ll and z ---- */

static void fmt_emit(int fd, const char *s, size_t n) {
    while (n > 0) {
        long w = write(fd, s, n);
        if (w <= 0) {
            return;
        }
        s += w;
        n -= (size_t)w;
    }
}

static void fmt_num(char *buf, int *pn, unsigned long v, int base, int upper) {
    char tmp[24];
    int n = 0;
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    if (v == 0) {
        tmp[n++] = '0';
    }
    while (v > 0) {
        tmp[n++] = dig[v % (unsigned long)base];
        v /= (unsigned long)base;
    }
    while (n > 0) {
        buf[(*pn)++] = tmp[--n];
    }
}

static void fmt_val(int fd, const char **pfmt, va_list *ap) {
    const char *fmt = *pfmt;
    char buf[32];
    int n = 0;
    /* without a length modifier the argument is an int: a caller may leave
     * the upper half of its register unspecified */
    int lmod = 0;
    if (*fmt == 'l') {
        fmt++;
        if (*fmt == 'l') {
            fmt++;
        }
        lmod = 1;
    }
    if (*fmt == 'z') {
        fmt++;
        lmod = 1;
    }
    unsigned long uv;
    switch (*fmt) {
    case 'd':
    case 'i': {
        long v = lmod ? va_arg(*ap, long) : (long)va_arg(*ap, int);
        if (v < 0) {
            buf[n++] = '-';
            uv = (unsigned long)(-(v + 1)) + 1UL;
        } else {
            uv = (unsigned long)v;
        }
        fmt_num(buf, &n, uv, 10, 0);
        break;
    }
    case 'u':
    case 'o':
    case 'x':
    case 'X':
        uv = lmod ? va_arg(*ap, unsigned long)
                  : (unsigned long)va_arg(*ap, unsigned int);
        fmt_num(buf, &n, uv, *fmt == 'u' ? 10 : *fmt == 'o' ? 8 : 16,
                *fmt == 'X');
        break;
    case 'p':
        uv = (unsigned long)va_arg(*ap, void *);
        buf[n++] = '0';
        buf[n++] = 'x';
        fmt_num(buf, &n, uv, 16, 0);
        break;
    case 'c':
        buf[n++] = (char)va_arg(*ap, int);
        break;
    case 's': {
        const char *s = va_arg(*ap, const char *);
        if (!s) {
            s = "(null)";
        }
        fmt_emit(fd, s, strlen(s));
        *pfmt = fmt + 1;
        return;
    }
    case '%':
        buf[n++] = '%';
        break;
    default:
        buf[n++] = '%';
        buf[n++] = *fmt;
        break;
    }
    *pfmt = fmt + 1;
    fmt_emit(fd, buf, (size_t)n);
}

static void vfmt(int fd, const char *fmt, va_list ap) {
    while (*fmt) {
        if (*fmt == '%') {
            fmt++;
            fmt_val(fd, &fmt, &ap);
        } else {
            const char *start = fmt;
            while (*fmt && *fmt != '%') {
                fmt++;
            }
            fmt_emit(fd, start, (size_t)(fmt - start));
        }
    }
}

void dprintf(int fd, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfmt(fd, fmt, ap);
    va_end(ap);
}

void printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfmt(1, fmt, ap);
    va_end(ap);
}

void puts(const char *s) {
    write(1, s, strlen(s));
    write(1, "\n", 1);
}

void putchar(char c) {
    write(1, &c, 1);
}
