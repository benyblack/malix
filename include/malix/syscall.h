#ifndef MALIX_SYSCALL_H
#define MALIX_SYSCALL_H

#include <malix/types.h>

/* Syscall numbers (passed in x8, invoked via svc #0) */
#define SYS_EXIT     1
#define SYS_FORK     2
#define SYS_EXEC     3
#define SYS_WAITPID  4
#define SYS_GETPID   5
#define SYS_YIELD    6
#define SYS_SLEEP    7

#define SYS_READ     10
#define SYS_WRITE    11
#define SYS_OPEN     12
#define SYS_CLOSE    13
#define SYS_STAT     14
#define SYS_READDIR  15
#define SYS_MKDIR    16
#define SYS_UNLINK   17
#define SYS_CHDIR    18
#define SYS_GETCWD   19
#define SYS_DUP2      20
#define SYS_PIPE      21
#define SYS_BRK       22
#define SYS_MMAP      23
#define SYS_MUNMAP    24
#define SYS_KILL      25
#define SYS_SIGACTION 26
#define SYS_SIGRETURN 27
#define SYS_TCSETPGRP 28
#define SYS_IOCTL     29

#define SYS_UNAME    30
#define SYS_PS       31
#define SYS_MEMINFO  32
#define SYS_UPTIME   33
#define SYS_REBOOT   34

#define SYS_MSYNC    35
#define SYS_MADVISE  36
#define SYS_MLOCK    37
#define SYS_MUNLOCK  38
#define SYS_FSYNC    39

/* POSIX job control */
#define SYS_SETPGID    50
#define SYS_GETPGID    51
#define SYS_GETPGRP    52
#define SYS_SETSID     53
#define SYS_GETSID     54
#define SYS_TCGETPGRP  55
#define SYS_KILLPG     56

/* Readiness and named unix sockets */
#define SYS_POLL         57
#define SYS_BIND_PATH    58
#define SYS_CONNECT_PATH 59

/* Descriptor flags */
#define SYS_FCNTL        60

/* A file's permission bits and its time: what a build tool reads a file by */
#define SYS_CHMOD        61
#define SYS_UTIME        62

/* The time of day, nanoseconds since the epoch; and setting it: (ns), which
 * the clock of the machine is told as well where it has one */
#define SYS_WALLTIME     65
#define SYS_SETTIME      66

/* A file under another name, in one step: (old, new) */
#define SYS_RENAME       67

/* A link: made at (linkpath) naming (target); read into (buf, size); and a
 * stat of the last name taken for what it is, a link included */
#define SYS_SYMLINK      68
#define SYS_READLINK     69
#define SYS_LSTAT        70

/* A hard link: the file at (oldpath) is named (newpath) as well, one inode
 * under two names, where its filesystem keeps one */
#define SYS_LINK         71

/* A datagram to an address, and one from wherever it came, with the address
 * of who sent it: (fd, buf, len, ip, port), the address and the port each
 * one word */
#define SYS_SENDTO        63
#define SYS_RECVFROM      64

/* poll(): wait on several file descriptors at once */
#define POLLIN      0x0001U
#define POLLPRI     0x0002U
#define POLLOUT     0x0004U
#define POLLERR     0x0008U
#define POLLHUP     0x0010U
#define POLLNVAL    0x0020U
#define POLLRDNORM  0x0040U
#define POLLRDBAND  0x0080U
#define POLLWRNORM  0x0100U
#define POLLWRBAND  0x0200U
#define POLLRDHUP   0x2000U

struct pollfd {
    int32_t fd;
    int16_t events;  /* wanted: POLLIN, POLLOUT, ... */
    int16_t revents; /* ready: the wanted bits, plus POLLERR, POLLHUP and
                        POLLNVAL whenever they apply */
};

#define SYS_SOCKET   40
#define SYS_BIND     41
#define SYS_LISTEN   42
#define SYS_ACCEPT   43
#define SYS_CONNECT  44
#define SYS_SEND     45
#define SYS_RECV     46
#define SYS_PING     47

/* Shared structs between kernel and userspace */
struct malix_stat {
    uint32_t type;
    uint32_t size;
    uint32_t ino;
    uint32_t mode;      /* permission bits, 07777: recorded and told, not enforced */
    uint64_t mtime_ns;  /* last modification, nanoseconds since the epoch */
};

struct malix_dirent {
    uint32_t ino;
    uint32_t type;
    uint32_t size;
    char     name[NAME_MAX];
};

struct malix_utsname {
    char sysname[32];
    char nodename[32];
    char release[32];
    char version[32];
    char machine[32];
};

#define PROC_NAME_MAX 32

struct malix_procinfo {
    pid_t    pid;
    pid_t    ppid;
    uint32_t state;
    uint32_t cpu_id;
    uint64_t ticks;
    char     name[PROC_NAME_MAX];
    pid_t    pgrp;   /* process group id */
    pid_t    sid;    /* session id */
};

struct malix_meminfo {
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint64_t page_size;
    uint64_t total_pages;
    uint64_t free_pages;
    uint64_t cached_pages; /* unified page cache pages */
    uint64_t disk_reads;   /* requests sent to the disk since the boot */
    uint64_t disk_writes;
};

/* Process states exposed to ps */
#define PSTATE_UNUSED   0
#define PSTATE_RUNNABLE 1
#define PSTATE_RUNNING  2
#define PSTATE_SLEEPING 3
#define PSTATE_ZOMBIE   4
#define PSTATE_STOPPED  5

#endif /* MALIX_SYSCALL_H */
