#ifndef MALIX_ULIBC_H
#define MALIX_ULIBC_H

#include <malix/syscall.h>
#include <malix/types.h>

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* Syscall wrappers */
void         exit(int code) __attribute__((noreturn));
pid_t        fork(void);
int          exec(const char *path, char *const argv[]);
pid_t        waitpid(pid_t pid, int *status, int options);
pid_t        getpid(void);
void         yield(void);
void         msleep(uint64_t ms);

ssize_t      read(int fd, void *buf, size_t count);
ssize_t      write(int fd, const void *buf, size_t count);
int          open(const char *path, uint32_t flags);
/* open with what a new file gets, its permission bits, less the umask: the
 * open above gives 0666, so a file is 0644 as the system starts with its
 * umask of 022.  An executable is made with 0755 and an archive with 0644 */
int          open_mode(const char *path, uint32_t flags, uint32_t mode);
int          close(int fd);
/* What a file is: its kind, its size, its permission bits and the time of
 * its last change to the nanosecond (<malix/syscall.h>) */
int          stat(const char *path, struct malix_stat *st);
/* stat of the last name taken for what it is, a link included: lstat */
int          lstat(const char *path, struct malix_stat *st);
int          readdir(int fd, uint32_t index, struct malix_dirent *de);
/* A link, a name which stands for the path it names: made at LINKPATH naming
 * TARGET; and what the link at PATH names, in BUF as far as SIZE holds it,
 * with no end, and how many characters that is */
int          symlink(const char *target, const char *linkpath);
ssize_t      readlink(const char *path, char *buf, size_t size);
/* A hard link: the file at OLDPATH is named NEWPATH as well, one inode under
 * two names, where its filesystem keeps one */
int          link(const char *oldpath, const char *newpath);
int          mkdir(const char *path);
int          mkdir_mode(const char *path, uint32_t mode);   /* mkdir gives 0777 */
int          chmod(const char *path, uint32_t mode);
/* The time of a file's last change, in nanoseconds since the epoch, or now
 * when MTIME_NS is NULL: what touch and a tool that keeps times use */
int          utime(const char *path, const uint64_t *mtime_ns);
int          unlink(const char *path);
int          rename(const char *oldpath, const char *newpath);
int          chdir(const char *path);
int          getcwd(char *buf, size_t size);
int          dup2(int oldfd, int newfd);
int          pipe(int fds[2]);
/* Descriptor flags: cmd is one of F_DUPFD, F_GETFD, F_SETFD, F_GETFL,
 * F_SETFL (<malix/types.h>); the commands that take an argument read it
 * last.  F_SETFL changes O_APPEND and O_NONBLOCK: a unix socket set
 * non-blocking fails a send with -EAGAIN when the peer's buffer is full
 * instead of sleeping until the peer reads. */
int          fcntl(int fd, int cmd, ...);

void        *brk(void *addr);
void        *sbrk(intptr_t inc);
/* POSIX-style variadic: anonymous callers use mmap(a,l,p,f); file mappings
 * append (fd, offset) */
void        *mmap(void *addr, size_t length, uint32_t prot, uint32_t flags, ...);
int          munmap(void *addr, size_t length);
int          msync(void *addr, size_t length, uint32_t flags);
int          madvise(void *addr, size_t length, int advice);
int          mlock(const void *addr, size_t length);
int          munlock(const void *addr, size_t length);
int          fsync(int fd);

int          kill(pid_t pid, int sig);
int          killpg(pid_t pgrp, int sig);
sighandler_t signal(int sig, sighandler_t handler);
int          tcsetpgrp(int fd, pid_t pgrp);
pid_t        tcgetpgrp(int fd);
int          setpgid(pid_t pid, pid_t pgid);
pid_t        getpgid(pid_t pid);
pid_t        getpgrp(void);
int          setsid(void);
pid_t        getsid(pid_t pid);
int          ioctl(int fd, uint32_t req, uint64_t arg);

int          uname(struct malix_utsname *u);
int          ps(struct malix_procinfo *buf, int max_count);
int          meminfo(struct malix_meminfo *mi);
int64_t      uptime_ms(void);

/* The time of day, nanoseconds since the epoch, and setting it: the clock
 * of the machine is told as well where it has one, and a time before 2000
 * or past what such a clock can keep is refused (-EINVAL). */
uint64_t     walltime_ns(void);
int          settime_ns(uint64_t ns);

/* A time in the calendar, in the one zone the kernel has: the month from 0,
 * the year from 1900, the day of the week from Sunday and the day of the
 * year from 0, as the tm of a C library has them */
struct tm {
    int tm_sec;
    int tm_min;
    int tm_hour;
    int tm_mday;
    int tm_mon;
    int tm_year;
    int tm_wday;
    int tm_yday;
};
void         gmtime(uint64_t ns, struct tm *tm);
/* The time written as FMT says, with the words of strftime it knows: %Y %m
 * %d %e %H %M %S %s %F %T %a %b %j %Z %z %n %t and %%.  How many characters
 * the time takes, and 0 where they do not fit in MAX */
size_t       strftime(char *buf, size_t max, const char *fmt, const struct tm *tm);
/* A day of the calendar: whether the year has it, and its days since the
 * epoch; and a clock time on a day, in nanoseconds.  What date -s reads. */
bool         civil_day_is(int year, int month, int day);
int64_t      days_from_civil(int year, int month, int day);
uint64_t     time_of_day_ns(int hour, int minute, int second);

int          reboot(uint32_t cmd);

/* Wait until any of nfds descriptors is ready for the events it asks for.
 * Returns the number of ready descriptors, 0 when timeout_ms ran out (a
 * negative timeout waits forever), or a negative errno (-EINTR). */
int          poll(struct pollfd *fds, int nfds, int timeout_ms);

/* Networking */
#define AF_UNIX     1
#define AF_INET     2
#define SOCK_STREAM 1
#define SOCK_DGRAM  2

int          socket(int domain, int type, int proto);
int          bind(int fd, uint32_t ip, uint16_t port);
int          listen(int fd, int backlog);
int          accept(int fd, uint32_t *peer_ip, uint16_t *peer_port);
int          connect(int fd, uint32_t ip, uint16_t port);
/* AF_UNIX stream sockets under a name (a path that lives in the kernel's
 * socket table, not in the file system).  connect_path fails with
 * -ECONNREFUSED while nobody listens on the name. */
int          bind_path(int fd, const char *path);
int          connect_path(int fd, const char *path);
ssize_t      send(int fd, const void *buf, size_t len);
ssize_t      recv(int fd, void *buf, size_t len);
/* A datagram to an address, and one from wherever it came, with who sent
 * it.  sendto goes to the peer connect named when ip is 0; a send over
 * 1400 bytes says -EMSGSIZE and goes nowhere. */
ssize_t      sendto(int fd, const void *buf, size_t len, uint32_t ip, uint16_t port);
ssize_t      recvfrom(int fd, void *buf, size_t len, uint32_t *ip, uint16_t *port);
int          net_ping(uint32_t ip, uint16_t seq);
bool         parse_ipv4(const char *s, uint32_t *out);

/* Heap allocator */
void        *malloc(size_t size);
void        *calloc(size_t nmemb, size_t size);
void        *realloc(void *ptr, size_t size);
void         free(void *ptr);

/* Minimal libc utilities */
void        *memcpy(void *dst, const void *src, size_t n);
void        *memmove(void *dst, const void *src, size_t n);
void        *memset(void *dst, int c, size_t n);
int          memcmp(const void *a, const void *b, size_t n);
size_t       strlen(const char *s);
int          strcmp(const char *a, const char *b);
int          strncmp(const char *a, const char *b, size_t n);
char        *strcat(char *dst, const char *src);
char        *strcpy(char *dst, const char *src);
char        *strncpy(char *dst, const char *src, size_t n);
char        *strchr(const char *s, int c);
int          atoi(const char *s);

void         putchar(char c);
void         puts(const char *s);
void         dprintf(int fd, const char *fmt, ...);
void         printf(const char *fmt, ...);

#endif /* MALIX_ULIBC_H */
