#include "ulibc.h"
#include <stdarg.h>

extern int64_t __malix_syscall(uint64_t num, uint64_t a0, uint64_t a1, uint64_t a2);

/* --- Syscall wrappers --- */

void exit(int code) {
    __malix_syscall(SYS_EXIT, (uint64_t)code, 0, 0);
    for (;;) {
    }
}

pid_t fork(void) {
    return (pid_t)__malix_syscall(SYS_FORK, 0, 0, 0);
}

int exec(const char *path, char *const argv[]) {
    return (int)__malix_syscall(SYS_EXEC, (uint64_t)path, (uint64_t)argv, 0);
}

pid_t waitpid(pid_t pid, int *status) {
    return (pid_t)__malix_syscall(SYS_WAITPID, (uint64_t)pid, (uint64_t)status, 0);
}

pid_t getpid(void) {
    return (pid_t)__malix_syscall(SYS_GETPID, 0, 0, 0);
}

void yield(void) {
    __malix_syscall(SYS_YIELD, 0, 0, 0);
}

void msleep(uint64_t ms) {
    __malix_syscall(SYS_SLEEP, ms, 0, 0);
}

ssize_t read(int fd, void *buf, size_t count) {
    return (ssize_t)__malix_syscall(SYS_READ, (uint64_t)fd, (uint64_t)buf, (uint64_t)count);
}

ssize_t write(int fd, const void *buf, size_t count) {
    return (ssize_t)__malix_syscall(SYS_WRITE, (uint64_t)fd, (uint64_t)buf, (uint64_t)count);
}

int open(const char *path, uint32_t flags) {
    return (int)__malix_syscall(SYS_OPEN, (uint64_t)path, (uint64_t)flags, 0);
}

int close(int fd) {
    return (int)__malix_syscall(SYS_CLOSE, (uint64_t)fd, 0, 0);
}

int stat(const char *path, struct malix_stat *st) {
    return (int)__malix_syscall(SYS_STAT, (uint64_t)path, (uint64_t)st, 0);
}

int readdir(int fd, uint32_t index, struct malix_dirent *de) {
    return (int)__malix_syscall(SYS_READDIR, (uint64_t)fd, (uint64_t)index, (uint64_t)de);
}

int mkdir(const char *path) {
    return (int)__malix_syscall(SYS_MKDIR, (uint64_t)path, 0, 0);
}

int unlink(const char *path) {
    return (int)__malix_syscall(SYS_UNLINK, (uint64_t)path, 0, 0);
}

int chdir(const char *path) {
    return (int)__malix_syscall(SYS_CHDIR, (uint64_t)path, 0, 0);
}

int getcwd(char *buf, size_t size) {
    return (int)__malix_syscall(SYS_GETCWD, (uint64_t)buf, (uint64_t)size, 0);
}

int dup2(int oldfd, int newfd) {
    return (int)__malix_syscall(SYS_DUP2, (uint64_t)oldfd, (uint64_t)newfd, 0);
}

int pipe(int fds[2]) {
    return (int)__malix_syscall(SYS_PIPE, (uint64_t)fds, 0, 0);
}

int uname(struct malix_utsname *u) {
    return (int)__malix_syscall(SYS_UNAME, (uint64_t)u, 0, 0);
}

int ps(struct malix_procinfo *buf, int max_count) {
    return (int)__malix_syscall(SYS_PS, (uint64_t)buf, (uint64_t)max_count, 0);
}

int meminfo(struct malix_meminfo *mi) {
    return (int)__malix_syscall(SYS_MEMINFO, (uint64_t)mi, 0, 0);
}

int64_t uptime_ms(void) {
    return __malix_syscall(SYS_UPTIME, 0, 0, 0);
}

int reboot(uint32_t cmd) {
    return (int)__malix_syscall(SYS_REBOOT, (uint64_t)cmd, 0, 0);
}

/* --- Memory & string helpers --- */

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (n--) {
            *d++ = *s++;
        }
    } else if (d > s) {
        d += n;
        s += n;
        while (n--) {
            *--d = *--s;
        }
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) {
        *d++ = (uint8_t)c;
    }
    return dst;
}

size_t strlen(const char *s) {
    size_t len = 0;
    while (s[len]) {
        len++;
    }
    return len;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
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
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

char *strcpy(char *dst, const char *src) {
    char *ret = dst;
    while ((*dst++ = *src++) != '\0') {
    }
    return ret;
}

char *strncpy(char *dst, const char *src, size_t n) {
    size_t i = 0;
    for (; i < n && src[i]; i++) {
        dst[i] = src[i];
    }
    for (; i < n; i++) {
        dst[i] = '\0';
    }
    return dst;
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

/* --- Buffered formatted output --- */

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
    struct out_buf ob = { .fd = fd, .len = 0 };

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
    write(STDOUT_FILENO, s, strlen(s));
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
