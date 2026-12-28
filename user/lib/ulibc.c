#include "ulibc.h"
#include <stdarg.h>

/* mmap varargs (fd, offset) */

extern int64_t __malix_syscall(uint64_t num, ...);

/* --- Syscall wrappers --- */

void exit(int code) {
    __malix_syscall(SYS_EXIT, (uint64_t)code, 0, 0, 0);
    for (;;) {
    }
}

pid_t fork(void) {
    return (pid_t)__malix_syscall(SYS_FORK, 0, 0, 0, 0);
}

int exec(const char *path, char *const argv[]) {
    return (int)__malix_syscall(SYS_EXEC, (uint64_t)path, (uint64_t)argv, 0, 0);
}

pid_t waitpid(pid_t pid, int *status, int options) {
    return (pid_t)__malix_syscall(SYS_WAITPID, (uint64_t)pid, (uint64_t)status, (uint64_t)options, 0);
}

pid_t getpid(void) {
    return (pid_t)__malix_syscall(SYS_GETPID, 0, 0, 0, 0);
}

void yield(void) {
    __malix_syscall(SYS_YIELD, 0, 0, 0, 0);
}

void msleep(uint64_t ms) {
    __malix_syscall(SYS_SLEEP, ms, 0, 0, 0);
}

ssize_t read(int fd, void *buf, size_t count) {
    return (ssize_t)__malix_syscall(SYS_READ, (uint64_t)fd, (uint64_t)buf, (uint64_t)count, 0);
}

ssize_t write(int fd, const void *buf, size_t count) {
    return (ssize_t)__malix_syscall(SYS_WRITE, (uint64_t)fd, (uint64_t)buf, (uint64_t)count, 0);
}

int open(const char *path, uint32_t flags) {
    /* A file this makes gets 0666, less the umask: 0644 as the system starts */
    return open_mode(path, flags, 0666);
}

int open_mode(const char *path, uint32_t flags, uint32_t mode) {
    return (int)__malix_syscall(SYS_OPEN, (uint64_t)path, (uint64_t)flags, (uint64_t)(mode & 07777), 0);
}

int close(int fd) {
    return (int)__malix_syscall(SYS_CLOSE, (uint64_t)fd, 0, 0, 0);
}

int stat(const char *path, struct malix_stat *st) {
    return (int)__malix_syscall(SYS_STAT, (uint64_t)path, (uint64_t)st, 0, 0);
}

int readdir(int fd, uint32_t index, struct malix_dirent *de) {
    return (int)__malix_syscall(SYS_READDIR, (uint64_t)fd, (uint64_t)index, (uint64_t)de, 0);
}

int mkdir(const char *path) {
    /* A directory this makes gets 0777, less the umask: 0755 as the system starts */
    return mkdir_mode(path, 0777);
}

int mkdir_mode(const char *path, uint32_t mode) {
    return (int)__malix_syscall(SYS_MKDIR, (uint64_t)path, (uint64_t)(mode & 07777), 0, 0);
}

int chmod(const char *path, uint32_t mode) {
    return (int)__malix_syscall(SYS_CHMOD, (uint64_t)path, (uint64_t)(mode & 07777), 0, 0);
}

int utime(const char *path, const uint64_t *mtime_ns) {
    return (int)__malix_syscall(SYS_UTIME, (uint64_t)path, (uint64_t)mtime_ns, 0, 0);
}

int unlink(const char *path) {
    return (int)__malix_syscall(SYS_UNLINK, (uint64_t)path, 0, 0, 0);
}

int lstat(const char *path, struct malix_stat *st) {
    return (int)__malix_syscall(SYS_LSTAT, (uint64_t)path, (uint64_t)st, 0, 0);
}

int symlink(const char *target, const char *linkpath) {
    return (int)__malix_syscall(SYS_SYMLINK, (uint64_t)target, (uint64_t)linkpath, 0, 0);
}

int link(const char *oldpath, const char *newpath) {
    return (int)__malix_syscall(SYS_LINK, (uint64_t)oldpath, (uint64_t)newpath, 0, 0);
}

ssize_t readlink(const char *path, char *buf, size_t size) {
    return (ssize_t)__malix_syscall(SYS_READLINK, (uint64_t)path, (uint64_t)buf, (uint64_t)size, 0);
}

int rename(const char *oldpath, const char *newpath) {
    return (int)__malix_syscall(SYS_RENAME, (uint64_t)oldpath, (uint64_t)newpath, 0, 0);
}

int chdir(const char *path) {
    return (int)__malix_syscall(SYS_CHDIR, (uint64_t)path, 0, 0, 0);
}

int getcwd(char *buf, size_t size) {
    return (int)__malix_syscall(SYS_GETCWD, (uint64_t)buf, (uint64_t)size, 0, 0);
}

int dup2(int oldfd, int newfd) {
    return (int)__malix_syscall(SYS_DUP2, (uint64_t)oldfd, (uint64_t)newfd, 0, 0);
}

int fcntl(int fd, int cmd, ...) {
    /* Only F_DUPFD and the two SET commands read the third argument */
    int arg = 0;
    if (cmd == F_DUPFD || cmd == F_SETFD || cmd == F_SETFL) {
        va_list ap;
        va_start(ap, cmd);
        arg = va_arg(ap, int);
        va_end(ap);
    }
    return (int)__malix_syscall(SYS_FCNTL, (uint64_t)(int64_t)fd,
                                (uint64_t)(int64_t)cmd, (uint64_t)(int64_t)arg, 0);
}

int pipe(int fds[2]) {
    return (int)__malix_syscall(SYS_PIPE, (uint64_t)fds, 0, 0, 0);
}

void *brk(void *addr) {
    return (void *)(uintptr_t)__malix_syscall(SYS_BRK, (uint64_t)(uintptr_t)addr, 0, 0, 0);
}

void *sbrk(intptr_t inc) {
    uintptr_t cur = (uintptr_t)brk(NULL);
    if (inc == 0) {
        return (void *)cur;
    }
    uintptr_t target = (uintptr_t)((intptr_t)cur + inc);
    uintptr_t res = (uintptr_t)brk((void *)target);
    if (res != target) {
        return (void *)-1;
    }
    return (void *)cur;
}

void *mmap(void *addr, size_t length, uint32_t prot, uint32_t flags, ...) {
    int fd = -1;
    uint64_t offset = 0;
    if (!(flags & MAP_ANONYMOUS)) {
        va_list ap;
        va_start(ap, flags);
        fd = va_arg(ap, int);
        offset = (uint64_t)va_arg(ap, uint64_t);
        va_end(ap);
    }
    int64_t r = __malix_syscall(SYS_MMAP, (uint64_t)(uintptr_t)addr, (uint64_t)length,
                                (uint64_t)prot, (uint64_t)flags,
                                (uint64_t)(int64_t)fd, offset);
    if (r < 0) {
        return MAP_FAILED;
    }
    return (void *)(uintptr_t)r;
}

int munmap(void *addr, size_t length) {
    return (int)__malix_syscall(SYS_MUNMAP, (uint64_t)(uintptr_t)addr, (uint64_t)length, 0, 0);
}

int kill(pid_t pid, int sig) {
    return (int)__malix_syscall(SYS_KILL, (uint64_t)pid, (uint64_t)sig, 0, 0);
}

sighandler_t signal(int sig, sighandler_t handler) {
    int64_t r = __malix_syscall(SYS_SIGACTION, (uint64_t)sig, (uint64_t)(uintptr_t)handler, 0, 0);
    if (r < 0) {
        return (sighandler_t)-1;
    }
    return (sighandler_t)(uintptr_t)r;
}

int tcsetpgrp(int fd, pid_t pgrp) {
    return (int)__malix_syscall(SYS_TCSETPGRP, (uint64_t)fd, (uint64_t)pgrp, 0, 0);
}

pid_t tcgetpgrp(int fd) {
    return (pid_t)__malix_syscall(SYS_TCGETPGRP, (uint64_t)fd, 0, 0, 0);
}

int setpgid(pid_t pid, pid_t pgid) {
    return (int)__malix_syscall(SYS_SETPGID, (uint64_t)pid, (uint64_t)pgid, 0, 0);
}

pid_t getpgid(pid_t pid) {
    return (pid_t)__malix_syscall(SYS_GETPGID, (uint64_t)pid, 0, 0, 0);
}

pid_t getpgrp(void) {
    return (pid_t)__malix_syscall(SYS_GETPGRP, 0, 0, 0, 0);
}

int setsid(void) {
    return (int)__malix_syscall(SYS_SETSID, 0, 0, 0, 0);
}

pid_t getsid(pid_t pid) {
    return (pid_t)__malix_syscall(SYS_GETSID, (uint64_t)pid, 0, 0, 0);
}

int killpg(pid_t pgrp, int sig) {
    return (int)__malix_syscall(SYS_KILLPG, (uint64_t)pgrp, (uint64_t)sig, 0, 0);
}

int msync(void *addr, size_t length, uint32_t flags) {
    return (int)__malix_syscall(SYS_MSYNC, (uint64_t)(uintptr_t)addr,
                                (uint64_t)length, (uint64_t)flags, 0);
}

int madvise(void *addr, size_t length, int advice) {
    return (int)__malix_syscall(SYS_MADVISE, (uint64_t)(uintptr_t)addr,
                                (uint64_t)length, (uint64_t)advice, 0);
}

int mlock(const void *addr, size_t length) {
    (void)addr;
    (void)length;
    return 0;
}

int munlock(const void *addr, size_t length) {
    (void)addr;
    (void)length;
    return 0;
}

int fsync(int fd) {
    return (int)__malix_syscall(SYS_FSYNC, (uint64_t)fd, 0, 0, 0);
}

int ioctl(int fd, uint32_t req, uint64_t arg) {
    return (int)__malix_syscall(SYS_IOCTL, (uint64_t)fd, (uint64_t)req, arg, 0);
}

int uname(struct malix_utsname *u) {
    return (int)__malix_syscall(SYS_UNAME, (uint64_t)u, 0, 0, 0);
}

int ps(struct malix_procinfo *buf, int max_count) {
    return (int)__malix_syscall(SYS_PS, (uint64_t)buf, (uint64_t)max_count, 0, 0);
}

int meminfo(struct malix_meminfo *mi) {
    return (int)__malix_syscall(SYS_MEMINFO, (uint64_t)mi, 0, 0, 0);
}

int64_t uptime_ms(void) {
    return __malix_syscall(SYS_UPTIME, 0, 0, 0, 0);
}

/* --- The time of day and the calendar --- */

uint64_t walltime_ns(void) {
    return (uint64_t)__malix_syscall(SYS_WALLTIME, 0, 0, 0, 0);
}

int settime_ns(uint64_t ns) {
    return (int)__malix_syscall(SYS_SETTIME, ns, 0, 0, 0);
}

/* The months are counted as Howard Hinnant's chrono counts them, in a year
 * that begins in March: March is 0 and February 11, so that the day of a
 * month in its year is one arithmetic and no table of the lengths of months.
 * An era is four hundred years, 146097 days, and every era is the same. */
static uint32_t month_of_march(int month) {
    return month > 2 ? (uint32_t)month - 3U : (uint32_t)month + 9U;
}

bool civil_day_is(int year, int month, int day) {
    static const uint8_t length[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (month < 1 || month > 12 || day < 1) {
        return false;
    }
    uint32_t last = length[month - 1];
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (month == 2 && leap) {
        last = 29;
    }
    return (uint32_t)day <= last;
}

int64_t days_from_civil(int year, int month, int day) {
    int64_t y = (int64_t)year - (month <= 2 ? 1 : 0);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    uint32_t yoe = (uint32_t)(y - era * 400);
    uint32_t doy = (153U * month_of_march(month) + 2U) / 5U + (uint32_t)day - 1U;
    uint32_t doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

uint64_t time_of_day_ns(int hour, int minute, int second) {
    uint64_t s = (uint64_t)hour * 3600UL + (uint64_t)minute * 60UL + (uint64_t)second;
    return s * 1000000000UL;
}

void gmtime(uint64_t ns, struct tm *tm) {
    uint64_t s = ns / 1000000000UL;
    uint64_t days = s / 86400UL;
    uint32_t secs = (uint32_t)(s % 86400UL);
    uint64_t z = days + 719468UL;
    uint64_t era = z / 146097UL;
    uint32_t doe = (uint32_t)(z - era * 146097UL);
    uint32_t yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    uint64_t y = (uint64_t)yoe + era * 400UL;
    uint32_t doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    uint32_t mp = (5U * doy + 2U) / 153U;
    uint32_t d = doy - (153U * mp + 2U) / 5U + 1U;
    uint32_t m = mp < 10U ? mp + 3U : mp - 9U;
    if (m <= 2U) {
        y += 1U;
    }
    tm->tm_year = (int)y - 1900;
    tm->tm_mon = (int)m - 1;
    tm->tm_mday = (int)d;
    tm->tm_hour = (int)(secs / 3600U);
    tm->tm_min = (int)((secs / 60U) % 60U);
    tm->tm_sec = (int)(secs % 60U);
    tm->tm_wday = (int)((days % 7U + 4U) % 7U);
    /* the day of the year that begins in January: from March it is the day
     * of the year that begins in March and the 59 days before March */
    tm->tm_yday = (int)(m <= 2U ? doy - 306U : doy + 59U);
}

/* What strftime writes goes through these two: they count every character,
 * and write the ones that fit, so that the caller is told how wide the time
 * is even where the buffer is too narrow for it. */
static size_t put_str(char *buf, size_t max, size_t n, const char *s) {
    for (; *s != '\0'; s++) {
        if (n + 1 < max) {
            buf[n] = *s;
        }
        n++;
    }
    return n;
}

static size_t put_num(char *buf, size_t max, size_t n, uint64_t v, int width, char pad) {
    char tmp[20];
    int len = 0;
    do {
        tmp[len++] = (char)('0' + (int)(v % 10U));
        v /= 10U;
    } while (v != 0U && len < 20);
    while (len < width && len < 20) {
        tmp[len++] = pad;
    }
    while (len > 0) {
        len--;
        if (n + 1 < max) {
            buf[n] = tmp[len];
        }
        n++;
    }
    return n;
}

size_t strftime(char *buf, size_t max, const char *fmt, const struct tm *tm) {
    static const char *wdays[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    static const char *months[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    size_t n = 0;
    for (; *fmt != '\0'; fmt++) {
        if (*fmt != '%') {
            if (n + 1 < max) {
                buf[n] = *fmt;
            }
            n++;
            continue;
        }
        fmt++;
        int wday = tm->tm_wday;
        if (wday < 0 || wday > 6) {
            wday = 0;
        }
        int mon = tm->tm_mon;
        if (mon < 0 || mon > 11) {
            mon = 0;
        }
        switch (*fmt) {
        case 'Y': n = put_num(buf, max, n, (uint32_t)tm->tm_year + 1900U, 4, '0'); break;
        case 'm': n = put_num(buf, max, n, (uint32_t)tm->tm_mon + 1U, 2, '0'); break;
        case 'd': n = put_num(buf, max, n, (uint32_t)tm->tm_mday, 2, '0'); break;
        case 'e': n = put_num(buf, max, n, (uint32_t)tm->tm_mday, 2, ' '); break;
        case 'H': n = put_num(buf, max, n, (uint32_t)tm->tm_hour, 2, '0'); break;
        case 'M': n = put_num(buf, max, n, (uint32_t)tm->tm_min, 2, '0'); break;
        case 'S': n = put_num(buf, max, n, (uint32_t)tm->tm_sec, 2, '0'); break;
        case 'j': n = put_num(buf, max, n, (uint32_t)tm->tm_yday + 1U, 3, '0'); break;
        case 's':
            /* the seconds since the epoch, for a time in the zone the kernel has */
            n = put_num(buf, max, n,
                        (uint64_t)days_from_civil(tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday) * 86400UL +
                        (uint64_t)tm->tm_hour * 3600UL + (uint64_t)tm->tm_min * 60UL + (uint64_t)tm->tm_sec,
                        1, '0');
            break;
        case 'F':
            n = put_num(buf, max, n, (uint32_t)tm->tm_year + 1900U, 4, '0');
            n = put_str(buf, max, n, "-");
            n = put_num(buf, max, n, (uint32_t)tm->tm_mon + 1U, 2, '0');
            n = put_str(buf, max, n, "-");
            n = put_num(buf, max, n, (uint32_t)tm->tm_mday, 2, '0');
            break;
        case 'T':
            n = put_num(buf, max, n, (uint32_t)tm->tm_hour, 2, '0');
            n = put_str(buf, max, n, ":");
            n = put_num(buf, max, n, (uint32_t)tm->tm_min, 2, '0');
            n = put_str(buf, max, n, ":");
            n = put_num(buf, max, n, (uint32_t)tm->tm_sec, 2, '0');
            break;
        case 'a': n = put_str(buf, max, n, wdays[wday]); break;
        case 'b': n = put_str(buf, max, n, months[mon]); break;
        case 'Z': n = put_str(buf, max, n, "UTC"); break;
        case 'z': n = put_str(buf, max, n, "+0000"); break;
        case 'n':
            if (n + 1 < max) {
                buf[n] = '\n';
            }
            n++;
            break;
        case 't':
            if (n + 1 < max) {
                buf[n] = '\t';
            }
            n++;
            break;
        case '%':
            if (n + 1 < max) {
                buf[n] = '%';
            }
            n++;
            break;
        default:
            if (n + 1 < max) {
                buf[n] = '%';
            }
            n++;
            if (*fmt == '\0') {
                fmt--;
            } else {
                if (n + 1 < max) {
                    buf[n] = *fmt;
                }
                n++;
            }
            break;
        }
    }
    if (max != 0) {
        buf[n < max ? n : max - 1] = '\0';
    }
    return n < max ? n : 0;
}

int reboot(uint32_t cmd) {
    return (int)__malix_syscall(SYS_REBOOT, (uint64_t)cmd, 0, 0, 0);
}

int poll(struct pollfd *fds, int nfds, int timeout_ms) {
    return (int)__malix_syscall(SYS_POLL, (uint64_t)(uintptr_t)fds, (uint64_t)(int64_t)nfds,
                                (uint64_t)(int64_t)timeout_ms, 0);
}

int socket(int domain, int type, int proto) {
    return (int)__malix_syscall(SYS_SOCKET, (uint64_t)domain, (uint64_t)type, (uint64_t)proto, 0);
}

int bind(int fd, uint32_t ip, uint16_t port) {
    return (int)__malix_syscall(SYS_BIND, (uint64_t)fd, (uint64_t)ip, (uint64_t)port, 0);
}

int listen(int fd, int backlog) {
    return (int)__malix_syscall(SYS_LISTEN, (uint64_t)fd, (uint64_t)backlog, 0, 0);
}

int accept(int fd, uint32_t *peer_ip, uint16_t *peer_port) {
    return (int)__malix_syscall(SYS_ACCEPT, (uint64_t)fd, (uint64_t)(uintptr_t)peer_ip,
                                (uint64_t)(uintptr_t)peer_port, 0);
}

int connect(int fd, uint32_t ip, uint16_t port) {
    return (int)__malix_syscall(SYS_CONNECT, (uint64_t)fd, (uint64_t)ip, (uint64_t)port, 0);
}

int bind_path(int fd, const char *path) {
    return (int)__malix_syscall(SYS_BIND_PATH, (uint64_t)fd, (uint64_t)(uintptr_t)path, 0, 0);
}

int connect_path(int fd, const char *path) {
    return (int)__malix_syscall(SYS_CONNECT_PATH, (uint64_t)fd, (uint64_t)(uintptr_t)path, 0, 0);
}

ssize_t send(int fd, const void *buf, size_t len) {
    return (ssize_t)__malix_syscall(SYS_SEND, (uint64_t)fd, (uint64_t)(uintptr_t)buf, (uint64_t)len, 0);
}

ssize_t recv(int fd, void *buf, size_t len) {
    return (ssize_t)__malix_syscall(SYS_RECV, (uint64_t)fd, (uint64_t)(uintptr_t)buf, (uint64_t)len, 0);
}

ssize_t sendto(int fd, const void *buf, size_t len, uint32_t ip, uint16_t port) {
    return (ssize_t)__malix_syscall(SYS_SENDTO, (uint64_t)fd, (uint64_t)(uintptr_t)buf,
                                    (uint64_t)len, (uint64_t)ip, (uint64_t)port);
}

ssize_t recvfrom(int fd, void *buf, size_t len, uint32_t *ip, uint16_t *port) {
    return (ssize_t)__malix_syscall(SYS_RECVFROM, (uint64_t)fd, (uint64_t)(uintptr_t)buf,
                                    (uint64_t)len, (uint64_t)(uintptr_t)ip,
                                    (uint64_t)(uintptr_t)port);
}

int net_ping(uint32_t ip, uint16_t seq) {
    return (int)__malix_syscall(SYS_PING, (uint64_t)ip, (uint64_t)seq, 0, 0);
}

bool parse_ipv4(const char *s, uint32_t *out) {
    uint32_t parts[4] = { 0, 0, 0, 0 };
    int idx = 0;
    const char *p = s;
    while (*p && idx < 4) {
        if (*p < '0' || *p > '9') return false;
        uint32_t val = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10U + (uint32_t)(*p - '0');
            if (val > 255U) return false;
            p++;
        }
        parts[idx++] = val;
        if (idx < 4) {
            if (*p != '.') return false;
            p++;
        }
    }
    if (idx != 4 || *p != '\0') return false;
    *out = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
    return true;
}

/* --- Heap allocator (brk-backed, coalescing) ---
 *
 * The blocks are kept in two lists.  One holds them all, in the order of
 * their addresses, so that a freed block can be joined with its
 * neighbours.  The other holds the free ones alone, and is the only list
 * malloc looks through: a program that allocates and does not free, as
 * the compiler does, would else look through every block it ever took on
 * each allocation, and the compiler compiling itself came to 68 billion
 * visits and two and a half minutes on the hardware. */

struct mblk {
    size_t       size;      /* what the block holds, its header apart */
    int          is_free;
    struct mblk *next;      /* the block after this one in memory, and the one before */
    struct mblk *prev;
    struct mblk *fnext;     /* the next free block, and the one before */
    struct mblk *fprev;
};

static struct mblk *heap_head;
static struct mblk *heap_tail;
static struct mblk *free_head;

static size_t align16(size_t n) {
    return (n + 15UL) & ~15UL;
}

static void unlink_free(struct mblk *b) {
    if (b->fprev) {
        b->fprev->fnext = b->fnext;
    } else {
        free_head = b->fnext;
    }
    if (b->fnext) {
        b->fnext->fprev = b->fprev;
    }
}

/* A freed block goes to the front of the free list, the first to be taken */
static void link_free(struct mblk *b) {
    b->is_free = 1;
    b->fprev = NULL;
    b->fnext = free_head;
    if (free_head) {
        free_head->fprev = b;
    }
    free_head = b;
}

/* B holds SIZE, and more than a block's header and a word besides: what
 * is left after SIZE becomes a free block */
static void split_block(struct mblk *b, size_t size, size_t hdr_sz) {
    struct mblk *split = (struct mblk *)((uint8_t *)b + hdr_sz + size);
    split->size = b->size - size - hdr_sz;
    split->prev = b;
    split->next = b->next;
    if (b->next) {
        b->next->prev = split;
    } else {
        heap_tail = split;
    }
    b->next = split;
    b->size = size;
    link_free(split);
}

void *malloc(size_t size) {
    if (size == 0) {
        return NULL;
    }
    size = align16(size);
    size_t hdr_sz = align16(sizeof(struct mblk));

    for (struct mblk *b = free_head; b; b = b->fnext) {
        if (b->size >= size) {
            unlink_free(b);
            b->is_free = 0;
            if (b->size >= size + hdr_sz + 16UL) {
                split_block(b, size, hdr_sz);
            }
            return (void *)((uint8_t *)b + hdr_sz);
        }
    }

    size_t req = hdr_sz + size;
    if (req < 4096UL) {
        req = 4096UL;
    } else {
        req = (req + 4095UL) & ~4095UL;
    }
    void *mem = sbrk((intptr_t)req);
    if (mem == (void *)-1) {
        return NULL;
    }
    struct mblk *b = (struct mblk *)mem;
    b->size = req - hdr_sz;
    b->is_free = 0;
    b->fprev = NULL;
    b->fnext = NULL;
    b->prev = heap_tail;
    b->next = NULL;
    if (heap_tail) {
        heap_tail->next = b;
    } else {
        heap_head = b;
    }
    heap_tail = b;

    if (b->size >= size + hdr_sz + 16UL) {
        split_block(b, size, hdr_sz);
    }
    return (void *)((uint8_t *)b + hdr_sz);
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
    if (!ptr) {
        return;
    }
    size_t hdr_sz = align16(sizeof(struct mblk));
    struct mblk *b = (struct mblk *)((uint8_t *)ptr - hdr_sz);
    if (b->is_free) {
        /* freed already: in the list of free blocks once is enough */
        return;
    }

    if (b->next && b->next->is_free) {
        struct mblk *n = b->next;
        unlink_free(n);
        b->size += hdr_sz + n->size;
        b->next = n->next;
        if (b->next) {
            b->next->prev = b;
        } else {
            heap_tail = b;
        }
    }
    if (b->prev && b->prev->is_free) {
        struct mblk *p = b->prev;
        unlink_free(p);
        p->size += hdr_sz + b->size;
        p->next = b->next;
        if (p->next) {
            p->next->prev = p;
        } else {
            heap_tail = p;
        }
        link_free(p);
        return;
    }
    link_free(b);
}

void *realloc(void *ptr, size_t size) {
    if (!ptr) {
        return malloc(size);
    }
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    size_t hdr_sz = align16(sizeof(struct mblk));
    struct mblk *b = (struct mblk *)((uint8_t *)ptr - hdr_sz);
    if (b->size >= size) {
        return ptr;
    }
    void *np = malloc(size);
    if (!np) {
        return NULL;
    }
    memcpy(np, ptr, b->size);
    free(ptr);
    return np;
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

/* --- Memory & string helpers --- */

/* Word-at-a-time when both ends are 8-byte aligned (the common case for
 * struct copies and allocator blocks); byte loop for the rest. */
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7) == 0) {
        uint64_t *dw = (uint64_t *)d;
        const uint64_t *sw = (const uint64_t *)s;
        while (n >= 8) {
            *dw++ = *sw++;
            n -= 8;
        }
        d = (uint8_t *)dw;
        s = (const uint8_t *)sw;
    }
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        memcpy(d, s, n);
    } else if (d > s) {
        if ((((uintptr_t)d | (uintptr_t)s) & 7) == 0) {
            uint64_t *dw = (uint64_t *)(d + n) - 1;
            const uint64_t *sw = (const uint64_t *)(s + n) - 1;
            while (n >= 8) {
                *dw-- = *sw--;
                n -= 8;
            }
            /* the bytes still to move are the first n of the original range */
        }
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
    uint64_t word = (uint64_t)(uint8_t)c;
    word |= word << 8;
    word |= word << 16;
    word |= word << 32;
    if (((uintptr_t)d & 7) == 0) {
        uint64_t *dw = (uint64_t *)d;
        while (n >= 8) {
            *dw++ = word;
            n -= 8;
        }
        d = (uint8_t *)dw;
    }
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

char *strcat(char *dst, const char *src) {
    char *ret = dst;
    while (*dst) {
        dst++;
    }
    while ((*dst++ = *src++) != '\0') {
    }
    return ret;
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
