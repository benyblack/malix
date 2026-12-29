#include "linux_abi.h"
#include "arch.h"
#include "elf.h"
#include "filelock.h"
#include "fs.h"
#include "futex.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "mmu.h"
#include "net.h"
#include "pagecache.h"
#include "poll.h"
#include "tty.h"
#include "proc.h"
#include "psci.h"
#include "smp.h"
#include "spinlock.h"
#include "syscall.h"
#include "timer.h"
#include "uart.h"
#include "vm.h"

/* Linux AArch64 (asm-generic/unistd.h) syscall numbers */
#define LNR_SETXATTR        5
#define LNR_LSETXATTR       6
#define LNR_FSETXATTR       7
#define LNR_GETXATTR        8
#define LNR_LGETXATTR       9
#define LNR_FGETXATTR       10
#define LNR_LISTXATTR       11
#define LNR_LLISTXATTR      12
#define LNR_FLISTXATTR      13
#define LNR_REMOVEXATTR     14
#define LNR_LREMOVEXATTR    15
#define LNR_FREMOVEXATTR    16
#define LNR_GETCWD          17
#define LNR_EVENTFD2        19
#define LNR_DUP             23
#define LNR_DUP3            24
#define LNR_FCNTL           25
#define LNR_IOCTL           29
#define LNR_FLOCK           32
#define LNR_MKNODAT         33
#define LNR_MKDIRAT         34
#define LNR_UNLINKAT        35
#define LNR_SYMLINKAT       36
#define LNR_LINKAT          37
#define LNR_FACCESSAT       48
#define LNR_CHDIR           49
#define LNR_FCHDIR          50
#define LNR_FCHOWNAT        54
#define LNR_FCHOWN          55
#define LNR_FCHMOD          52
#define LNR_FCHMODAT        53
#define LNR_SETREGID        143
#define LNR_SETGID          144
#define LNR_SETREUID        145
#define LNR_SETUID          146
#define LNR_SETRESUID       147
#define LNR_GETRESUID       148
#define LNR_SETRESGID       149
#define LNR_GETRESGID       150
#define LNR_SETFSUID        151
#define LNR_SETFSGID        152
#define LNR_GETGROUPS       158
#define LNR_SETGROUPS       159
#define LNR_TIMER_CREATE    107
#define LNR_TIMER_SETTIME   110
#define LNR_TIMER_GETTIME   108
#define LNR_TIMER_GETOVERRUN 109
#define LNR_TIMER_DELETE    111
#define LNR_RT_SIGTIMEDWAIT 137
#define LNR_RT_SIGQUEUEINFO 138
#define LNR_RT_TGSIGQUEUEINFO 240
#define LNR_TRUNCATE        45
#define LNR_FTRUNCATE       46
#define LNR_OPENAT          56
#define LNR_CLOSE           57
#define LNR_PIPE2           59
#define LNR_GETDENTS64      61
#define LNR_LSEEK           62
#define LNR_READ            63
#define LNR_WRITE           64
#define LNR_READV           65
#define LNR_WRITEV          66
#define LNR_PREAD64         67
#define LNR_PWRITE64        68
#define LNR_SYNC            81
#define LNR_FSYNC           82
#define LNR_FDATASYNC       83
#define LNR_UTIMENSAT       88
#define LNR_READLINKAT      78
#define LNR_NEWFSTATAT      79
#define LNR_FSTAT           80
#define LNR_EXIT            93
#define LNR_EXIT_GROUP      94
#define LNR_SET_TID_ADDRESS 96
#define LNR_GET_ROBUST_LIST 100
#define LNR_FUTEX           98
#define LNR_SET_ROBUST_LIST 99
#define LNR_NANOSLEEP       101
#define LNR_GETITIMER       102
#define LNR_SETITIMER       103
#define LNR_CLOCK_SETTIME   112
#define LNR_CLOCK_GETTIME   113
#define LNR_CLOCK_GETRES    114
#define LNR_CLOCK_NANOSLEEP 115
#define LNR_PSELECT6        72
#define LNR_PPOLL           73
#define LNR_SCHED_YIELD     124
#define LNR_SCHED_SETAFFINITY 122
#define LNR_SCHED_GETAFFINITY 123
#define LNR_KILL            129
#define LNR_TKILL           130
#define LNR_TGKILL          131
#define LNR_SIGALTSTACK     132
#define LNR_RT_SIGSUSPEND   133
#define LNR_RT_SIGACTION    134
#define LNR_RT_SIGPROCMASK  135
#define LNR_RT_SIGPENDING   136
#define LNR_RT_SIGRETURN    139
#define LNR_REBOOT          142
#define LNR_TIMES           153
#define LNR_SETPGID         154
#define LNR_GETPGID         155
#define LNR_GETSID          156
#define LNR_SETSID          157
#define LNR_UNAME           160
#define LNR_UMASK           166
#define LNR_PRCTL           167
#define LNR_GETCPU          168
#define LNR_GETTIMEOFDAY    169
#define LNR_SETTIMEOFDAY    170
#define LNR_GETPID          172
#define LNR_GETPPID         173
#define LNR_GETUID          174
#define LNR_GETEUID         175
#define LNR_GETGID          176
#define LNR_GETEGID         177
#define LNR_GETTID          178
#define LNR_SYSINFO         179
#define LNR_SOCKET          198
#define LNR_SOCKETPAIR      199
#define LNR_CONNECT         203
#define LNR_GETPEERNAME     205
#define LNR_BRK             214
#define LNR_MUNMAP          215
#define LNR_MREMAP          216
#define LNR_CLONE           220
#define LNR_EXECVE          221
#define LNR_MMAP            222
#define LNR_MPROTECT        226
#define LNR_MSYNC           227
#define LNR_MLOCK           228
#define LNR_MUNLOCK         229
#define LNR_MINCORE         232
#define LNR_MADVISE         233
#define LNR_GETRUSAGE       165
/* Note: Linux AArch64 has no tcsetpgrp/tcgetpgrp syscalls (they are the
 * TIOCSPGRP/TIOCGPGRP ioctls below; 213/214 are reserved numbers that collide
 * with brk), so the Linux ABI exposes terminal group control via ioctl. */
#define LNR_WAIT4           260
#define LNR_PRLIMIT64       261
#define LNR_GETRANDOM       278
#define LNR_STATX           291
#define LNR_RSEQ            293
#define LNR_SENDMMSG       269
#define LNR_FACCESSAT2      439
#define LNR_BIND            200
#define LNR_LISTEN          201
#define LNR_ACCEPT          202
#define LNR_GETSOCKNAME     204
#define LNR_SENDTO          206
#define LNR_RECVFROM        207
#define LNR_SETSOCKOPT      208
#define LNR_GETSOCKOPT      209
#define LNR_SHUTDOWN        210
#define LNR_SENDMSG         211
#define LNR_RECVMSG         212
#define LNR_EPOLL_CREATE1   20
#define LNR_EPOLL_CTL       21
#define LNR_EPOLL_PWAIT     22
#define LNR_ACCEPT4         242
#define LNR_EPOLL_PWAIT2    441
#define LNR_STATFS          43
#define LNR_FSTATFS         44
#define LNR_RENAMEAT        38   /* aarch64: legacy renameat */
#define LNR_RENAMEAT2       276
#define LNR_MEMBARRIER      283
#define LNR_FADVISE64       223
#define LNR_COPY_FILE_RANGE 285
#define LNR_SIGNALFD4       74
#define LNR_PIDFD_OPEN      434
#define LNR_IO_URING_SETUP  425
#define LNR_CLONE3          435
#define LNR_CLOSE_RANGE     436
#define LNR_FCHMODAT2       452
#define LNR_SPLICE          76

/* splice(2) flags */
#define LINUX_SPLICE_F_MOVE 0x1U
#define LINUX_SPLICE_F_MORE 0x4U

/* Linux ioctl commands (measured from glibc 2.41 on aarch64) */
#define LINUX_TCGETS        0x5401U
#define LINUX_TCSETS        0x5402U
#define LINUX_TCSETSW       0x5403U
#define LINUX_TCSETSF       0x5404U
#define LINUX_TIOCGPGRP     0x540FU
#define LINUX_TIOCSPGRP     0x5410U
#define LINUX_TIOCGWINSZ    0x5413U
#define LINUX_TIOCSWINSZ    0x5414U
#define LINUX_TIOCEXCL      0x540CU
#define LINUX_TIOCNXCL      0x540DU
#define LINUX_TIOCSCTTY     0x540EU
#define LINUX_FIONREAD      0x541BU
#define LINUX_FIONBIO       0x5421U
#define LINUX_TIOCNOTTY     0x5422U
#define LINUX_TIOCGSID      0x5429U

#define LINUX_F_DUPFD         0
#define LINUX_F_GETFD         1
#define LINUX_F_SETFD         2
#define LINUX_F_GETFL         3
#define LINUX_F_SETFL         4
#define LINUX_F_GETLK         5   /* 64-bit: F_GETLK64 */
#define LINUX_F_SETLK         6   /* F_SETLK64 */
#define LINUX_F_SETLKW        7   /* F_SETLKW64 */
#define LINUX_F_DUPFD_CLOEXEC 1030
#define LINUX_F_SETPIPE_SZ    1031
#define LINUX_F_GETPIPE_SZ    1032
#define LINUX_F_UNLCK         2
#define LINUX_F_RDLCK         0
#define LINUX_F_WRLCK         1

/* open(2) flags (measured from glibc 2.41 on aarch64) */
#define LINUX_O_DIRECTORY 0x4000U
#define LINUX_O_NOFOLLOW  0x8000U
#define LINUX_O_NONBLOCK  0x800U
#define LINUX_O_CLOEXEC   0x80000U
#define LINUX_O_EXCL      0x80U

#define LINUX_SEEK_SET      0
#define LINUX_SEEK_CUR      1
#define LINUX_SEEK_END      2

#define LINUX_AT_FDCWD      (-100)
#define LINUX_AT_EMPTY_PATH 0x1000U
#define LINUX_AT_SYMLINK_NOFOLLOW 0x100U
#define LINUX_AT_SYMLINK_FOLLOW   0x400U
#define LINUX_AT_REMOVEDIR  0x200U
#define LINUX_UTIME_NOW     0x3FFFFFFFUL
#define LINUX_UTIME_OMIT    0x3FFFFFFEUL
#define LINUX_ENOTTY        25

#define LINUX_S_IFMT        0170000U
#define LINUX_S_IFIFO       0010000U
#define LINUX_S_IFCHR       0020000U
#define LINUX_S_IFDIR       0040000U
#define LINUX_S_IFLNK       0120000U
#define LINUX_S_IFREG       0100000U
#define LINUX_S_IFSOCK      0140000U

#define LINUX_DT_DIR        4U
#define LINUX_DT_CHR        2U
#define LINUX_DT_REG        8U
#define LINUX_DT_FIFO       1U
#define LINUX_DT_SOCK       6U
#define LINUX_DT_LNK        10U

/* clockid_t values */
#define CLKID_REALTIME      0
#define CLKID_MONOTONIC     1
#define CLKID_PROC_CPUTIME  2
#define CLKID_THREAD_CPUTIME 3
#define CLKID_MONO_RAW      4
#define CLKID_REAL_COARSE   5
#define CLKID_MONO_COARSE   6
#define CLKID_BOOTTIME      7
#define TIMER_ABSTIME       1

/* prctl ops */
#define PR_SET_NAME         15
#define PR_GET_NAME         16

/* rlimits */
#define RLIM64_INFINITY     0xFFFFFFFFFFFFFFFFUL
#define RLIMIT_STACK        3
#define RLIMIT_NOFILE       7

#define RLIMIT_STACK_BYTES  (8UL * 1024UL * 1024UL)

/* mmap bits beyond the Malix core set (see vm.c) */
#define LINUX_MAP_FIXED_NOREPLACE 0x100000U

/* sigprocmask how */
#define SIG_BLOCK           0
#define SIG_UNBLOCK         1
#define SIG_SETMASK         2

/* Linux errno numbers used here that Malix shares via types.h */

struct linux_iovec {
    uint64_t iov_base;
    uint64_t iov_len;
};

/* Exact Linux AArch64 (asm-generic/stat.h) 128-byte struct stat */
struct linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t __pad1;
    int64_t  st_size;
    int32_t  st_blksize;
    int32_t  __pad2;
    int64_t  st_blocks;
    int64_t  st_atime_sec;
    int64_t  st_atime_nsec;
    int64_t  st_mtime_sec;
    int64_t  st_mtime_nsec;
    int64_t  st_ctime_sec;
    int64_t  st_ctime_nsec;
    uint32_t __unused[2];
};

_Static_assert(sizeof(struct linux_stat) == 128, "linux_stat must be 128 bytes");

/* rt_sigaction kernel interface (aarch64): 32 bytes */
struct linux_sigaction {
    uint64_t sa_handler;
    uint64_t sa_flags;
    void    *sa_restorer;
    uint64_t sa_mask; /* sigset_t = 8 bytes */
};

_Static_assert(sizeof(struct linux_sigaction) == 32, "sigaction must be 32 bytes");

/* sigaltstack kernel interface: 24 bytes */
struct linux_sigaltstack {
    uint64_t ss_sp;
    int32_t  ss_flags;
    int32_t  __pad;
    uint64_t ss_size;
};

_Static_assert(sizeof(struct linux_sigaltstack) == 24, "sigaltstack must be 24 bytes");

/* 256-byte struct statx */
struct linux_statx_timestamp {
    int64_t  tv_sec;
    uint32_t tv_nsec;
    int32_t  __pad;
};

struct linux_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare1;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct linux_statx_timestamp stx_atime;
    struct linux_statx_timestamp stx_btime;
    struct linux_statx_timestamp stx_ctime;
    struct linux_statx_timestamp stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t __spare2[14];
};

_Static_assert(sizeof(struct linux_statx) == 256, "statx must be 256 bytes");

#define STATX_TYPE        0x001U
#define STATX_MODE        0x002U
#define STATX_NLINK       0x004U
#define STATX_SIZE        0x008U
#define STATX_BLOCKS      0x040U
#define STATX_BASIC_STATS 0x7FFU
#define STATX_BTIME       0x800U

struct linux_utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
};

struct linux_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct linux_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct linux_winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

struct linux_rlimit64 {
    uint64_t rlim_cur;
    uint64_t rlim_max;
};

struct linux_sysinfo {
    int64_t  uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint32_t pad2;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
};

struct linux_rusage {
    struct linux_timeval ru_utime;
    struct linux_timeval ru_stime;
    int64_t ru_maxrss;
    int64_t ru_ixrss;
    int64_t ru_idrss;
    int64_t ru_isrss;
    int64_t ru_minflt;
    int64_t ru_majflt;
    int64_t ru_nswap;
    int64_t ru_inblock;
    int64_t ru_oublock;
    int64_t ru_msgsnd;
    int64_t ru_msgrcv;
    int64_t ru_nsignals;
    int64_t ru_nvcsw;
    int64_t ru_nivcsw;
};

_Static_assert(sizeof(struct linux_rusage) == 144, "rusage must be 144 bytes");

struct linux_tms {
    int64_t tms_utime;
    int64_t tms_stime;
    int64_t tms_cutime;
    int64_t tms_cstime;
};

_Static_assert(sizeof(struct linux_tms) == 32, "tms must be 32 bytes");

/* flock64 (aarch64): 32 bytes */
struct linux_flock {
    int16_t  l_type;
    int16_t  l_whence;
    int64_t  l_start;
    int64_t  l_len;
    int32_t  l_pid;
    int32_t  __pad;
};

_Static_assert(sizeof(struct linux_flock) == 32, "flock must be 32 bytes");

static struct inode *dirfd_base(struct proc *p, int dirfd) {
    if (dirfd == LINUX_AT_FDCWD) {
        return proc_get_cwd(p);
    }
    if (dirfd >= 0 && dirfd < NOFILE && proc_get_file(p, dirfd) && proc_get_file(p, dirfd)->inode) {
        return proc_get_file(p, dirfd)->inode;
    }
    return NULL;
}

/* What a descriptor has open that is no file of a file system is taken to
 * have, a pipe, a socket or a terminal: there is no file to carry its bits.
 * A file has its own, as it was given, and 0 is one of them */
static uint32_t linux_anon_bits(uint32_t type) {
    switch (type) {
    case FT_PIPE: return 0600U;
    case FT_SOCK: return 0666U;
    default:      return 0755U;
    }
}

static uint32_t linux_file_kind(uint32_t type) {
    switch (type) {
    case FT_DIR:  return LINUX_S_IFDIR;
    case FT_DEV:  return LINUX_S_IFCHR;
    case FT_TTY:  return LINUX_S_IFCHR;
    case FT_PIPE: return LINUX_S_IFIFO;
    case FT_FIFO: return LINUX_S_IFIFO;
    case FT_SOCK: return LINUX_S_IFSOCK;
    case FT_LNK:  return LINUX_S_IFLNK;
    default:      return LINUX_S_IFREG;
    }
}

/* A file's mode and its time of last change, as Linux tells them of it: the
 * kind of the file, the bits it was given, and the one time Malix keeps put
 * to the three (and the fourth, statx's).  NLINK is how many names the file
 * has, where its filesystem tells of them; where it does not, a file has one
 * and a directory two, as the tree in RAM has them. */
static void fill_linux_stat_dev(struct linux_stat *lst, uint32_t type, uint32_t ino,
                                uint32_t size, uint32_t nlink, uint32_t mode, uint64_t mtime_ns,
                                uint16_t dev_major, uint16_t dev_minor, uint32_t uid, uint32_t gid) {
    memset(lst, 0, sizeof(*lst));
    lst->st_uid     = uid;
    lst->st_gid     = gid;
    lst->st_dev     = 1;
    lst->st_ino     = ino ? ino : 1;
    lst->st_nlink   = nlink ? nlink : ((type == FT_DIR) ? 2U : 1U);
    lst->st_size    = (int64_t)size;
    lst->st_blksize = PAGE_SIZE;
    lst->st_blocks  = (int64_t)((size + 511U) / 512U);
    /* one time for the three Linux keeps: Malix records the last change */
    int64_t sec = (int64_t)(mtime_ns / 1000000000UL);
    int64_t nsec = (int64_t)(mtime_ns % 1000000000UL);
    lst->st_mtime_sec  = sec;
    lst->st_mtime_nsec = nsec;
    lst->st_atime_sec  = sec;
    lst->st_atime_nsec = nsec;
    lst->st_ctime_sec  = sec;
    lst->st_ctime_nsec = nsec;
    lst->st_mode = linux_file_kind(type) | (mode & 07777U);
    switch (type) {
    case FT_DEV:
    case FT_TTY:
        if (dev_major != 0 || dev_minor != 0) {
            lst->st_rdev = ((uint64_t)dev_major << 8) | dev_minor;
        } else {
            lst->st_rdev = 0x0501;
        }
        break;
    default:
        break;
    }
}

static void fill_linux_statx_dev(struct linux_statx *sx, uint32_t type, uint32_t ino,
                                 uint32_t size, uint32_t nlink, uint32_t mode, uint64_t mtime_ns,
                                 uint16_t dev_major, uint16_t dev_minor, uint32_t uid, uint32_t gid) {
    memset(sx, 0, sizeof(*sx));
    sx->stx_uid = uid;
    sx->stx_gid = gid;
    uint32_t kind = linux_file_kind(type);
    sx->stx_mask            = STATX_BASIC_STATS | STATX_BTIME;
    sx->stx_blksize         = PAGE_SIZE;
    sx->stx_attributes_mask = 0;
    sx->stx_nlink           = nlink ? nlink : ((type == FT_DIR) ? 2U : 1U);
    sx->stx_mode            = (uint16_t)(kind | (mode & 07777U));
    sx->stx_ino             = ino ? ino : 1;
    sx->stx_size            = size;
    sx->stx_blocks          = (size + 511U) / 512U;
    sx->stx_dev_major       = 0;
    sx->stx_dev_minor       = 1;
    if (type == FT_DEV || type == FT_TTY) {
        sx->stx_rdev_major = dev_major;
        sx->stx_rdev_minor = dev_minor;
        if (dev_major == 0 && dev_minor == 0) {
            sx->stx_rdev_major = 5;
            sx->stx_rdev_minor = 1;
        }
    }
    int64_t sec = (int64_t)(mtime_ns / 1000000000UL);
    int64_t nsec = (int64_t)(mtime_ns % 1000000000UL);
    sx->stx_atime.tv_sec  = sec;
    sx->stx_atime.tv_nsec = nsec;
    sx->stx_btime.tv_sec  = sec;
    sx->stx_btime.tv_nsec = nsec;
    sx->stx_ctime.tv_sec  = sec;
    sx->stx_ctime.tv_nsec = nsec;
    sx->stx_mtime.tv_sec  = sec;
    sx->stx_mtime.tv_nsec = nsec;
}

/* --- time --- */

static void ts_realtime(struct linux_timespec *ts) {
    uint64_t ns = timer_walltime_ns();
    ts->tv_sec  = (int64_t)(ns / 1000000000UL);
    ts->tv_nsec = (int64_t)(ns % 1000000000UL);
}

/* What a descriptor has open, for stat: a file has the bits and the time it
 * was given, and a terminal the number of its device; a pipe, a socket or
 * an epoll has its kind's, and now */
static void stat_of_file(struct linux_stat *lst, const struct file *f) {
    const struct inode *in = f->inode;
    fill_linux_stat_dev(lst, f->type, in ? in->ino : 1, in ? in->size : 0,
                        in ? in->nlink : 0,
                        in ? in->mode : linux_anon_bits(f->type),
                        in ? in->mtime_ns : timer_walltime_ns(),
                        in ? in->rdev_major : 0, in ? in->rdev_minor : 0,
                        in ? in->uid : 0, in ? in->gid : 0);
}

static void statx_of_file(struct linux_statx *sx, const struct file *f) {
    const struct inode *in = f->inode;
    fill_linux_statx_dev(sx, f->type, in ? in->ino : 1, in ? in->size : 0,
                         in ? in->nlink : 0,
                         in ? in->mode : linux_anon_bits(f->type),
                         in ? in->mtime_ns : timer_walltime_ns(),
                         in ? in->rdev_major : 0, in ? in->rdev_minor : 0,
                         in ? in->uid : 0, in ? in->gid : 0);
}

static void ts_monotonic(struct linux_timespec *ts) {
    uint64_t ns = timer_mono_ns();
    ts->tv_sec  = (int64_t)(ns / 1000000000UL);
    ts->tv_nsec = (int64_t)(ns % 1000000000UL);
}

static void ts_cputime(struct proc *p, struct linux_timespec *ts) {
    uint64_t ns = p->ticks * (1000000000UL / TIMER_HZ);
    ts->tv_sec  = (int64_t)(ns / 1000000000UL);
    ts->tv_nsec = (int64_t)(ns % 1000000000UL);
}

static int64_t do_clock_gettime(struct proc *p, uint64_t clk, uint64_t ts_va) {
    struct linux_timespec ts;
    switch (clk) {
    case CLKID_REALTIME:
    case CLKID_REAL_COARSE:
        ts_realtime(&ts);
        break;
    case CLKID_MONOTONIC:
    case CLKID_MONO_RAW:
    case CLKID_MONO_COARSE:
    case CLKID_BOOTTIME:
        ts_monotonic(&ts);
        break;
    case CLKID_PROC_CPUTIME:
    case CLKID_THREAD_CPUTIME:
        ts_cputime(p, &ts);
        break;
    default:
        return -EINVAL;
    }
    return ts_va ? (copy_to_user(p, ts_va, &ts, sizeof(ts)) < 0 ? -EFAULT : 0) : 0;
}

/* ns -> scheduler ticks, rounded up (the tick runs at TIMER_HZ) */
static uint64_t ns_to_ticks(uint64_t ns) {
    uint64_t tick_ns = 1000000000UL / TIMER_HZ;
    if (ns == 0) {
        return 0;
    }
    return (ns + tick_ns - 1UL) / tick_ns;
}

/* --- The interval timers of a process (setitimer, getitimer) ---
 *
 * struct itimerval: how often again, and how long till the first; a time of
 * zero is no timer, whichever of the two it is in.  Counted here in ticks of
 * the timer, 10 ms, and rounded up to one: a time told back is whole ticks.
 * git sets the real one to go off every second, for the line of its progress
 * to move while it works, and the call was not answered. */
struct linux_itimerval {
    struct linux_timeval it_interval;
    struct linux_timeval it_value;
};

static void timeval_of_ticks(struct linux_timeval *tv, uint64_t ticks) {
    uint64_t ns = ticks * (1000000000UL / TIMER_HZ);
    tv->tv_sec = (int64_t)(ns / 1000000000UL);
    tv->tv_usec = (int64_t)((ns % 1000000000UL) / 1000UL);
}

/* A time as Linux takes one; -1 where it is no time, which it refuses */
static int64_t ticks_of_timeval(const struct linux_timeval *tv) {
    if (tv->tv_sec < 0 || tv->tv_usec < 0 || tv->tv_usec >= 1000000) {
        return -1;
    }
    return (int64_t)ns_to_ticks((uint64_t)tv->tv_sec * 1000000000UL +
                                (uint64_t)tv->tv_usec * 1000UL);
}

static int64_t do_getitimer(struct proc *p, int which, uint64_t cur_va) {
    uint64_t value, interval;
    int rc = proc_getitimer(p, which, &value, &interval);
    if (rc < 0) {
        return rc;
    }
    struct linux_itimerval it;
    timeval_of_ticks(&it.it_interval, interval);
    timeval_of_ticks(&it.it_value, value);
    return copy_to_user(p, cur_va, &it, sizeof(it)) < 0 ? -EFAULT : 0;
}

static int64_t do_setitimer(struct proc *p, int which, uint64_t new_va, uint64_t old_va) {
    struct linux_itimerval nv;
    if (copy_from_user(p, &nv, new_va, sizeof(nv)) < 0) {
        return -EFAULT;
    }
    int64_t value = ticks_of_timeval(&nv.it_value);
    if (value < 0) {
        return -EINVAL;
    }
    int64_t interval = ticks_of_timeval(&nv.it_interval);
    if (interval < 0) {
        return -EINVAL;
    }
    uint64_t old_value, old_interval;
    int rc = proc_setitimer(p, which, (uint64_t)value, (uint64_t)interval, &old_value, &old_interval);
    if (rc < 0) {
        return rc;
    }
    if (old_va) {
        struct linux_itimerval ov;
        timeval_of_ticks(&ov.it_interval, old_interval);
        timeval_of_ticks(&ov.it_value, old_value);
        if (copy_to_user(p, old_va, &ov, sizeof(ov)) < 0) {
            return -EFAULT;
        }
    }
    return 0;
}

/* A time in nanoseconds as Linux's timespec, or of a clock's now */
static uint64_t ts_ns(const struct linux_timespec *ts) {
    return (uint64_t)(ts->tv_sec > 0 ? ts->tv_sec : 0) * 1000000000UL +
           (uint64_t)(ts->tv_nsec > 0 ? ts->tv_nsec : 0);
}

static void ts_of_ns(struct linux_timespec *ts, uint64_t ns) {
    ts->tv_sec = (int64_t)(ns / 1000000000UL);
    ts->tv_nsec = (int64_t)(ns % 1000000000UL);
}

/* --- The timers of POSIX, and signals with something said of them ---
 *
 * struct sigevent, as glibc lays it out: the value the signal carries, the
 * signal, the way of telling, and for SIGEV_THREAD_ID the thread.  The id
 * of a timer is an int to the kernel, as it is to Linux. */
struct linux_sigevent {
    uint64_t value;
    int32_t  signo;
    int32_t  notify;
    int32_t  tid;
};

/* struct itimerspec: the again, then the time to the first */
struct linux_itimerspec {
    struct linux_timespec it_interval;
    struct linux_timespec it_value;
};

static int64_t do_timer_create(struct proc *p, int clock, uint64_t ev_va, uint64_t id_va) {
    struct linux_sigevent ev;
    memset(&ev, 0, sizeof(ev));
    if (id_va == 0) {
        return -EINVAL;
    }
    if (ev_va == 0) {
        /* no event named: SIGEV_SIGNAL, SIGALRM and no value, as Linux has it */
        ev.signo = SIGALRM;
    } else if (copy_from_user(p, &ev, ev_va, 16) < 0) {
        return -EFAULT;
    }
    if (ev.notify == 4 && copy_from_user(p, &ev.tid, ev_va + 16, 4) < 0) {
        return -EFAULT;
    }
    int id;
    int rc = proc_timer_create(p, clock, ev.signo, ev.notify, ev.value, ev.tid, &id);
    if (rc) {
        return rc;
    }
    int32_t told = (int32_t)id;
    return copy_to_user(p, id_va, &told, sizeof(told)) < 0 ? -EFAULT : 0;
}

static int64_t do_timer_settime(struct proc *p, int id, uint64_t flags, uint64_t new_va,
                                uint64_t old_va) {
    struct linux_itimerspec nu;
    if (new_va == 0) {
        return -EINVAL;
    }
    if (copy_from_user(p, &nu, new_va, sizeof(nu)) < 0) {
        return -EFAULT;
    }
    if (nu.it_interval.tv_sec < 0 || nu.it_value.tv_sec < 0 ||
        nu.it_interval.tv_nsec < 0 || nu.it_interval.tv_nsec >= 1000000000L ||
        nu.it_value.tv_nsec < 0 || nu.it_value.tv_nsec >= 1000000000L) {
        return -EINVAL;
    }
    if (flags & ~1ULL) {   /* TIF_ABSTIME alone is a flag of Linux's */
        return -EINVAL;
    }
    uint64_t old_value_ns, old_iv_ns;
    int rc = proc_timer_settime(p, id, ts_ns(&nu.it_value), ts_ns(&nu.it_interval),
                                (flags & 1ULL) != 0ULL, &old_value_ns, &old_iv_ns);
    if (rc) {
        return rc;
    }
    if (old_va) {
        struct linux_itimerspec old;
        ts_of_ns(&old.it_interval, old_iv_ns);
        ts_of_ns(&old.it_value, old_value_ns);
        if (copy_to_user(p, old_va, &old, sizeof(old)) < 0) {
            return -EFAULT;
        }
    }
    return 0;
}

static int64_t do_timer_gettime(struct proc *p, int id, uint64_t cur_va) {
    if (cur_va == 0) {
        return -EINVAL;
    }
    uint64_t value_ns, iv_ns;
    int rc = proc_timer_gettime(p, id, &value_ns, &iv_ns);
    if (rc) {
        return rc;
    }
    struct linux_itimerspec cur;
    ts_of_ns(&cur.it_interval, iv_ns);
    ts_of_ns(&cur.it_value, value_ns);
    return copy_to_user(p, cur_va, &cur, sizeof(cur)) < 0 ? -EFAULT : 0;
}

/* What a note of a signal says, as siginfo tells it */
static void siginfo_of_note(struct linux_siginfo_k *si, int sig, const struct sig_note *note) {
    memset(si, 0, sizeof(*si));
    si->si_signo = sig;
    si->si_errno = 0;
    si->si_code = SI_KERNEL;
    if (note && note->code == SI_QUEUE) {
        si->si_code = SI_QUEUE;
        si->_sifields.rt.pid = note->pid;
        si->_sifields.rt.uid = (int32_t)note->uid;
        si->_sifields.rt.value = note->value;
    } else if (note && note->code == SI_TIMER) {
        si->si_code = SI_TIMER;
        si->_sifields.timer.id = (int32_t)note->timer_id;
        si->_sifields.timer.overrun = note->overrun;
        si->_sifields.timer.value = note->value;
    }
}

static int64_t do_rt_sigtimedwait(struct proc *p, uint64_t set_va, uint64_t info_va,
                                  uint64_t timeout_va, uint64_t size) {
    uint64_t linux_set;
    if (size != sizeof(linux_set)) {
        return -EINVAL;
    }
    if (copy_from_user(p, &linux_set, set_va, sizeof(linux_set)) < 0) {
        return -EFAULT;
    }
    uint64_t ticks = 0;
    bool timed = false;
    if (timeout_va) {
        struct linux_timespec ts;
        if (copy_from_user(p, &ts, timeout_va, sizeof(ts)) < 0) {
            return -EFAULT;
        }
        if (ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L || ts.tv_sec < 0) {
            return -EINVAL;
        }
        ticks = ns_to_ticks(ts_ns(&ts));
        timed = true;
    }
    int sig;
    struct sig_note note;
    int rc = proc_sigtimedwait(p, sig_mask_from_linux(linux_set), ticks, timed, &sig, &note);
    if (rc) {
        return rc;
    }
    if (info_va) {
        struct linux_siginfo_k si;
        siginfo_of_note(&si, sig, note.code == SI_KERNEL ? NULL : &note);
        if (copy_to_user(p, info_va, &si, sizeof(si)) < 0) {
            return -EFAULT;
        }
    }
    return sig;
}

/* rt_sigqueueinfo(tgid, sig, info) and rt_tgsigqueueinfo(tgid, tid, sig, info):
 * a signal with what the sender says of it.  The signo of the info must be
 * the signal, and its code none of the kernel's own */
static int64_t do_sigqueueinfo(struct proc *p, pid_t tgid, pid_t tid, int sig, uint64_t info_va) {
    struct linux_siginfo_k si;
    if (info_va == 0) {
        return -EINVAL;
    }
    if (copy_from_user(p, &si, info_va, sizeof(si)) < 0) {
        return -EFAULT;
    }
    if (sig <= 0 || sig >= NSIG || sig == SIGKILL || sig == SIGSTOP) {
        return -EINVAL;
    }
    if (si.si_signo != sig) {
        return -EINVAL;
    }
    if (si.si_code < 0 && si.si_code != SI_QUEUE) {
        return -EPERM;
    }
    struct sig_note note;
    memset(&note, 0, sizeof(note));
    note.sig = (uint8_t)sig;
    note.code = si.si_code;
    note.pid = p->tgid;
    note.uid = p->uid;
    note.value = si._sifields.rt.value;
    return proc_sigqueueinfo(tgid, tid, sig, &note);
}

static int64_t do_nanosleep(struct proc *p, uint64_t req_va, uint64_t rem_va) {
    struct linux_timespec ts;
    if (copy_from_user(p, &ts, req_va, sizeof(ts)) < 0) {
        return -EFAULT;
    }
    uint64_t ns = (uint64_t)(ts.tv_sec > 0 ? ts.tv_sec : 0) * 1000000000UL +
                  (uint64_t)(ts.tv_nsec > 0 ? ts.tv_nsec : 0);
    uint64_t ticks = ns_to_ticks(ns);
    uint64_t start = timer_ticks();
    uint64_t deadline_tick = ticks > 0 ? start + ticks : 0;
    for (;;) {
        if (sig_actionable_mask(p) != 0) {
            /* Interrupted: report the remaining time if a rem buffer was given */
            if (rem_va) {
                uint64_t tick_ns = 1000000000UL / TIMER_HZ;
                uint64_t slept = (timer_ticks() - start) * tick_ns;
                uint64_t left_ns = slept < ns ? ns - slept : 0;
                struct linux_timespec rem;
                rem.tv_sec  = (int64_t)(left_ns / 1000000000UL);
                rem.tv_nsec = (int64_t)(left_ns % 1000000000UL);
                copy_to_user(p, rem_va, &rem, sizeof(rem));
            }
            return -EINTR;
        }
        int64_t left = deadline_tick != 0 ? (int64_t)(deadline_tick - timer_ticks()) : 0;
        if (left <= 0) {
            return 0;
        }
        proc_sleep_ticks((uint64_t)left);
    }
}

static int64_t do_clock_nanosleep(struct proc *p, uint64_t clk, uint64_t flags,
                                  uint64_t req_va, uint64_t rem_va) {
    struct linux_timespec ts;
    if (copy_from_user(p, &ts, req_va, sizeof(ts)) < 0) {
        return -EFAULT;
    }
    if (clk != CLKID_REALTIME && clk != CLKID_MONOTONIC && clk != CLKID_BOOTTIME &&
        clk != CLKID_MONO_RAW && clk != CLKID_PROC_CPUTIME && clk != CLKID_THREAD_CPUTIME) {
        return -EINVAL;
    }
    uint64_t delta_ns;
    if (flags & TIMER_ABSTIME) {
        struct linux_timespec now;
        switch (clk) {
        case CLKID_REALTIME:
        case CLKID_REAL_COARSE:
            ts_realtime(&now);
            break;
        case CLKID_PROC_CPUTIME:
        case CLKID_THREAD_CPUTIME:
            ts_cputime(p, &now);
            break;
        default: /* monotonic family */
            ts_monotonic(&now);
            break;
        }
        int64_t dsec  = ts.tv_sec - now.tv_sec;
        int64_t dnsec = ts.tv_nsec - now.tv_nsec;
        if (dnsec < 0) {
            dnsec += 1000000000L;
            dsec -= 1;
        }
        if (dsec < 0) {
            delta_ns = 0;
        } else {
            delta_ns = (uint64_t)dsec * 1000000000UL + (uint64_t)dnsec;
        }
    } else {
        delta_ns = (uint64_t)(ts.tv_sec > 0 ? ts.tv_sec : 0) * 1000000000UL +
                   (uint64_t)(ts.tv_nsec > 0 ? ts.tv_nsec : 0);
    }
    uint64_t ticks = ns_to_ticks(delta_ns);
    /* The whole of it is slept unless a signal is to be taken: woken with
     * nothing to take, the rest is slept */
    uint64_t deadline_tick = ticks > 0 ? timer_ticks() + ticks : 0;
    for (;;) {
        if (sig_actionable_mask(p) != 0) {
            /* Cut short by a signal: a sleep relative to now tells what is
             * left of it, to the tick, for a caller that goes back to sleep
             * for the rest; an absolute one tells nothing, as in Linux.  Zero
             * was told before, and such a caller was awake at once. */
            if (rem_va && !(flags & TIMER_ABSTIME)) {
                int64_t left_ticks = (deadline_tick != 0) ? (int64_t)(deadline_tick - timer_ticks()) : 0;
                uint64_t left_ns = (left_ticks > 0) ? (uint64_t)left_ticks * (1000000000UL / TIMER_HZ) : 0;
                struct linux_timespec rem;
                rem.tv_sec  = (int64_t)(left_ns / 1000000000UL);
                rem.tv_nsec = (int64_t)(left_ns % 1000000000UL);
                copy_to_user(p, rem_va, &rem, sizeof(rem));
            }
            return -EINTR;
        }
        int64_t left = deadline_tick != 0 ? (int64_t)(deadline_tick - timer_ticks()) : 0;
        if (left <= 0) {
            return 0;
        }
        proc_sleep_ticks((uint64_t)left);
    }
}


/* --- SIGPIPE on write --- */

/* Writing to a pipe/socket without readers raises SIGPIPE: with the default
 * disposition the process dies at trap-return; otherwise write returns
 * -EPIPE (and the handler runs if installed and not blocked). */
static int64_t write_with_sigpipe(struct proc *p, int fd, uint64_t buf_va, size_t count) {
    int64_t r = sys_write(p, fd, buf_va, count);
    if (r == -EPIPE && proc_sigpipe_default(p)) {
        /* Default disposition: the process dies at trap-return; with a
         * handler installed (or blocked) the error returns to the caller */
        proc_kill(p->pid, SIGPIPE);
    }
    return r;
}

static int64_t linux_writev(struct proc *p, int fd, uint64_t iov_va, int iovcnt) {
    if (iovcnt < 0 || iovcnt > 64) {
        return -EINVAL;
    }
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct linux_iovec iov;
        if (copy_from_user(p, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov)) < 0) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        int64_t n = write_with_sigpipe(p, fd, iov.iov_base, (size_t)iov.iov_len);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += (ssize_t)n;
        if ((uint64_t)n < iov.iov_len) {
            break;
        }
    }
    return total;
}

/* readv(2) is one read over pieces: it waits as a read does until something
 * is there, and then gives what is there, piece after piece.  It was a read
 * for each piece, and the read of a piece after the first waited as the
 * first had: a program that read a pipe or a socket by readv, asking in two
 * pieces for more than was in it, waited for ever.  So the reads after the
 * first are made with the descriptor not to block, and for them alone. */
static int64_t linux_readv(struct proc *p, int fd, uint64_t iov_va, int iovcnt) {
    if (iovcnt < 0 || iovcnt > 64) {
        return -EINVAL;
    }
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct linux_iovec iov;
        if (copy_from_user(p, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov)) < 0) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        struct file *f = proc_get_file(p, fd);
        int64_t n;
        if (total == 0 || !f) {
            n = sys_read(p, fd, iov.iov_base, (size_t)iov.iov_len);
        } else {
            uint32_t flags = f->flags;
            f->flags |= O_NONBLOCK;
            n = sys_read(p, fd, iov.iov_base, (size_t)iov.iov_len);
            f->flags = flags;
            if (n == -EAGAIN) {
                break;
            }
        }
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += (ssize_t)n;
        if ((uint64_t)n < iov.iov_len) {
            break;
        }
    }
    return total;
}

static uint8_t file_dtype(uint32_t type) {
    switch (type) {
    case FT_DIR:  return LINUX_DT_DIR;
    case FT_DEV:  return LINUX_DT_CHR;
    case FT_PIPE: return LINUX_DT_FIFO;
    case FT_FIFO: return LINUX_DT_FIFO;
    case FT_SOCK: return LINUX_DT_SOCK;
    case FT_LNK:  return LINUX_DT_LNK;
    case FT_FILE: return LINUX_DT_REG;
    default:      return 0U;
    }
}

static int64_t linux_getdents64(struct proc *p, int fd, uint64_t buf_va, size_t count) {
    if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
        return -EBADF;
    }
    struct file *f = proc_get_file(p, fd);
    if (f->type != FT_DIR) {
        return -ENOTDIR;
    }

    size_t written = 0;
    while (written + 32 <= count) {
        uint32_t idx = f->offset;
        uint64_t ino = 1;
        uint8_t  dtype = LINUX_DT_DIR;
        const char *name = NULL;
        struct malix_dirent de;

        if (idx == 0) {
            ino = f->inode ? f->inode->ino : 1;
            name = ".";
            dtype = LINUX_DT_DIR;
        } else if (idx == 1) {
            ino = (f->inode && f->inode->parent) ? f->inode->parent->ino : 1;
            name = "..";
            dtype = LINUX_DT_DIR;
        } else {
            int r = fs_readdir_idx(f, idx - 2U, &de);
            if (r <= 0) {
                break;
            }
            ino = de.ino;
            name = de.name;
            dtype = file_dtype(de.type);
        }

        size_t nlen = strlen(name);
        size_t reclen = ALIGN_UP(19UL + nlen + 1UL, 8UL);
        if (written + reclen > count) {
            break;
        }

        uint8_t entry[128];
        if (reclen > sizeof(entry)) {
            break;
        }
        memset(entry, 0, reclen);
        uint64_t d_ino = ino;
        int64_t  d_off = (int64_t)(idx + 1U);
        uint16_t d_reclen = (uint16_t)reclen;
        memcpy(entry + 0, &d_ino, 8);
        memcpy(entry + 8, &d_off, 8);
        memcpy(entry + 16, &d_reclen, 2);
        entry[18] = dtype;
        memcpy(entry + 19, name, nlen + 1);

        if (copy_to_user(p, buf_va + written, entry, reclen) < 0) {
            return written > 0 ? (int64_t)written : -EFAULT;
        }
        written += reclen;
        f->offset++;
    }
    return (int64_t)written;
}

static int64_t linux_dup_from(struct proc *p, int oldfd, int minfd, bool cloexec) {
    if (oldfd < 0 || oldfd >= NOFILE || !proc_get_file(p, oldfd) || minfd < 0 || minfd >= NOFILE) {
        return -EBADF;
    }
    for (int fd = minfd; fd < NOFILE; fd++) {
        if (!proc_get_file(p, fd)) {
            proc_set_file(p, fd, fs_file_dup(proc_get_file(p, oldfd)));
            if (cloexec) {
                p->fdtab->fd_cloexec |= (1ULL << fd);
            } else {
                p->fdtab->fd_cloexec &= ~(1ULL << fd);
            }
            return fd;
        }
    }
    return -EMFILE;
}

/* Resolve a path for readlinkat: /proc/self/... entries and real
 * ramfs symlinks.  Returns the byte count written or a negative errno. */
static int64_t do_readlinkat(struct proc *p, int dirfd, uint64_t path_va,
                             uint64_t buf_va, size_t bufsz) {
    char path[PATH_MAX];
    if (copy_str_from_user(p, path, path_va, sizeof(path)) < 0) {
        return -EFAULT;
    }
    const char *target = NULL;
    char tmp[PATH_MAX];
    if (strcmp(path, "/proc/self/exe") == 0) {
        target = p->exec_path[0] ? p->exec_path : "/disk/bin/busybox";
    } else if (strcmp(path, "/proc/self/cwd") == 0) {
        if (fs_get_path(proc_get_cwd(p), tmp, sizeof(tmp)) < 0) {
            return -ENOENT;
        }
        target = tmp;
    } else if (strncmp(path, "/proc/self/fd/", 14) == 0) {
        int fd = 0;
        const char *q = path + 14;
        bool ok = *q != '\0';
        while (*q) {
            if (*q < '0' || *q > '9') {
                ok = false;
                break;
            }
            fd = fd * 10 + (*q - '0');
            q++;
        }
        if (!ok || fd >= NOFILE || !proc_get_file(p, fd)) {
            return -ENOENT;
        }
        struct file *f = proc_get_file(p, fd);
        if (f->type == FT_PIPE) {
            /* Anonymous pipe: Linux reports a pipefs pseudo-path */
            strcpy(tmp, "pipe:[1]");
        } else if (!f->inode || fs_get_path(f->inode, tmp, sizeof(tmp)) < 0) {
            return -ENOENT;
        }
        target = tmp;
    } else {
        struct inode *base = dirfd_base(p, dirfd);
        if (!base) {
            return -EBADF;
        }
        struct inode *in = fs_resolve_nofollow(base, path);
        if (!in) {
            return -ENOENT;
        }
        if (in->type != FT_LNK) {
            fs_inode_put(in);
            return -EINVAL; /* regular files are not readable links */
        }
        ssize_t n = fs_readlink(in, tmp, sizeof(tmp) - 1);
        fs_inode_put(in);
        if (n < 0) {
            return -EIO;
        }
        tmp[n] = '\0';
        target = tmp;
    }

    size_t len = strlen(target);
    if (len > bufsz) {
        len = bufsz;
    }
    return copy_to_user(p, buf_va, target, len) < 0 ? -EFAULT : (int64_t)len;
}

/* fchmodat(dirfd, path, mode, flags): the permission bits of a file, or
 * with an empty path and AT_EMPTY_PATH those of what the descriptor has
 * open.  AT_SYMLINK_NOFOLLOW asks for a symlink's own bits: no file system
 * here keeps those, and Linux declines them for one that cannot */
static int64_t do_fchmodat(struct proc *p, int dirfd, uint64_t path_va, uint32_t mode,
                           uint64_t flags) {
    char path[PATH_MAX];
    if (copy_str_from_user(p, path, path_va, sizeof(path)) < 0) {
        return -EFAULT;
    }
    if (path[0] == '\0' && (flags & LINUX_AT_EMPTY_PATH)) {
        if (dirfd < 0 || dirfd >= NOFILE || !proc_get_file(p, dirfd)) {
            return -EBADF;
        }
        return fs_fchmod(proc_get_file(p, dirfd), mode);
    }
    struct inode *base = dirfd_base(p, dirfd);
    if (!base) {
        return -EBADF;
    }
    if (flags & LINUX_AT_SYMLINK_NOFOLLOW) {
        struct inode *in = fs_resolve_nofollow(base, path);
        if (!in) {
            return -ENOENT;
        }
        bool is_link = (in->type == FT_LNK);
        fs_inode_put(in);
        if (is_link) {
            return -EOPNOTSUPP;
        }
    }
    return fs_chmod(base, path, mode);
}

/* --- poll/pselect/ppoll/epoll true-blocking readiness engine --- */

struct linux_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

#define POLLIN   0x0001U
#define POLLOUT  0x0004U
#define POLLERR  0x0008U
#define POLLHUP  0x0010U
#define POLLNVAL 0x0020U

/* epoll */
#define EPOLLIN       0x00000001U
#define EPOLLOUT      0x00000004U
#define EPOLLERR      0x00000008U
#define EPOLLHUP      0x00000010U
#define EPOLLRDHUP    0x00002000U
#define EPOLLONESHOT  0x40000000U
#define EPOLLET       0x80000000U
#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3

/* aarch64: struct epoll_event is naturally aligned (data at offset 8,
 * size 16 — the packed 12-byte form is x86-only) */
struct linux_epoll_event {
    uint32_t events;
    uint64_t data;
};

#define LINUX_EP_MAX_ITEMS 128

struct linux_epoll_item {
    int      fd;
    uint32_t events;    /* requested + EPOLLET/EPOLLONESHOT */
    uint64_t data;
};

struct linux_epoll {
    struct spinlock      lock;
    struct linux_epoll_item items[LINUX_EP_MAX_ITEMS];
    int                  nitems;
};

static struct linux_epoll *epoll_create_obj(void) {
    struct linux_epoll *ep = (struct linux_epoll *)kmalloc(sizeof(*ep));
    if (!ep) {
        return NULL;
    }
    spin_init(&ep->lock);
    ep->nitems = 0;
    return ep;
}

/* Report the epoll revents of one item; masks kernel events (always OR'd
 * in) with the requested set.  EPOLLET/EPOLLONESHOT degrade to level
 * semantics (documented); ONESHOT clears the item's interest after it
 * fires.  Returns the revents. */
static uint32_t epoll_item_events(struct linux_epoll *ep, int idx,
                                  struct fdtable *ft, bool fire) {
    struct linux_epoll_item *it = &ep->items[idx];
    uint32_t ready = poll_file_events(ft, it->fd);
    uint32_t req = it->events & 0xDFFFFFFFU; /* without EPOLLET/ONESHOT */
    uint32_t rev = ready & (req | (POLLERR | POLLHUP));
    if (fire && rev != 0 && (it->events & EPOLLONESHOT)) {
        it->events &= ~(uint32_t)(EPOLLIN | EPOLLOUT | EPOLLRDHUP);
    }
    return rev;
}

/* The shared scan+block core lives in kernel/poll.c (poll_wait); both ABIs
 * run the exact same loop.  struct linux_pollfd and struct pollfd have the
 * same layout (int32 fd, int16 events, int16 revents): verified statically. */
_Static_assert(sizeof(struct linux_pollfd) == sizeof(struct pollfd),
               "linux_pollfd must match struct pollfd");
_Static_assert(__builtin_offsetof(struct linux_pollfd, revents) ==
               __builtin_offsetof(struct pollfd, revents),
               "linux_pollfd must match struct pollfd");

static uint64_t rel_ns_to_deadline(uint64_t ns) {
    if (ns == 0) {
        return timer_ticks(); /* already expired: single non-blocking scan */
    }
    uint64_t tick_ns = 1000000000UL / TIMER_HZ;
    return timer_ticks() + (ns + tick_ns - 1UL) / tick_ns;
}

/* --- Linux socket ABI helpers --- */

struct linux_msghdr {
    void    *msg_name;
    uint32_t msg_namelen;
    uint32_t __pad1;
    struct linux_iovec *msg_iov;
    uint64_t msg_iovlen;
    void    *msg_control;
    uint64_t msg_controllen;
    int32_t  msg_flags;
    uint32_t __pad2;
};

struct linux_sockaddr {
    uint16_t sa_family;
    char     sa_data[14];
};

/* AF_UNIX bind/connect argument (Linux sys/un.h); sun_path holds at most
 * UNIX_PATH_MAX-1 characters plus the NUL this ABI requires */
struct linux_sockaddr_un {
    uint16_t sun_family;
    char     sun_path[UNIX_PATH_MAX];
};

/* fd -> socket file (NULL when fd is not a socket) */
static struct file *sock_file_of(struct proc *p, int fd) {
    struct file *f = proc_get_file(p, fd);
    if (!f || f->type != FT_SOCK) {
        return NULL;
    }
    return f;
}

static int64_t sock_create_and_install(struct proc *p, int domain, int type,
                                       int proto, uint32_t lflags) {
    struct socket *s = sock_create(domain, type, proto);
    if (!s) {
        return -ENOMEM;
    }
    struct file *f = fs_file_from_socket(s);
    if (!f) {
        sock_close(s);
        return -EMFILE;
    }
    if (lflags & 0x800U) {      /* SOCK_NONBLOCK */
        f->flags |= O_NONBLOCK;
    }
    int fd = proc_alloc_fd(f);
    if (fd < 0) {
        fs_close(f);
        return fd;
    }
    if (lflags & 0x80000U) {    /* SOCK_CLOEXEC */
        p->fdtab->fd_cloexec |= (1ULL << fd);
    }
    return fd;
}

/* accept on fd with SOCK_CLOEXEC/SOCK_NONBLOCK flag handling */
static int64_t do_accept(struct proc *p, int fd, uint64_t addr_va,
                         uint64_t len_va, uint32_t lflags) {
    struct file *f = sock_file_of(p, fd);
    if (!f) {
        return -ENOTSOCK;
    }
    uint32_t pip = 0;
    uint16_t pport = 0;
    int err = 0;
    struct socket *cs = sock_accept(f->sock, &pip, &pport, &err,
                                    (f->flags & O_NONBLOCK) != 0);
    if (!cs) {
        return err < 0 ? err : -EIO;
    }
    struct file *cf = fs_file_from_socket(cs);
    if (!cf) {
        sock_close(cs);
        return -EMFILE;
    }
    if (lflags & 0x800U) {
        cf->flags |= O_NONBLOCK;
    }
    int cfd = proc_alloc_fd(cf);
    if (cfd < 0) {
        fs_close(cf);
        return cfd;
    }
    if (lflags & 0x80000U) {
        p->fdtab->fd_cloexec |= (1ULL << cfd);
    }
    if (addr_va != 0 && len_va != 0) {
        struct linux_sockaddr sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_family = 2; /* AF_INET */
        sa.sa_data[0] = (char)(pport >> 8);
        sa.sa_data[1] = (char)(pport & 0xFF);
        sa.sa_data[2] = (char)(pip >> 24);
        sa.sa_data[3] = (char)(pip >> 16);
        sa.sa_data[4] = (char)(pip >> 8);
        sa.sa_data[5] = (char)pip;
        uint32_t salen = 16;
        copy_to_user(p, addr_va, &sa, sizeof(sa));
        copy_to_user(p, len_va, &salen, sizeof(salen));
    }
    return cfd;
}

/* An address as the program gives it, a sockaddr_in: 0 when none is
 * given, -EFAULT when it cannot be read, -EAFNOSUPPORT for another family */
static int64_t read_sockaddr_in(struct proc *p, uint64_t addr_va, uint64_t addrlen,
                                uint32_t *ip, uint16_t *port) {
    if (addr_va == 0 || addrlen < 8) {
        return 0;
    }
    uint8_t sa[8]; /* sockaddr_in { family, port(be16), ip(be32) } */
    if (copy_from_user(p, sa, addr_va, sizeof(sa)) < 0) {
        return -EFAULT;
    }
    if (sa[0] != 2 || sa[1] != 0) {
        return -EAFNOSUPPORT;
    }
    *port = (uint16_t)(((uint16_t)sa[2] << 8) | sa[3]);
    *ip = ((uint32_t)sa[4] << 24) | ((uint32_t)sa[5] << 16) |
          ((uint32_t)sa[6] << 8) | sa[7];
    return 1;
}

/* An address into the program's memory as a sockaddr_in: as much of it
 * as `*slen_io` says the program made room for, and then the length it is
 * (sixteen) in `*slen_io`. */
static int64_t put_sockaddr_in(struct proc *p, uint64_t addr_va, uint32_t *slen_io,
                               uint32_t ip, uint16_t port) {
    uint32_t slen = slen_io ? *slen_io : 16;
    if (slen > 16) {
        slen = 16;
    }
    if (addr_va != 0 && slen >= 8) {
        struct linux_sockaddr sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_family = 2;
        sa.sa_data[0] = (char)(port >> 8);
        sa.sa_data[1] = (char)(port & 0xFF);
        sa.sa_data[2] = (char)(ip >> 24);
        sa.sa_data[3] = (char)((ip >> 16) & 0xFF);
        sa.sa_data[4] = (char)((ip >> 8) & 0xFF);
        sa.sa_data[5] = (char)(ip & 0xFF);
        if (copy_to_user(p, addr_va, &sa, slen) < 0) {
            return -EFAULT;
        }
    }
    if (slen_io) {
        *slen_io = 16;
    }
    return 0;
}

/* An address as recvfrom gives it: into `addr_va`, with the length in
 * `len_va` going in as the room and coming out as the length */
static int64_t put_sockaddr_at(struct proc *p, uint64_t addr_va, uint64_t len_va,
                               uint32_t ip, uint16_t port) {
    uint32_t room = 16;
    if (len_va != 0 && copy_from_user(p, &room, len_va, sizeof(room)) < 0) {
        return -EFAULT;
    }
    int64_t rc = put_sockaddr_in(p, addr_va, &room, ip, port);
    if (rc == 0 && len_va != 0 && copy_to_user(p, len_va, &room, sizeof(room)) < 0) {
        return -EFAULT;
    }
    return rc;
}

/* sendto: on a socket of datagrams one datagram, to the address given or
 * to the peer connect named; on any other file as a write */
static int64_t do_sendto(struct proc *p, int fd, uint64_t buf_va, size_t len,
                         uint64_t addr_va, uint64_t addrlen) {
    uint32_t ip = 0;
    uint16_t port = 0;
    int64_t named = read_sockaddr_in(p, addr_va, addrlen, &ip, &port);
    if (named < 0) {
        return named;
    }
    if (sock_get_type(sock_file_of(p, fd)->sock) == SOCK_DGRAM) {
        return sys_sendto(p, fd, buf_va, len, ip, port);
    }
    return write_with_sigpipe(p, fd, buf_va, len);
}

/* sendto/sendmsg core: iovs + optional connected send.  On a socket of
 * datagrams the iovecs are one datagram, whole, to the name if there is
 * one. */
static int64_t do_sendmsg(struct proc *p, int fd, uint64_t iov_va,
                          int iovcnt, bool datagram, uint64_t name_va, uint32_t namelen) {
    if (iovcnt < 0 || iovcnt > 64) {
        return -EINVAL;
    }
    if (datagram) {
        uint8_t one[UDP_MAX_PAYLOAD];
        size_t have = 0;
        uint32_t ip = 0;
        uint16_t port = 0;
        for (int i = 0; i < iovcnt; i++) {
            struct linux_iovec iov;
            if (copy_from_user(p, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov)) < 0) {
                return -EFAULT;
            }
            if (iov.iov_len == 0) {
                continue;
            }
            if (have + (size_t)iov.iov_len > sizeof(one)) {
                return -EMSGSIZE;
            }
            if (copy_from_user(p, one + have, iov.iov_base, (size_t)iov.iov_len) < 0) {
                return -EFAULT;
            }
            have += (size_t)iov.iov_len;
        }
        int64_t named = read_sockaddr_in(p, name_va, namelen, &ip, &port);
        if (named < 0) {
            return named;
        }
        if (named == 0) {
            ip = 0; /* the peer connect named */
        }
        return fs_sendto(sock_file_of(p, fd), one, have, ip, port);
    }
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct linux_iovec iov;
        if (copy_from_user(p, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov)) < 0) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        int64_t n = write_with_sigpipe(p, fd, iov.iov_base, (size_t)iov.iov_len);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += (ssize_t)n;
        if ((uint64_t)n < iov.iov_len) {
            break;
        }
    }
    return total;
}

/* recvmsg: on a socket of datagrams one datagram, over its iovecs, and
 * the name of who sent it where there is a msg_name */
static int64_t do_recvmsg(struct proc *p, int fd, uint64_t iov_va,
                          int iovcnt, uint64_t name_va, uint32_t *namelen_io) {
    if (iovcnt < 0 || iovcnt > 64) {
        return -EINVAL;
    }
    struct file *f = sock_file_of(p, fd);
    if (f && sock_get_type(f->sock) == SOCK_DGRAM) {
        uint8_t one[UDP_MAX_PAYLOAD];
        uint32_t ip = 0;
        uint16_t port = 0;
        /* The datagram is taken once: the iovecs are made good first */
        for (int i = 0; i < iovcnt; i++) {
            struct linux_iovec iov;
            if (copy_from_user(p, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov)) < 0) {
                return -EFAULT;
            }
            if (iov.iov_base != 0 && iov.iov_len != 0 &&
                user_range_ready(p, iov.iov_base,
                                 iov.iov_len < UDP_MAX_PAYLOAD ? iov.iov_len : UDP_MAX_PAYLOAD) < 0) {
                return -EFAULT;
            }
        }
        ssize_t n = fs_recvfrom(f, one, sizeof(one), &ip, &port);
        if (n < 0) {
            return n;
        }
        size_t left = (size_t)n, done = 0;
        for (int i = 0; i < iovcnt && left > 0; i++) {
            struct linux_iovec iov;
            if (copy_from_user(p, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov)) < 0) {
                return done > 0 ? (int64_t)done : -EFAULT;
            }
            if (iov.iov_len == 0 || iov.iov_base == 0) {
                continue;
            }
            size_t take = (size_t)iov.iov_len < left ? (size_t)iov.iov_len : left;
            if (copy_to_user(p, iov.iov_base, one + done, take) < 0) {
                return done > 0 ? (int64_t)done : -EFAULT;
            }
            done += take;
            left -= take;
        }
        int64_t rc = put_sockaddr_in(p, name_va, namelen_io, ip, port);
        return rc < 0 ? rc : (int64_t)done;
    }
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; i++) {
        struct linux_iovec iov;
        if (copy_from_user(p, &iov, iov_va + (uint64_t)i * sizeof(iov), sizeof(iov)) < 0) {
            return total > 0 ? total : -EFAULT;
        }
        if (iov.iov_len == 0) {
            continue;
        }
        int64_t n = sys_read(p, fd, iov.iov_base, (size_t)iov.iov_len);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += (ssize_t)n;
        if ((uint64_t)n < iov.iov_len) {
            break;
        }
    }
    return total;
}

/* setsockopt/getsockopt: accepted no-op stores + SO_TYPE/SO_ERROR gets */
static int64_t do_setsockopt(struct proc *p, int fd, int level, int opt) {
    struct file *f = sock_file_of(p, fd);
    if (!f) {
        return -ENOTSOCK;
    }
    (void)level;
    (void)opt;
    return 0; /* all options accepted (SO_REUSEADDR/KEEPALIVE/NODELAY/...) */
}

static int64_t do_getsockopt(struct proc *p, int fd, int level, int opt,
                             uint64_t val_va, uint64_t len_va) {
    (void)level;
    struct file *f = sock_file_of(p, fd);
    if (!f) {
        return -ENOTSOCK;
    }
    int val = 0;
    uint32_t len = 0;
    if (len_va && copy_from_user(p, &len, len_va, sizeof(len)) < 0) {
        return -EFAULT;
    }
    if (len == 0) {
        return 0;
    }
    if (len > 4) {
        len = 4;
    }
    if (opt == 3 /* SO_TYPE */) {
        val = sock_get_type(f->sock) == SOCK_DGRAM ? 2 : 1;
        if (sock_get_type(f->sock) == 4 /* SOCK_NETLINK */) {
            val = 3; /* SOCK_RAW */
        }
    } else if (opt == 4 /* SO_ERROR */) {
        val = 0;
    }
    if (copy_to_user(p, val_va, &val, len) < 0) {
        return -EFAULT;
    }
    if (len_va) {
        copy_to_user(p, len_va, &len, sizeof(len));
    }
    return 0;
}

/* epoll_pwait core: timeout ticks (0 = already expired scan, UINT64_MAX =
 * infinite), optional signal mask swap */
static int64_t do_epoll_pwait(struct proc *p, int epfd,
                              uint64_t events_va, int maxevents,
                              uint64_t deadline_tick, uint64_t mask_va,
                              bool mask_is_ptr_struct) {
    if (maxevents <= 0) {
        return -EINVAL;
    }
    struct file *f = proc_get_file(p, epfd);
    if (!f || f->type != FT_EPOLL || !f->epoll) {
        return -EBADF;
    }
    struct linux_epoll *ep = f->epoll;

    uint64_t saved_blocked = 0;
    bool swapped = false;
    if (mask_va != 0) {
        uint64_t newmask = 0;
        uint64_t mptr = mask_va;
        if (mask_is_ptr_struct) {
            /* pselect6-style: pointer to struct { ss; len } */
            if (copy_from_user(p, &mptr, mask_va, sizeof(mptr)) < 0) {
                return -EFAULT;
            }
            if (mptr == 0) {
                goto mask_done;
            }
        }
        if (copy_from_user(p, &newmask, mptr, sizeof(newmask)) < 0) {
            return -EFAULT;
        }
        saved_blocked = p->sig_blocked;
        sig_set_blocked(p, sig_mask_from_linux(newmask), SIG_SETMASK);
        swapped = true;
    }
mask_done:;

    struct linux_epoll_event *evbuf =
        (struct linux_epoll_event *)kmalloc((size_t)maxevents * sizeof(*evbuf));
    if (!evbuf) {
        if (swapped) {
            sig_set_blocked(p, saved_blocked, SIG_SETMASK);
        }
        return -ENOMEM;
    }

    struct fdtable *ft = p->fdtab;
    int64_t rc;
    uint64_t gen = poll_gen_snapshot();
    for (;;) {
        int count = 0;
        spin_lock(&ep->lock);
        for (int i = 0; i < ep->nitems && count < maxevents; i++) {
            uint32_t rev = epoll_item_events(ep, i, ft, true);
            if (rev != 0) {
                evbuf[count].events = rev;
                evbuf[count].data = ep->items[i].data;
                count++;
            }
        }
        spin_unlock(&ep->lock);
        if (count > 0) {
            rc = count;
            break;
        }
        if (sig_actionable_mask(p) != 0) {
            rc = -EINTR;
            break;
        }
        if (deadline_tick != UINT64_MAX && timer_ticks() >= deadline_tick) {
            rc = 0;
            break;
        }
        int rb = poll_block(deadline_tick, &gen);
        if (rb == -EINTR && sig_actionable_mask(p) != 0) {
            rc = -EINTR;
            break;
        }
        if (swapped && sig_actionable_mask(p) != 0) {
            rc = -EINTR;
            break;
        }
    }

    if (rc > 0 && copy_to_user(p, events_va, evbuf,
                               (size_t)rc * sizeof(*evbuf)) < 0) {
        rc = -EFAULT;
    }
    kfree(evbuf);
    if (swapped) {
        sig_wait_end(p, saved_blocked, rc == -EINTR);
    }
    return rc;
}



void linux_syscall_dispatch(struct trap_frame *tf) {
    struct proc *p = proc_current();
    uint64_t num = tf->x[8];
    uint64_t a0  = tf->x[0];
    uint64_t a1  = tf->x[1];
    uint64_t a2  = tf->x[2];
    uint64_t a3  = tf->x[3];
    uint64_t a4  = tf->x[4];
    uint64_t a5  = tf->x[5];
    int64_t  ret = -ENOSYS;

    /* Periodic page-cache flush tick (shared with the Malix ABI dispatch) */
    pagecache_maybe_flush();
    /* the inodes whose last reference went under a spinlock are let go of here, with none held */
    fs_release_retired();



    switch (num) {
    case LNR_GETCWD: {
        char buf[PATH_MAX];
        size_t sz = (size_t)a1;
        if (sz > sizeof(buf)) sz = sizeof(buf);
        int rc = fs_get_path(proc_get_cwd(p), buf, sz);
        if (rc == 0) {
            size_t len = strlen(buf) + 1;
            ret = copy_to_user(p, a0, buf, len) < 0 ? -EFAULT : (int64_t)len;
        } else {
            ret = rc;
        }
        break;
    }

    case LNR_DUP:
        ret = linux_dup_from(p, (int)a0, 0, false);
        break;

    case LNR_DUP3: {
        int oldfd = (int)a0;
        int newfd = (int)a1;
        if (oldfd < 0 || oldfd >= NOFILE || !proc_get_file(p, oldfd) ||
            newfd < 0 || newfd >= NOFILE) {
            ret = -EBADF;
            break;
        }
        if (oldfd == newfd) {
            ret = -EINVAL;
            break;
        }
        if (a2 != 0 && a2 != LINUX_O_CLOEXEC) {
            ret = -EINVAL;
            break;
        }
        proc_close_fd(p, newfd);
        proc_set_file(p, newfd, fs_file_dup(proc_get_file(p, oldfd)));
        if (a2 & LINUX_O_CLOEXEC) {
            p->fdtab->fd_cloexec |= (1ULL << newfd);
        } else {
            p->fdtab->fd_cloexec &= ~(1ULL << newfd);
        }
        ret = newfd;
        break;
    }

    case LNR_FCNTL: {
        int fd = (int)a0;
        int cmd = (int)a1;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
            ret = -EBADF;
            break;
        }
        struct file *f = proc_get_file(p, fd);
        switch (cmd) {
        case LINUX_F_DUPFD:
            ret = linux_dup_from(p, fd, (int)a2, false);
            break;
        case LINUX_F_DUPFD_CLOEXEC:
            ret = linux_dup_from(p, fd, (int)a2, true);
            break;
        case LINUX_F_GETFD:
            ret = (p->fdtab->fd_cloexec & (1ULL << fd)) ? FD_CLOEXEC : 0;
            break;
        case LINUX_F_SETFD:
            if (a2 & FD_CLOEXEC) {
                p->fdtab->fd_cloexec |= (1ULL << fd);
            } else {
                p->fdtab->fd_cloexec &= ~(1ULL << fd);
            }
            ret = 0;
            break;
        case LINUX_F_GETFL:
            ret = f->flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
            break;
        case LINUX_F_SETFL:
            f->flags = (f->flags & ~(uint32_t)(O_APPEND | O_NONBLOCK)) |
                       (uint32_t)(a2 & (O_APPEND | O_NONBLOCK));
            ret = 0;
            break;
        case LINUX_F_GETLK: {
            /* What would refuse the lock asked for: a lock of another
             * process, told as it is; or that nothing would, the kind of
             * lock alone being changed */
            struct linux_flock fl;
            if (copy_from_user(p, &fl, a2, sizeof(fl)) < 0) {
                ret = -EFAULT;
                break;
            }
            struct filelock_found found;
            ret = fs_fcntl_lock(p, f, LINUX_F_GETLK, fl.l_type, fl.l_whence,
                                fl.l_start, fl.l_len, &found);
            if (ret != 0) {
                break;
            }
            fl.l_type = (int16_t)found.type;
            if (found.type != LINUX_F_UNLCK) {
                fl.l_whence = 0; /* SEEK_SET */
                fl.l_start  = found.start;
                fl.l_len    = found.len;
                fl.l_pid    = found.pid;
            }
            ret = copy_to_user(p, a2, &fl, sizeof(fl)) < 0 ? -EFAULT : 0;
            break;
        }
        case LINUX_F_SETLK:
        case LINUX_F_SETLKW: {
            /* A record lock of the process on a range of the file, as POSIX
             * has them: kernel/filelock.c */
            struct linux_flock fl;
            if (copy_from_user(p, &fl, a2, sizeof(fl)) < 0) {
                ret = -EFAULT;
                break;
            }
            ret = fs_fcntl_lock(p, f, cmd, fl.l_type, fl.l_whence, fl.l_start, fl.l_len, NULL);
            break;
        }
        case LINUX_F_SETPIPE_SZ:
            ret = PIPE_BUF_SIZE; /* one capacity, that of every pipe */
            break;
        case LINUX_F_GETPIPE_SZ:
            ret = PIPE_BUF_SIZE;
            break;
        default:
            ret = -EINVAL;
            break;
        }
        break;
    }

    case LNR_IOCTL: {
        int fd = (int)a0;
        uint32_t req = (uint32_t)a1;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
            ret = -EBADF;
            break;
        }
        struct file *f = proc_get_file(p, fd);
        /* FIONBIO applies to any kind of file on Linux, sockets above all:
         * Python's setblocking()/settimeout() use it instead of fcntl */
        if (req == LINUX_FIONBIO) {
            int on = 0;
            if (copy_from_user(p, &on, a2, sizeof(on)) < 0) {
                ret = -EFAULT;
            } else {
                if (on) {
                    f->flags |= O_NONBLOCK;
                } else {
                    f->flags &= ~(uint32_t)O_NONBLOCK;
                }
                ret = 0;
            }
            break;
        }
        if (f->type == FT_TTY) {
            if (req == LINUX_TIOCGPGRP) {
                pid_t pg = tty_tcgetpgrp(p, fd);
                if (pg >= 0) {
                    ret = copy_to_user(p, a2, &pg, sizeof(pg)) < 0 ? -EFAULT : 0;
                } else {
                    ret = pg;
                }
            } else if (req == LINUX_TIOCSPGRP) {
                pid_t pg = 0;
                if (copy_from_user(p, &pg, a2, sizeof(pg)) < 0) {
                    ret = -EFAULT;
                } else {
                    ret = tty_tcsetpgrp(p, fd, pg);
                }
            } else if (req == LINUX_TIOCGSID) {
                pid_t sid = tty_session_of(f->tty);
                if (sid > 0 && sid == p->sid) {
                    ret = copy_to_user(p, a2, &sid, sizeof(sid)) < 0 ? -EFAULT : 0;
                } else {
                    ret = -LINUX_ENOTTY;
                }
            } else {
                ret = tty_ioctl(f->tty, f->tty_master, req, a2, p);
            }
            break;
        }
        if (f->type != FT_DEV) {
            ret = -LINUX_ENOTTY;
            break;
        }
        if (req == LINUX_TIOCGWINSZ) {
            struct linux_winsize ws = { .ws_row = 24, .ws_col = 80, .ws_xpixel = 0, .ws_ypixel = 0 };
            ret = copy_to_user(p, a2, &ws, sizeof(ws)) < 0 ? -EFAULT : 0;
        } else if (req == LINUX_TIOCSWINSZ) {
            ret = 0;
        } else if (req == LINUX_TCGETS) {
            ret = -LINUX_ENOTTY;
        } else if (req == LINUX_TCSETS || req == LINUX_TCSETSW || req == LINUX_TCSETSF) {
            ret = -LINUX_ENOTTY;
        } else if (req == LINUX_TIOCGPGRP) {
            pid_t pg = tty_tcgetpgrp(p, (int)a0);
            if (pg >= 0) {
                ret = copy_to_user(p, a2, &pg, sizeof(pg)) < 0 ? -EFAULT : 0;
            } else {
                ret = pg;
            }
        } else if (req == LINUX_TIOCSPGRP) {
            pid_t pg = 0;
            if (copy_from_user(p, &pg, a2, sizeof(pg)) < 0) {
                ret = -EFAULT;
            } else {
                ret = tty_tcsetpgrp(p, (int)a0, pg);
            }
        } else if (req == LINUX_TIOCGSID) {
            ret = -LINUX_ENOTTY;
        } else if (req == LINUX_TIOCSCTTY) {
            ret = -LINUX_ENOTTY;
        } else if (req == LINUX_TIOCNOTTY || req == LINUX_TIOCEXCL || req == LINUX_TIOCNXCL) {
            ret = 0;
        } else if (req == LINUX_FIONREAD) {
            int avail = 0;
            if (f->type == FT_DEV) {
                avail = uart_rx_available();
            } else {
                avail = 0;
            }
            ret = copy_to_user(p, a2, &avail, sizeof(avail)) < 0 ? -EFAULT : 0;
        } else {
            ret = -LINUX_ENOTTY;
        }
        break;
    }

    case LNR_MKDIRAT: {
        struct inode *base = dirfd_base(p, (int)a0);
        char path[PATH_MAX];
        if (!base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        ret = fs_mkdir(base, path, (uint32_t)a2 & ~proc_get_umask(p));
        break;
    }

    case LNR_UNLINKAT: {
        struct inode *base = dirfd_base(p, (int)a0);
        char path[PATH_MAX];
        if (!base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        if (a2 & LINUX_AT_REMOVEDIR) {
            struct inode *in = fs_resolve(base, path);
            if (!in) { ret = -ENOENT; break; }
            bool isdir = (in->type == FT_DIR);
            fs_inode_put(in);
            if (!isdir) { ret = -ENOTDIR; break; }
        }
        ret = fs_unlink(base, path);
        break;
    }

    case LNR_SYMLINKAT: {
        /* symlinkat(target, newdirfd, linkpath): a link in the tree in RAM or
         * on a disk of ext2, the target being what it holds.  zlib's build
         * makes two for its shared library */
        char target[PATH_MAX];
        char linkpath[PATH_MAX];
        if (copy_str_from_user(p, target, a0, sizeof(target)) < 0) { ret = -EFAULT; break; }
        struct inode *base = dirfd_base(p, (int)a1);
        if (!base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, linkpath, a2, sizeof(linkpath)) < 0) { ret = -EFAULT; break; }
        ret = fs_symlink(base, target, linkpath);
        break;
    }

    case LNR_LINKAT: {
        /* linkat(olddirfd, oldpath, newdirfd, newpath, flags): a second name
         * for a file of a disk of ext2, one inode under two names.  git makes
         * one for every object it writes: the file written first under a name
         * of its own and then under a name of its content, so that two
         * writing the same object at once come to one.  The tree in RAM keeps
         * no hard link and answers EPERM.  The flag says whether a symlink
         * the old path names is gone through to what it names; without it
         * the link itself has a second name */
        if (a4 & ~LINUX_AT_SYMLINK_FOLLOW) { ret = -EINVAL; break; }
        char oldpath[PATH_MAX];
        char newpath[PATH_MAX];
        struct inode *old_base = dirfd_base(p, (int)a0);
        if (!old_base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, oldpath, a1, sizeof(oldpath)) < 0) { ret = -EFAULT; break; }
        struct inode *new_base = dirfd_base(p, (int)a2);
        if (!new_base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, newpath, a3, sizeof(newpath)) < 0) { ret = -EFAULT; break; }
        ret = fs_link(old_base, oldpath, new_base, newpath,
                      (a4 & LINUX_AT_SYMLINK_FOLLOW) != 0U);
        break;
    }

    case LNR_FACCESSAT:
    case LNR_FACCESSAT2: {
        struct inode *base = dirfd_base(p, (int)a0);
        char path[PATH_MAX];
        if (!base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        uint32_t how = (uint32_t)a2;
        if ((how & ~7U) != 0U) { ret = -EINVAL; break; }
        if (how == 0U) {
            struct malix_stat st;
            ret = fs_stat_path(base, path, &st);
            break;
        }
        struct inode *in = fs_resolve(base, path);
        if (!in) { ret = fs_resolve_err(p) ? fs_resolve_err(p) : -ENOENT; break; }
        /* the bits are asked of the real identity, as access(2) does, or of
         * the effective one where AT_EACCESS says so; and root is the one
         * asked of: a set-user-id program is refused, by its real user, the
         * files of root */
        bool effective = (a3 & 0x200U) != 0U;
        uint32_t ask_uid = effective ? p->euid : p->uid;
        uint32_t mask = ((how & 4U) ? MAY_READ : 0U) | ((how & 2U) ? MAY_WRITE : 0U) |
                        ((how & 1U) ? MAY_EXEC : 0U);
        ret = fs_may_access_bits(in->mode, in->uid, in->gid, mask, ask_uid,
                                 effective ? p->egid : p->gid, ask_uid == 0U);
        fs_inode_put(in);
        break;
    }

    case LNR_CHDIR: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) { ret = -EFAULT; break; }
        struct inode *in = fs_resolve(proc_get_cwd(p), path);
        if (!in) { ret = fs_resolve_err(p) ? fs_resolve_err(p) : -ENOENT; break; }
        if (in->type != FT_DIR) { fs_inode_put(in); ret = -ENOTDIR; break; }
        ret = fs_may_access(in, MAY_EXEC);
        if (ret) { fs_inode_put(in); break; }
        proc_set_cwd(p, in);
        ret = 0;
        break;
    }

    case LNR_FCHDIR: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd) || !proc_get_file(p, fd)->inode) {
            ret = -EBADF;
            break;
        }
        struct inode *in = proc_get_file(p, fd)->inode;
        if (in->type != FT_DIR) {
            ret = -ENOTDIR;
            break;
        }
        ret = fs_may_access(in, MAY_EXEC);
        if (ret) {
            break;
        }
        struct inode *new_cwd = fs_inode_get(in);
        proc_set_cwd(p, new_cwd);
        ret = 0;
        break;
    }

    case LNR_OPENAT: {
        struct inode *base = dirfd_base(p, (int)a0);
        char path[PATH_MAX];
        if (!base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        uint32_t lflags = (uint32_t)a2;
        /* O_NONBLOCK goes in from the start: on a named pipe it says whether
         * the opening itself waits for the other end */
        uint32_t mflags = lflags & (O_ACCMODE | O_CREAT | O_TRUNC | O_APPEND | O_NONBLOCK);
        if ((lflags & LINUX_O_EXCL) && (lflags & O_CREAT)) {
            struct malix_stat st;
            if (fs_stat_path(base, path, &st) == 0) {
                ret = -EEXIST;
                break;
            }
        }
        int err = 0;
        /* a new file gets the mode the program gives, less the umask, as on Linux */
        struct file *f = fs_open(base, path, mflags, (uint32_t)a3 & ~proc_get_umask(p), &err);
        if (!f) {
            ret = err;
            break;
        }
        if ((lflags & LINUX_O_DIRECTORY) && f->inode && f->inode->type != FT_DIR) {
            fs_close(f);
            ret = -ENOTDIR;
            break;
        }
        /* Keep O_NONBLOCK visible to fs_read/fs_write on the open file */
        if (lflags & LINUX_O_NONBLOCK) {
            f->flags |= O_NONBLOCK;
        }
        int fd = proc_alloc_fd(f);
        if (fd < 0) {
            fs_close(f);
            ret = fd;
            break;
        }
        p->fdtab->fd_cloexec &= ~(1ULL << fd);
        if (lflags & LINUX_O_CLOEXEC) {
            p->fdtab->fd_cloexec |= (1ULL << fd);
        }
        ret = fd;
        break;
    }

    case LNR_CLOSE: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
            ret = -EBADF;
            break;
        }
        proc_close_fd(p, fd);
        ret = 0;
        break;
    }

    case LNR_CLOSE_RANGE: {
        uint32_t first = (uint32_t)a0;
        uint32_t last  = a1 == 0xFFFFFFFFUL ? (uint32_t)(NOFILE - 1) : (uint32_t)a1;
        if (a2 != 0 || first > last) {
            ret = -EINVAL;
            break;
        }
        for (uint32_t fd = first; fd <= last && fd < NOFILE; fd++) {
            proc_close_fd(p, (int)fd);
        }
        ret = 0;
        break;
    }

    case LNR_PIPE2: {
        struct file *rf = NULL;
        struct file *wf = NULL;
        int rc = fs_pipe_create(&rf, &wf);
        if (rc < 0) { ret = rc; break; }
        if (a1 & LINUX_O_NONBLOCK) {
            rf->flags |= O_NONBLOCK;
            wf->flags |= O_NONBLOCK;
        }
        int fds[2];
        fds[0] = proc_alloc_fd(rf);
        if (fds[0] < 0) { fs_close(rf); fs_close(wf); ret = fds[0]; break; }
        fds[1] = proc_alloc_fd(wf);
        if (fds[1] < 0) { fs_close(rf); proc_set_file(p, fds[0], NULL); fs_close(wf); ret = fds[1]; break; }
        p->fdtab->fd_cloexec &= ~((1ULL << fds[0]) | (1ULL << fds[1]));
        if (a1 & LINUX_O_CLOEXEC) {
            p->fdtab->fd_cloexec |= (1ULL << fds[0]) | (1ULL << fds[1]);
        }
        if (copy_to_user(p, a0, fds, sizeof(fds)) < 0) {
            fs_close(rf); fs_close(wf);
            proc_set_file(p, fds[0], NULL); proc_set_file(p, fds[1], NULL);
            ret = -EFAULT;
            break;
        }
        ret = 0;
        break;
    }

    case LNR_GETDENTS64:
        ret = linux_getdents64(p, (int)a0, a1, (size_t)a2);
        break;

    case LNR_LSEEK: {
        int fd = (int)a0;
        int64_t off = (int64_t)a1;
        int whence = (int)a2;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) { ret = -EBADF; break; }
        struct file *f = proc_get_file(p, fd);
        if (f->type == FT_PIPE || f->type == FT_SOCK) { ret = -29; /* ESPIPE */ break; }
        int64_t base_off = 0;
        if (whence == LINUX_SEEK_SET) base_off = 0;
        else if (whence == LINUX_SEEK_CUR) base_off = (int64_t)f->offset;
        else if (whence == LINUX_SEEK_END) base_off = f->inode ? (int64_t)f->inode->size : 0;
        else { ret = -EINVAL; break; }
        int64_t npos = base_off + off;
        if (npos < 0) { ret = -EINVAL; break; }
        f->offset = (uint32_t)npos;
        ret = npos;
        break;
    }

    case LNR_READ:
        ret = sys_read(p, (int)a0, a1, (size_t)a2);
        break;

    case LNR_WRITE:
        ret = write_with_sigpipe(p, (int)a0, a1, (size_t)a2);
        break;

    case LNR_READV:
        ret = linux_readv(p, (int)a0, a1, (int)a2);
        break;

    case LNR_WRITEV:
        ret = linux_writev(p, (int)a0, a1, (int)a2);
        break;

    case LNR_PREAD64: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) { ret = -EBADF; break; }
        uint32_t saved = proc_get_file(p, fd)->offset;
        proc_get_file(p, fd)->offset = (uint32_t)a3;
        ret = sys_read(p, fd, a1, (size_t)a2);
        proc_get_file(p, fd)->offset = saved;
        break;
    }

    case LNR_PWRITE64: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) { ret = -EBADF; break; }
        uint32_t saved = proc_get_file(p, fd)->offset;
        proc_get_file(p, fd)->offset = (uint32_t)a3;
        ret = sys_write(p, fd, a1, (size_t)a2);
        proc_get_file(p, fd)->offset = saved;
        break;
    }

    case LNR_READLINKAT:
        ret = do_readlinkat(p, (int)a0, a1, a2, (size_t)a3);
        break;

    case LNR_SPLICE: {
        /* splice(fd_in, off_in, fd_out, off_out, len, flags): what one
         * descriptor has read moved to another through the kernel, a page
         * at a time, with one of the two a pipe, as Linux has it.  grep
         * passes the rest of a pipe on this way.  The flags are the two
         * hints, MOVE and MORE; an offset given, the gift of pages, or two
         * descriptors that are no pipe, Linux refuses with EINVAL, and so
         * does this */
        if (a1 != 0 || a3 != 0 || (a5 & ~(LINUX_SPLICE_F_MOVE | LINUX_SPLICE_F_MORE))) {
            ret = -EINVAL;
            break;
        }
        struct file *fin = (a0 < NOFILE) ? proc_get_file(p, (int)a0) : NULL;
        struct file *fout = (a2 < NOFILE) ? proc_get_file(p, (int)a2) : NULL;
        if (!fin || !fout) { ret = -EBADF; break; }
        if ((fin->type == FT_PIPE && fin->pipe_write) ||
            (fout->type == FT_PIPE && !fout->pipe_write) ||
            (fin->type != FT_PIPE && fout->type != FT_PIPE)) {
            ret = -EINVAL;
            break;
        }
        if (a4 == 0) { ret = 0; break; }
        uint8_t *page = palloc();
        if (!page) { ret = -ENOMEM; break; }
        ssize_t n = fs_read(fin, page, a4 > PAGE_SIZE ? PAGE_SIZE : (size_t)a4);
        if (n > 0) {
            n = fs_write(fout, page, (size_t)n);
        }
        pfree(page);
        ret = n;
        break;
    }

    case LNR_NEWFSTATAT: {
        int dirfd = (int)a0;
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        struct linux_stat lst;
        if (path[0] == '\0' && (a3 & LINUX_AT_EMPTY_PATH)) {
            if (dirfd < 0 || dirfd >= NOFILE || !proc_get_file(p, dirfd)) { ret = -EBADF; break; }
            stat_of_file(&lst, proc_get_file(p, dirfd));
        } else {
            struct inode *base = dirfd_base(p, dirfd);
            if (!base) { ret = -EBADF; break; }
            struct inode *in;
            if (a3 & 0x100U) { /* AT_SYMLINK_NOFOLLOW */
                in = fs_resolve_nofollow(base, path);
            } else {
                in = fs_resolve(base, path);
            }
            if (!in) { ret = fs_resolve_err(p) ? fs_resolve_err(p) : -ENOENT; break; }
            fill_linux_stat_dev(&lst, in->type, in->ino, in->size, in->nlink, in->mode, in->mtime_ns,
                                in->rdev_major, in->rdev_minor, in->uid, in->gid);
            fs_inode_put(in);
        }
        ret = copy_to_user(p, a2, &lst, sizeof(lst)) < 0 ? -EFAULT : 0;
        break;
    }

    case LNR_FSTAT: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) { ret = -EBADF; break; }
        struct linux_stat lst;
        stat_of_file(&lst, proc_get_file(p, fd));
        ret = copy_to_user(p, a1, &lst, sizeof(lst)) < 0 ? -EFAULT : 0;
        break;
    }

    case LNR_STATX: {
        int dirfd = (int)a0;
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        struct linux_statx sx;
        if (path[0] == '\0' && (a2 & LINUX_AT_EMPTY_PATH)) {
            if (dirfd < 0 || dirfd >= NOFILE || !proc_get_file(p, dirfd)) { ret = -EBADF; break; }
            statx_of_file(&sx, proc_get_file(p, dirfd));
        } else {
            struct inode *base = dirfd_base(p, dirfd);
            if (!base) { ret = -EBADF; break; }
            struct inode *in;
            if (a2 & 0x100U) { /* AT_SYMLINK_NOFOLLOW */
                in = fs_resolve_nofollow(base, path);
            } else {
                in = fs_resolve(base, path);
            }
            if (!in) { ret = fs_resolve_err(p) ? fs_resolve_err(p) : -ENOENT; break; }
            fill_linux_statx_dev(&sx, in->type, in->ino, in->size, in->nlink, in->mode, in->mtime_ns,
                                 in->rdev_major, in->rdev_minor, in->uid, in->gid);
            fs_inode_put(in);
        }
        ret = copy_to_user(p, a4, &sx, sizeof(sx)) < 0 ? -EFAULT : 0;
        break;
    }

    case LNR_TRUNCATE: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) { ret = -EFAULT; break; }
        struct inode *in = fs_resolve(proc_get_cwd(p), path);
        if (!in) { ret = -ENOENT; break; }
        if (in->type != FT_FILE) { fs_inode_put(in); ret = -EINVAL; break; }
        ret = fs_truncate_inode(in, (uint32_t)a1);
        fs_inode_put(in);
        break;
    }

    case LNR_FTRUNCATE: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd) || !proc_get_file(p, fd)->inode) {
            ret = -EBADF;
            break;
        }
        if (proc_get_file(p, fd)->type != FT_FILE) {
            ret = -EINVAL;
            break;
        }
        ret = fs_truncate_inode(proc_get_file(p, fd)->inode, (uint32_t)a1);
        break;
    }

    case LNR_STATFS:
    case LNR_FSTATFS: {
        /* struct statfs (asm-generic, 120 bytes); shutil.disk_usage uses it */
        struct linux_statfs {
            int64_t  f_type;
            int64_t  f_bsize;
            int64_t  f_blocks;
            int64_t  f_bfree;
            int64_t  f_bavail;
            int64_t  f_files;
            int64_t  f_ffree;
            uint8_t  f_fsid[8];
            int64_t  f_namelen;
            int64_t  f_frsize;
            int64_t  f_flags;
            int64_t  f_spare[4];
        } sf;
        memset(&sf, 0, sizeof(sf));
        sf.f_type   = 0xEF53;          /* ext2 superblock magic */
        sf.f_bsize  = 4096;
        sf.f_namelen = NAME_MAX;
        sf.f_frsize = 4096;
        sf.f_flags  = 0;
        sf.f_blocks = 128 * 1024UL;    /* fixed accounting: 512 MiB pool */
        sf.f_bfree  = sf.f_blocks / 2;
        sf.f_bavail = sf.f_bfree;
        sf.f_files  = 65536;
        sf.f_ffree  = 32768;
        ret = copy_to_user(p, a1, &sf, sizeof(sf)) < 0 ? -EFAULT : 0; /* both take buf at x1 */
        break;
    }

    case LNR_RENAMEAT:
    case LNR_RENAMEAT2: {
        /* renameat(olddirfd, oldpath, newdirfd, newpath[, flags]) */
        struct inode *base_old = dirfd_base(p, (int)a0);
        struct inode *base_new = dirfd_base(p, (int)a2);
        char oldp[PATH_MAX];
        char newp[PATH_MAX];
        if (!base_old || !base_new) { ret = -EBADF; break; }
        if (copy_str_from_user(p, oldp, a1, sizeof(oldp)) < 0) { ret = -EFAULT; break; }
        if (copy_str_from_user(p, newp, a3, sizeof(newp)) < 0) { ret = -EFAULT; break; }
        if (num == LNR_RENAMEAT2 && a4 != 0) {
            ret = -EINVAL; /* RENAME_* flag combinations unsupported */
            break;
        }
        ret = fs_rename(base_old, oldp, base_new, newp);
        break;
    }

    case LNR_UTIMENSAT: {
        /* utimensat(dirfd, path, times, flags): the time of the last change
         * set, to the nanosecond.  Malix keeps one time for a file and not
         * three, so it is the second of the two, the time of modification,
         * that is taken.  A null times is now for both; UTIME_OMIT in the
         * field leaves the time as it is; UTIME_NOW sets it.  A null path is
         * the descriptor's own file, which is futimens */
        int dirfd = (int)a0;
        char path[PATH_MAX];
        path[0] = '\0';
        /* glibc's futimens passes no path at all, where an empty one says
         * the same */
        if (a1 != 0 && copy_str_from_user(p, path, a1, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        uint64_t when = timer_walltime_ns();
        if (a2 != 0) {
            struct linux_timespec times[2];
            if (copy_from_user(p, times, a2, sizeof(times)) < 0) { ret = -EFAULT; break; }
            int64_t nsec = times[1].tv_nsec;
            if (nsec == (int64_t)LINUX_UTIME_OMIT) {
                break;
            }
            if (nsec != (int64_t)LINUX_UTIME_NOW) {
                if (times[1].tv_sec < 0 || nsec < 0 || nsec >= 1000000000LL) {
                    ret = -EINVAL;
                    break;
                }
                when = (uint64_t)times[1].tv_sec * 1000000000UL + (uint64_t)nsec;
            }
        }
        if (path[0] == '\0') {
            if (dirfd < 0 || dirfd >= NOFILE || !proc_get_file(p, dirfd)) { ret = -EBADF; break; }
            ret = fs_futime(proc_get_file(p, dirfd), when);
            break;
        }
        struct inode *base = dirfd_base(p, dirfd);
        if (!base) { ret = -EBADF; break; }
        ret = fs_utime(base, path, when);
        break;
    }

    case LNR_SETXATTR:
    case LNR_LSETXATTR:
    case LNR_FSETXATTR:
    case LNR_GETXATTR:
    case LNR_LGETXATTR:
    case LNR_FGETXATTR:
    case LNR_LISTXATTR:
    case LNR_LLISTXATTR:
    case LNR_FLISTXATTR:
    case LNR_REMOVEXATTR:
    case LNR_LREMOVEXATTR:
    case LNR_FREMOVEXATTR:
        /* No file system here keeps extended attributes, and this is the
         * answer Linux gives for one without them.  ls looks for an access
         * list and for a capability on every file it lists */
        ret = -EOPNOTSUPP;
        break;

    case LNR_FADVISE64:
        /* posix_fadvise: advice on how a file is about to be read.  Files
         * are read one way here, and the advice is taken as given: cp
         * offers it of every file */
        ret = 0;
        break;

    case LNR_MEMBARRIER:
    case LNR_SIGNALFD4:
    case LNR_PIDFD_OPEN:
    case LNR_IO_URING_SETUP:
    case LNR_COPY_FILE_RANGE:
        ret = -ENOSYS; /* known-unimplemented: fail quietly (glibc/python
                        * fall back without a kernel log; cp begins each
                        * file with copy_file_range and copies it by read
                        * and write when that is declined) */
        break;

    case LNR_MKNODAT: {
        /* mknodat(2), which mkfifo(3) is on Linux: a named pipe where the
         * mode says one, on the kernel's tree of files in RAM or on a disk */
        struct inode *base = dirfd_base(p, (int)a0);
        char path[PATH_MAX];
        if (!base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        ret = fs_mknod(base, path, (uint32_t)a2 & ~proc_get_umask(p), a3);
        break;
    }

    case LNR_FCHOWNAT: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        uint32_t owner = (uint32_t)a2, group = (uint32_t)a3;
        if (path[0] == '\0' && (a4 & LINUX_AT_EMPTY_PATH)) {
            if ((int)a0 < 0 || (int)a0 >= NOFILE || !proc_get_file(p, (int)a0)) { ret = -EBADF; break; }
            ret = fs_fchown(proc_get_file(p, (int)a0), owner, group);
            break;
        }
        struct inode *base = dirfd_base(p, (int)a0);
        if (!base) { ret = -EBADF; break; }
        if (a4 & LINUX_AT_SYMLINK_NOFOLLOW) {
            ret = fs_lchown(base, path, owner, group);   /* the last name for what it is, a link included */
            break;
        }
        ret = fs_chown(base, path, owner, group);
        break;
    }
    case LNR_FCHOWN: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) { ret = -EBADF; break; }
        ret = fs_fchown(proc_get_file(p, fd), (uint32_t)a1, (uint32_t)a2);
        break;
    }

    case LNR_FCHMOD: {
        /* fchmod(2): the permission bits of what the descriptor has open */
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) { ret = -EBADF; break; }
        ret = fs_fchmod(proc_get_file(p, fd), (uint32_t)a1);
        break;
    }

    case LNR_FCHMODAT:
        ret = do_fchmodat(p, (int)a0, a1, (uint32_t)a2, 0);
        break;

    case LNR_FCHMODAT2:
        /* fchmodat2(dirfd, path, mode, flags): fchmodat with a flags word.
         * glibc's chmod asks for it first, and GNU tar sets the bits of
         * every file it unpacks.  A flag Linux does not know is refused, as
         * it refuses it */
        if (a3 & ~(LINUX_AT_EMPTY_PATH | LINUX_AT_SYMLINK_NOFOLLOW)) { ret = -EINVAL; break; }
        ret = do_fchmodat(p, (int)a0, a1, (uint32_t)a2, a3);
        break;

    case LNR_EXIT:
        /* exit(2): terminate just the calling thread */
        proc_thread_exit(EXIT_STATUS((int)a0));
        break;

    case LNR_EXIT_GROUP:
        /* exit_group(2): kill every thread, report status once */
        proc_exit(EXIT_STATUS((int)a0));
        break;

    case LNR_SET_TID_ADDRESS:
        p->clear_child_tid = a0;
        ret = p->tgid;
        break;

    case LNR_SET_ROBUST_LIST:
        p->robust_head = a0;
        p->robust_len = (uint32_t)a1;
        ret = 0;
        break;

    case LNR_GET_ROBUST_LIST: {
        if (a1) {
            uint32_t len = p->robust_len;
            if (copy_to_user(p, a1, &len, sizeof(len)) < 0) { ret = -EFAULT; break; }
        }
        if (a0) {
            if (copy_to_user(p, a0, &p->robust_head, sizeof(p->robust_head)) < 0) {
                ret = -EFAULT;
                break;
            }
        }
        ret = 0;
        break;
    }

    case LNR_PPOLL: {
        /* ppoll(fds, nfds, tmo, sigmask, sigsetsize): truly blocks */
        int nfds = (int)a1;
        if (nfds < 0 || nfds > NOFILE * 2) {
            ret = -EINVAL;
            break;
        }
        int scan = nfds < NOFILE ? nfds : NOFILE;
        struct linux_pollfd *pfds = scan > 0
            ? (struct linux_pollfd *)kmalloc((size_t)scan * sizeof(*pfds)) : NULL;
        if (scan > 0 && !pfds) {
            ret = -ENOMEM;
            break;
        }
        if (scan > 0 && copy_from_user(p, pfds, a0,
                                       (size_t)scan * sizeof(struct linux_pollfd)) < 0) {
            kfree(pfds);
            ret = -EFAULT;
            break;
        }
        uint64_t deadline = 0;
        if (a2 != 0) {
            struct linux_timespec ts;
            if (copy_from_user(p, &ts, a2, sizeof(ts)) < 0) {
                kfree(pfds);
                ret = -EFAULT;
                break;
            }
            uint64_t ns = (uint64_t)(ts.tv_sec > 0 ? ts.tv_sec : 0) * 1000000000UL +
                          (uint64_t)(ts.tv_nsec > 0 ? ts.tv_nsec : 0);
            deadline = rel_ns_to_deadline(ns);
        }
        /* Signal mask swap around the wait (like pselect) */
        uint64_t saved_blocked = 0;
        bool swapped = false;
        if (a3 != 0 && a4 == 8) {
            uint64_t newmask = 0;
            if (copy_from_user(p, &newmask, a3, sizeof(newmask)) < 0) {
                kfree(pfds);
                ret = -EFAULT;
                break;
            }
            saved_blocked = p->sig_blocked;
            sig_set_blocked(p, sig_mask_from_linux(newmask), SIG_SETMASK);
            swapped = true;
        }
        ret = poll_wait(p, (struct pollfd *)pfds, scan, deadline);
        if (swapped) {
            sig_wait_end(p, saved_blocked, ret == -EINTR);
        }
        if (scan > 0) {
            copy_to_user(p, a0, pfds, (size_t)scan * sizeof(struct linux_pollfd));
            kfree(pfds);
        }
        break;
    }

    case LNR_PSELECT6: {
        /* pselect6(nfds, readfds, writefds, exceptfds, timeout, {ss, len}):
         * build a kernel pollfd array from the fd_sets, truly block */
        uint8_t rs[8] = { 0 }, ws[8] = { 0 };
        if (a1 && copy_from_user(p, rs, a1, 8) < 0) { ret = -EFAULT; break; }
        if (a2 && copy_from_user(p, ws, a2, 8) < 0) { ret = -EFAULT; break; }
        struct linux_pollfd *pfds =
            (struct linux_pollfd *)kmalloc(NOFILE * sizeof(struct linux_pollfd));
        if (!pfds) {
            ret = -ENOMEM;
            break;
        }
        int n = 0;
        for (int fd = 0; fd < NOFILE; fd++) {
            int16_t want = 0;
            if (a1 && (rs[fd / 8] & (1U << (fd % 8)))) want |= POLLIN;
            if (a2 && (ws[fd / 8] & (1U << (fd % 8)))) want |= POLLOUT;
            if (want) {
                pfds[n].fd = fd;
                pfds[n].events = want;
                pfds[n].revents = 0;
                n++;
            }
        }
        uint64_t deadline = 0;
        if (a4 != 0) {
            struct linux_timespec ts;
            if (copy_from_user(p, &ts, a4, sizeof(ts)) < 0) {
                kfree(pfds);
                ret = -EFAULT;
                break;
            }
            uint64_t ns = (uint64_t)(ts.tv_sec > 0 ? ts.tv_sec : 0) * 1000000000UL +
                          (uint64_t)(ts.tv_nsec > 0 ? ts.tv_nsec : 0);
            deadline = rel_ns_to_deadline(ns);
        }
        /* a5 points to struct { const sigset_t *ss; size_t ss_len } */
        uint64_t saved_blocked = 0;
        bool swapped = false;
        if (a5 != 0) {
            uint64_t ss_ptr = 0;
            if (copy_from_user(p, &ss_ptr, a5, sizeof(ss_ptr)) < 0) {
                kfree(pfds);
                ret = -EFAULT;
                break;
            }
            if (ss_ptr != 0) {
                uint64_t newmask = 0;
                if (copy_from_user(p, &newmask, ss_ptr, sizeof(newmask)) < 0) {
                    kfree(pfds);
                    ret = -EFAULT;
                    break;
                }
                saved_blocked = p->sig_blocked;
                sig_set_blocked(p, sig_mask_from_linux(newmask), SIG_SETMASK);
                swapped = true;
            }
        }
        if (n > 0) {
            ret = poll_wait(p, (struct pollfd *)pfds, n, deadline);
        } else {
            /* no fds watched: timeout/signal wait only */
            ret = poll_wait(p, (struct pollfd *)pfds, 0, deadline);
        }
        if (swapped) {
            sig_wait_end(p, saved_blocked, ret == -EINTR);
        }
        /* Map ready events back into the fd_sets (a hangup or error makes a
         * fd both readable and writable, as select(2) does) */
        if (ret >= 0 && n > 0) {
            memset(rs, 0, sizeof(rs));
            memset(ws, 0, sizeof(ws));
            for (int i = 0; i < n; i++) {
                if (pfds[i].revents & POLL_SELECT_READ)  rs[pfds[i].fd / 8] |= (uint8_t)(1U << (pfds[i].fd % 8));
                if (pfds[i].revents & POLL_SELECT_WRITE) ws[pfds[i].fd / 8] |= (uint8_t)(1U << (pfds[i].fd % 8));
            }
            if (a1) copy_to_user(p, a1, rs, 8);
            if (a2) copy_to_user(p, a2, ws, 8);
        }
        kfree(pfds);
        break;
    }

    case LNR_FUTEX: {
        /* aarch64 kernel arity: futex(uaddr, op, val, timeout|val2, uaddr2,
         * val3) — real blocking implementation keyed by physical address */
        ret = futex_syscall(p, a0, (uint32_t)a1, (uint32_t)a2, a3, a4,
                            (uint32_t)a5);
        break;
    }

    case LNR_RSEQ:
        ret = -ENOSYS; /* glibc falls back to non-rseq operation */
        break;

    case LNR_MPROTECT:
        ret = vm_mprotect(p, a0, a1, (uint32_t)a2);
        break;

    case LNR_MREMAP:
        ret = vm_mremap(p, a0, a1, a2, (uint32_t)a3, a4);
        break;

    case LNR_MINCORE: {
        uint64_t pages = ALIGN_UP(a1, PAGE_SIZE) / PAGE_SIZE;
        if (pages > 32 * 1024UL) { ret = -ENOMEM; break; }
        uint8_t *kvec = (uint8_t *)kmalloc(pages);
        if (!kvec) { ret = -ENOMEM; break; }
        int64_t rc = vm_mincore(p, a0, a1, kvec);
        if (rc == 0 && copy_to_user(p, a2, kvec, pages) < 0) {
            rc = -EFAULT;
        }
        kfree(kvec);
        ret = rc;
        break;
    }

    case LNR_PRCTL:
        if (a0 == PR_SET_NAME) {
            char name[16];
            memset(name, 0, sizeof(name));
            if (copy_from_user(p, name, a1, sizeof(name)) < 0) {
                ret = -EFAULT;
            } else {
                strncpy(p->name, name, PROC_NAME_MAX - 1);
                p->name[PROC_NAME_MAX - 1] = '\0';
                ret = 0;
            }
        } else if (a0 == PR_GET_NAME) {
            char name[17];
            memset(name, 0, sizeof(name));
            strncpy(name, p->name, 16);
            ret = copy_to_user(p, a1, name, 16) < 0 ? -EFAULT : 0;
        } else {
            ret = 0; /* accepted no-ops (PR_SET_NO_NEW_PRIVS etc.) */
        }
        break;

    case LNR_MADVISE:
        if (a2 == MADV_DONTNEED) {
            ret = vm_madvise_dontneed(p, a0, a1);
        } else {
            ret = 0;
        }
        break;

    case LNR_MSYNC:
        ret = vm_msync(p, a0, a1);
        break;

    case LNR_MLOCK:
    case LNR_MUNLOCK:
        ret = 0; /* no-op */
        break;

    case LNR_SYNC:
        ret = pagecache_flush_all();
        break;

    case LNR_FSYNC:
    case LNR_FDATASYNC: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd) || proc_get_file(p, fd)->type != FT_FILE ||
            !proc_get_file(p, fd)->inode) {
            ret = -EBADF;
            break;
        }
        struct inode *in = proc_get_file(p, fd)->inode;
        if (in->mount) {
            struct pc_key key = { in->mount, in->ino };
            ret = pagecache_sync_key(key);
        } else {
            ret = 0;
        }
        break;
    }

    case LNR_NANOSLEEP:
        ret = do_nanosleep(p, a0, a1);
        break;

    case LNR_TIMER_CREATE:
        /* timer_create(clockid, sigevent *, timer_t *) */
        ret = do_timer_create(p, (int)a0, a1, a2);
        break;

    case LNR_TIMER_SETTIME:
        /* timer_settime(timerid, flags, new, old): after the new value and
         * again every new interval, in nanoseconds, and what was there told
         * back; the value of the clock itself where TIF_ABSTIME is a flag */
        ret = do_timer_settime(p, (int)a0, a1, a2, a3);
        break;

    case LNR_TIMER_GETTIME:
        ret = do_timer_gettime(p, (int)a0, a1);
        break;

    case LNR_TIMER_GETOVERRUN: {
        /* timer_getoverrun(timerid): the expiries that went without a signal */
        int overrun;
        ret = proc_timer_getoverrun(p, (int)a0, &overrun);
        if (ret == 0) {
            ret = overrun;
        }
        break;
    }

    case LNR_TIMER_DELETE:
        ret = proc_timer_delete(p, (int)a0);
        break;

    case LNR_RT_SIGTIMEDWAIT:
        /* rt_sigtimedwait(set, info, timeout, sigsetsize): takes a signal of
         * the set, blocked or not, and says which and what it carries */
        ret = do_rt_sigtimedwait(p, a0, a1, a2, a3);
        break;

    case LNR_RT_SIGQUEUEINFO:
        ret = do_sigqueueinfo(p, (pid_t)a0, -1, (int)a1, a2);
        break;

    case LNR_RT_TGSIGQUEUEINFO:
        ret = do_sigqueueinfo(p, (pid_t)a0, (pid_t)a1, (int)a2, a3);
        break;

    case LNR_GETITIMER:
        /* getitimer(which, curr_value) */
        ret = do_getitimer(p, (int)a0, a1);
        break;

    case LNR_SETITIMER:
        /* setitimer(which, new_value, old_value): the first timer of the
         * process in 10 ms ticks; SIGALRM, SIGVTALRM or SIGPROF when it goes
         * off, and again where an interval is given */
        ret = do_setitimer(p, (int)a0, a1, a2);
        break;

    case LNR_CLOCK_GETTIME:
        ret = do_clock_gettime(p, a0, a1);
        break;

    case LNR_CLOCK_GETRES: {
        struct linux_timespec ts = { .tv_sec = 0, .tv_nsec = 1 };
        ret = a1 ? (copy_to_user(p, a1, &ts, sizeof(ts)) < 0 ? -EFAULT : 0) : 0;
        break;
    }

    case LNR_CLOCK_SETTIME: {
        /* the time of day set, as date -s of busybox and of coreutils sets
         * it: the clock of the day only, and its nanoseconds within a second */
        struct linux_timespec ts;
        if (a0 != 0) {
            ret = -EINVAL;
        } else if (a1 == 0 || copy_from_user(p, &ts, a1, sizeof(ts)) < 0) {
            ret = -EFAULT;
        } else if (ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) {
            ret = -EINVAL;
        } else {
            uint64_t ns = (uint64_t)ts.tv_sec * 1000000000UL + (uint64_t)ts.tv_nsec;
            ret = timer_set_walltime_ns(ns) ? 0 : -EINVAL;
        }
        break;
    }

    case LNR_SETTIMEOFDAY: {
        struct linux_timeval tv;
        if (a0 == 0 || copy_from_user(p, &tv, a0, sizeof(tv)) < 0) {
            ret = -EFAULT;
        } else if (tv.tv_usec < 0 || tv.tv_usec >= 1000000L) {
            ret = -EINVAL;
        } else {
            uint64_t ns = (uint64_t)tv.tv_sec * 1000000000UL + (uint64_t)tv.tv_usec * 1000UL;
            ret = timer_set_walltime_ns(ns) ? 0 : -EINVAL;
        }
        break;
    }

    case LNR_CLOCK_NANOSLEEP:
        ret = do_clock_nanosleep(p, a0, a1, a2, a3);
        break;

    case LNR_GETTIMEOFDAY: {
        struct linux_timespec ts;
        ts_realtime(&ts);
        struct linux_timeval tv;
        tv.tv_sec  = ts.tv_sec;
        tv.tv_usec = ts.tv_nsec / 1000UL;
        ret = a0 ? (copy_to_user(p, a0, &tv, sizeof(tv)) < 0 ? -EFAULT : 0) : 0;
        if (ret == 0 && a1 != 0) {
            struct linux_timespec tz = { 0, 0 };
            copy_to_user(p, a1, &tz, sizeof(tz));
        }
        break;
    }

    case LNR_TIMES: {
        struct linux_tms tms;
        memset(&tms, 0, sizeof(tms));
        tms.tms_utime = (int64_t)p->ticks; /* 100 Hz clock ticks */
        if (a0 && copy_to_user(p, a0, &tms, sizeof(tms)) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = (int64_t)timer_ticks(); /* clock ticks since boot (USER_HZ=100) */
        break;
    }

    case LNR_GETRUSAGE: {
        struct linux_rusage ru;
        memset(&ru, 0, sizeof(ru));
        /* Coarse per-process ticks -> user CPU time (system time not tracked) */
        uint64_t usec = p->ticks * (1000000UL / TIMER_HZ);
        ru.ru_utime.tv_sec  = (int64_t)(usec / 1000000UL);
        ru.ru_utime.tv_usec = (int64_t)(usec % 1000000UL);
        ru.ru_maxrss = 8192; /* KiB, approximation */
        ret = a1 ? (copy_to_user(p, a1, &ru, sizeof(ru)) < 0 ? -EFAULT : 0) : 0;
        break;
    }

    case LNR_SCHED_YIELD:
        proc_yield();
        ret = 0;
        break;

    case LNR_SCHED_SETAFFINITY:
        ret = 0;
        break;

    case LNR_SCHED_GETAFFINITY: {
        uint64_t mask = (1ULL << smp_online_cpus()) - 1UL;
        size_t bytes = a1 < 8 ? (size_t)a1 : 8;
        if (bytes == 0) {
            ret = -EINVAL;
            break;
        }
        if (copy_to_user(p, a2, &mask, bytes) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = (int64_t)bytes;
        break;
    }

    case LNR_GETCPU: {
        if (a0) {
            uint32_t cpu = p->cpu_id;
            if (copy_to_user(p, a0, &cpu, sizeof(cpu)) < 0) { ret = -EFAULT; break; }
        }
        if (a1) {
            uint32_t node = 0;
            copy_to_user(p, a1, &node, sizeof(node));
        }
        ret = 0;
        break;
    }

    case LNR_KILL:
        ret = proc_kill((pid_t)a0, (int)a1);
        break;

    case LNR_TKILL:
        /* tkill(tid, sig) is tgkill(caller's tgid, tid, sig) */
        ret = proc_tgkill(p->tgid, (pid_t)a0, (int)a1);
        break;

    case LNR_TGKILL:
        ret = proc_tgkill((pid_t)a0, (pid_t)a1, (int)a2);
        break;

    case LNR_RT_SIGACTION: {
        int sig = (int)a0;
        if (sig <= 0 || sig >= NSIG || sig == SIGKILL || sig == SIGSTOP) {
            ret = -EINVAL;
            break;
        }
        if (a3 != 8 && a3 != 0) {
            ret = -EINVAL;
            break;
        }
        if (a2 != 0) {
            struct linux_sigaction old_sa;
            old_sa.sa_handler  = p->sighand->sig_handlers[sig];
            old_sa.sa_flags    = p->sighand->sig_act_flags[sig];
            old_sa.sa_restorer = NULL;
            old_sa.sa_mask     = sig_mask_to_linux(p->sighand->sig_sa_mask[sig]);
            if (copy_to_user(p, a2, &old_sa, sizeof(old_sa)) < 0) {
                ret = -EFAULT;
                break;
            }
        }
        if (a1 != 0) {
            struct linux_sigaction new_sa;
            if (copy_from_user(p, &new_sa, a1, sizeof(new_sa)) < 0) {
                ret = -EFAULT;
                break;
            }
            p->sighand->sig_handlers[sig] = new_sa.sa_handler;
            /* Like Linux before arm64 5.10: SA_RESTORER is ignored (and never
             * reported back, so a program restoring a saved action cannot
             * resurrect a stale restorer pointer). */
            p->sighand->sig_act_flags[sig] = new_sa.sa_flags & ~(uint64_t)SA_RESTORER;
            p->sighand->sig_sa_mask[sig]   = sig_mask_from_linux(new_sa.sa_mask);
        }
        ret = 0;
        break;
    }

    case LNR_RT_SIGPROCMASK: {
        if (a3 != 8) {
            ret = -EINVAL;
            break;
        }
        if (a2 != 0) {
            uint64_t old = sig_mask_to_linux(p->sig_blocked);
            if (copy_to_user(p, a2, &old, sizeof(old)) < 0) {
                ret = -EFAULT;
                break;
            }
        }
        if (a1 != 0) {
            uint64_t newmask = 0;
            if (copy_from_user(p, &newmask, a1, sizeof(newmask)) < 0) {
                ret = -EFAULT;
                break;
            }
            if (a0 > SIG_SETMASK) {
                ret = -EINVAL;
                break;
            }
            sig_set_blocked(p, sig_mask_from_linux(newmask), (int)a0);
        }
        ret = 0;
        break;
    }

    case LNR_RT_SIGPENDING: {
        if (a1 != 8) {
            ret = -EINVAL;
            break;
        }
        /* Pending = thread-directed + process-directed (unfiltered) */
        uint64_t mask = sig_mask_to_linux(p->sig_pending | p->leader->sig_pending_grp);
        ret = copy_to_user(p, a0, &mask, sizeof(mask)) < 0 ? -EFAULT : 0;
        break;
    }

    case LNR_RT_SIGSUSPEND: {
        if (a1 != 8) {
            ret = -EINVAL;
            break;
        }
        uint64_t newmask = 0;
        if (copy_from_user(p, &newmask, a0, sizeof(newmask)) < 0) {
            ret = -EFAULT;
            break;
        }
        uint64_t saved = p->sig_blocked;
        sig_set_blocked(p, sig_mask_from_linux(newmask), SIG_SETMASK);
        p->sig_suspend_saved = saved;
        p->sig_in_sigsuspend = true;
        proc_lock_take();
        while (sig_actionable_mask(p) == 0) {
            proc_sleep_registered(p, 0);
        }
        proc_lock_give();
        /* The mask given stays until the signal is taken at the return to
         * EL0: the handler runs under it, and its frame keeps the mask of
         * before for sigreturn, as Linux has it.  Restored here, the signal
         * would be blocked again before anything could take it, and the
         * next sigsuspend would return at once, for ever: dash's wait for a
         * background job did.  POSIX requires sigsuspend to report EINTR */
        ret = -EINTR;
        break;
    }

    case LNR_SIGALTSTACK: {
        if (a0 != 0) {
            struct linux_sigaltstack ss;
            if (copy_from_user(p, &ss, a0, sizeof(ss)) < 0) {
                ret = -EFAULT;
                break;
            }
            if (ss.ss_flags != 0 && ss.ss_flags != 2 /* SS_DISABLE */) {
                ret = -EINVAL;
                break;
            }
            p->sig_alt_sp    = ss.ss_flags == 2 ? 0 : ss.ss_sp;
            p->sig_alt_size  = ss.ss_flags == 2 ? 0 : ss.ss_size;
            p->sig_alt_flags = ss.ss_flags == 2 ? 2 : 0;
        }
        if (a1 != 0) {
            struct linux_sigaltstack out;
            out.ss_sp    = p->sig_alt_sp;
            out.ss_flags = p->sig_alt_flags;
            out.ss_size  = p->sig_alt_size;
            if (copy_to_user(p, a1, &out, sizeof(out)) < 0) {
                ret = -EFAULT;
                break;
            }
        }
        ret = 0;
        break;
    }

    case SYS_SIGRETURN:
    case LNR_RT_SIGRETURN:
        proc_sigreturn(tf);
        return;

    case LNR_SETPGID:
        ret = sys_setpgid_impl(p, (pid_t)a0, (pid_t)a1);
        break;

    case LNR_GETPGID:
        ret = sys_getpgid_impl(p, (pid_t)a0);
        break;

    case LNR_GETSID:
        ret = sys_getsid_impl(p, (pid_t)a0);
        break;

    case LNR_SETSID:
        ret = sys_setsid_impl(p);
        break;

    case LNR_GETPID:
        ret = p->tgid;
        break;

    case LNR_GETTID:
        ret = p->pid;
        break;

    case LNR_GETPPID:
        ret = p->ppid;
        break;

    case LNR_GETUID:
        ret = (int64_t)p->uid;
        break;
    case LNR_GETEUID:
        ret = (int64_t)p->euid;
        break;
    case LNR_GETGID:
        ret = (int64_t)p->gid;
        break;
    case LNR_GETEGID:
        ret = (int64_t)p->egid;
        break;

    case LNR_SETUID:
        ret = proc_setuid(p, (uint32_t)a0);
        break;
    case LNR_SETGID:
        ret = proc_setgid(p, (uint32_t)a0);
        break;
    case LNR_SETREUID:
        ret = proc_setreuid(p, (uint32_t)a0, (uint32_t)a1);
        break;
    case LNR_SETREGID:
        ret = proc_setregid(p, (uint32_t)a0, (uint32_t)a1);
        break;
    case LNR_SETRESUID:
        ret = proc_setresuid(p, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2);
        break;
    case LNR_SETRESGID:
        ret = proc_setresgid(p, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2);
        break;
    case LNR_GETRESUID:
    case LNR_GETRESGID: {
        struct proc_ids ids;
        proc_get_ids(p, num == LNR_GETRESUID, &ids);
        uint32_t vec[3] = { ids.real, ids.effective, ids.saved };
        uint64_t where[3] = { a0, a1, a2 };
        ret = 0;
        for (int i = 0; i < 3 && ret == 0; i++) {
            ret = copy_to_user(p, where[i], &vec[i], sizeof(vec[i])) < 0 ? -EFAULT : 0;
        }
        break;
    }
    case LNR_SETFSUID:
        ret = (int64_t)proc_setfsuid(p, (uint32_t)a0);
        break;
    case LNR_SETFSGID:
        ret = (int64_t)proc_setfsgid(p, (uint32_t)a0);
        break;
    case LNR_GETGROUPS: {
        /* no thread is in any group beside its own: there is none to tell */
        if ((int)a0 < 0) {
            ret = -EINVAL;
            break;
        }
        ret = 0;
        break;
    }
    case LNR_SETGROUPS:
        ret = proc_is_root(p) ? ((int)a0 == 0 ? 0 : -EINVAL) : -EPERM;
        break;

    case LNR_UMASK: {
        uint32_t old = proc_get_umask(p);
        proc_set_umask(p, (uint32_t)(a0 & 0777));
        ret = (int64_t)old;
        break;
    }

    case LNR_UNAME: {
        struct linux_utsname u;
        memset(&u, 0, sizeof(u));
        strcpy(u.sysname,    "Malix");
        strcpy(u.nodename,   "malix");
        /* Report >= 6.1.0 release so modern glibc DL_SYSDEP_OSCHECK passes */
        strcpy(u.release,    "6.1.0-malix");
        strcpy(u.version,    "#1 Malix Linux-ABI AArch64");
        strcpy(u.machine,    "aarch64");
        strcpy(u.domainname, "(none)");
        ret = copy_to_user(p, a0, &u, sizeof(u)) < 0 ? -EFAULT : 0;
        break;
    }

    case LNR_SYSINFO: {
        struct linux_sysinfo si;
        memset(&si, 0, sizeof(si));
        si.uptime   = (int64_t)(timer_uptime_ms() / 1000UL);
        si.totalram = mm_total_pages() * PAGE_SIZE;
        si.freeram  = mm_free_pages() * PAGE_SIZE;
        si.procs    = 4;
        si.mem_unit = 1;
        ret = copy_to_user(p, a0, &si, sizeof(si)) < 0 ? -EFAULT : 0;
        break;
    }

    case LNR_BRK:
        ret = sys_brk_impl(p, a0);
        break;

    case LNR_MUNMAP:
        ret = sys_munmap_impl(p, a0, a1);
        break;

    case LNR_MMAP:
        /* mmap(addr, len, prot, flags, fd, offset): lazily-populated mapping,
         * file pages come from the page cache on demand */
        ret = sys_mmap_impl(p, a0, a1, (uint32_t)a2, (uint32_t)a3,
                            (int)(int64_t)a4, a5);
        break;

    case LNR_CLONE: {
        /* clone(flags, newsp, parent_tid, tls, child_tid) on aarch64:
         * fork()/vfork()/posix_spawn and pthread_create */
        uint64_t flags = a0;
        static const uint64_t UNSUPPORTED =
            CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER |
            CLONE_NEWPID | CLONE_NEWNET | CLONE_PARENT | CLONE_PIDFD |
            0x2000UL /* CLONE_PTRACE */ | 0x00800000UL /* CLONE_UNTRACED */;
        if (flags & UNSUPPORTED) {
            ret = -EINVAL;
            break;
        }
        if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND)) {
            ret = -EINVAL;
            break;
        }
        if ((flags & CLONE_SIGHAND) && !(flags & CLONE_VM)) {
            ret = -EINVAL;
            break;
        }
        if ((flags & CLONE_THREAD) && (flags & CLONE_SIGNAL_MASK) != 0) {
            ret = -EINVAL; /* threads must not signal the group on exit */
            break;
        }
        ret = proc_clone(tf, flags, a1, a2, a3, a4);
        break;
    }

    case LNR_CLONE3:
        ret = -ENOSYS; /* glibc falls back to clone(2) */
        break;

    case LNR_EXECVE: {
        int64_t rc = elf_execve_user(p, a0, a1, a2);
        if (rc == 0) {
            return;
        }
        ret = rc;
        break;
    }

    case LNR_WAIT4: {
        int status = 0;
        pid_t r = proc_waitpid((pid_t)a0, &status, (int)a2);
        if (r > 0 && a1 != 0) {
            /* The kernel tells an exit's code in bits 15..8 and a death's
             * signal in bits 6..0, as Linux does; its word for a stop is
             * 0x7f00 | signal, which Linux writes as signal << 8 | 0x7f;
             * a continuation is 0xffff in both. */
            int wstatus;
            if ((status & 0xFF00) == 0x7F00 && (status & 0x7F) != 0) {
                wstatus = ((status & 0x7F) << 8) | 0x7F;
            } else {
                wstatus = status;
            }
            if (copy_to_user(p, a1, &wstatus, sizeof(wstatus)) < 0) {
                ret = -EFAULT;
                break;
            }
        }
        if (r > 0 && a3 != 0) {
            struct linux_rusage ru;
            memset(&ru, 0, sizeof(ru));
            copy_to_user(p, a3, &ru, sizeof(ru));
        }
        ret = r;
        break;
    }

    case LNR_PRLIMIT64: {
        if (a2 != 0) {
            /* New limits accepted; the effective policy is fixed below */
        }
        if (a3 != 0) {
            struct linux_rlimit64 rl;
            if (a1 == RLIMIT_STACK) {
                rl.rlim_cur = RLIMIT_STACK_BYTES;
                rl.rlim_max = RLIM64_INFINITY;
            } else if (a1 == RLIMIT_NOFILE) {
                rl.rlim_cur = NOFILE;
                rl.rlim_max = NOFILE;
            } else {
                rl.rlim_cur = RLIM64_INFINITY;
                rl.rlim_max = RLIM64_INFINITY;
            }
            if (copy_to_user(p, a3, &rl, sizeof(rl)) < 0) {
                ret = -EFAULT;
                break;
            }
        }
        ret = 0;
        break;
    }

    case LNR_GETRANDOM: {
        size_t len = (size_t)a1;
        if (len > 256) len = 256;
        uint8_t rbuf[256];
        rand_bytes(rbuf, len);
        ret = copy_to_user(p, a0, rbuf, len) < 0 ? -EFAULT : (int64_t)len;
        break;
    }

    case LNR_EVENTFD2:
        ret = -ENOSYS; /* optional; not used by bash/dash */
        break;

    case LNR_FLOCK: {
        /* A lock on the whole file, the open file description's: shared or
         * exclusive, let go by LOCK_UN or when the description is */
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
            ret = -EBADF;
            break;
        }
        ret = fs_flock(p, proc_get_file(p, fd), (int)a1);
        break;
    }

    case LNR_SOCKET: {
        int domain = (int)a0;
        if (domain == 2 /* AF_INET */ || domain == 16 /* AF_NETLINK */) {
            /* SOCK_CLOEXEC (0x80000) / SOCK_NONBLOCK (0x800) travel in the
             * type argument's high bits (Linux); the kind is the low nibble */
            ret = sock_create_and_install(p, domain, (int)(a1 & 0xFU), (int)a2,
                                          (uint32_t)(a1 & (0x800U | 0x80000U)));
        } else if (domain == 1 /* AF_UNIX */ || domain == 10 /* AF_INET6: no */) {
            if (domain == 10) {
                ret = -EAFNOSUPPORT;
                break;
            }
            /* AF_UNIX: an unconnected stream end; bind/connect give it a
             * name (sock_bind_unix / sock_connect_unix, shared with the
             * Malix ABI's bind_path/connect_path) */
            struct socket *s = sock_create(-1 /* unix */, (int)a1 & 0xFF, 0);
            if (!s) {
                ret = -ENOMEM;
                break;
            }
            struct file *f = fs_file_from_socket(s);
            if (!f) {
                sock_close(s);
                ret = -EMFILE;
                break;
            }
            int fd = proc_alloc_fd(f);
            if (fd < 0) {
                fs_close(f);
                ret = fd;
                break;
            }
            ret = fd;
        } else {
            /* Other families are not provided; fail fast so bash's socket
             * probes never block */
            ret = -EAFNOSUPPORT;
        }
        break;
    }

    case LNR_SOCKETPAIR: {
        /* socketpair(domain, type, proto, fds[2]): AF_UNIX, SOCK_STREAM */
        int domain = (int)a0;
        int type = (int)a1 & 0xFF;
        if (domain != 1 || type != SOCK_STREAM) {
            ret = -EOPNOTSUPP;
            break;
        }
        struct socket *sa = NULL;
        struct socket *sb = NULL;
        int rc = sock_pair_create(&sa, &sb);
        if (rc < 0) {
            ret = rc;
            break;
        }
        struct file *fa = fs_file_from_socket(sa);
        struct file *fb = fs_file_from_socket(sb);
        if (!fa || !fb) {
            if (fa) fs_close(fa);
            if (fb) fs_close(fb);
            ret = -EMFILE;
            break;
        }
        int fds[2];
        fds[0] = proc_alloc_fd(fa);
        fds[1] = proc_alloc_fd(fb);
        if (fds[0] < 0 || fds[1] < 0) {
            if (fds[0] >= 0) proc_close_fd(p, fds[0]);
            fs_close(fb);
            fs_close(fa);
            ret = -EMFILE;
            break;
        }
        if (copy_to_user(p, a3, fds, sizeof(fds)) < 0) {
            proc_close_fd(p, fds[0]);
            proc_close_fd(p, fds[1]);
            ret = -EFAULT;
            break;
        }
        ret = 0;
        break;
    }

    case LNR_EPOLL_CREATE1: {
        if ((a0 & ~0x80000U) != 0) {
            ret = -EINVAL;
            break;
        }
        struct linux_epoll *ep = epoll_create_obj();
        if (!ep) {
            ret = -ENOMEM;
            break;
        }
        struct file *f = fs_file_alloc_epoll(ep);
        if (!f) {
            kfree(ep);
            ret = -EMFILE;
            break;
        }
        int fd = proc_alloc_fd(f);
        if (fd < 0) {
            fs_close(f);
            ret = fd;
            break;
        }
        if (a0 & 0x80000U) { /* EPOLL_CLOEXEC */
            p->fdtab->fd_cloexec |= (1ULL << fd);
        }
        ret = fd;
        break;
    }

    case LNR_EPOLL_CTL: {
        int epfd = (int)a0;
        struct file *f = proc_get_file(p, epfd);
        if (!f || f->type != FT_EPOLL || !f->epoll) {
            ret = -EBADF;
            break;
        }
        struct linux_epoll *ep = f->epoll;
        int op = (int)a1;
        int fd = (int)a2;
        uint32_t req_events = 0;
        uint64_t data = 0;
        if (op != EPOLL_CTL_DEL) {
            struct linux_epoll_event ev;
            if (copy_from_user(p, &ev, a3, sizeof(ev)) < 0) {
                ret = -EFAULT;
                break;
            }
            if (ev.events & ~(0xD000001FU)) {
                /* unknown event bits */
                ret = -EINVAL;
                break;
            }
            req_events = ev.events;
            data = ev.data;
        }
        spin_lock(&ep->lock);
        int idx = -1;
        for (int i = 0; i < ep->nitems; i++) {
            if (ep->items[i].fd == fd) {
                idx = i;
                break;
            }
        }
        int rc = 0;
        if (op == EPOLL_CTL_ADD) {
            if (idx >= 0) {
                rc = -EEXIST;
            } else if (ep->nitems >= LINUX_EP_MAX_ITEMS) {
                rc = -ENOMEM;
            } else {
                ep->items[ep->nitems].fd = fd;
                ep->items[ep->nitems].events = req_events;
                ep->items[ep->nitems].data = data;
                ep->nitems++;
            }
        } else if (op == EPOLL_CTL_MOD) {
            if (idx < 0) {
                rc = -ENOENT;
            } else {
                ep->items[idx].events = req_events;
                ep->items[idx].data = data;
            }
        } else if (op == EPOLL_CTL_DEL) {
            if (idx < 0) {
                rc = -ENOENT;
            } else {
                ep->items[idx] = ep->items[ep->nitems - 1];
                ep->nitems--;
            }
        } else {
            rc = -EINVAL;
        }
        spin_unlock(&ep->lock);
        ret = rc;
        break;
    }

    case LNR_EPOLL_PWAIT: {
        /* epoll_pwait(epfd, events, maxevents, timeout_ms, sigmask, size) */
        int ms = (int)(int32_t)a3;
        uint64_t deadline;
        if (ms < 0) {
            deadline = UINT64_MAX;
        } else {
            deadline = rel_ns_to_deadline((uint64_t)ms * 1000000UL);
        }
        ret = do_epoll_pwait(p, (int)a0, a1, (int)a2, deadline, a4, false);
        break;
    }

    case LNR_EPOLL_PWAIT2: {
        /* epoll_pwait2(epfd, events, maxevents, timespec, sigmask, size) */
        uint64_t deadline = UINT64_MAX;
        if (a3 != 0) {
            struct linux_timespec ts;
            if (copy_from_user(p, &ts, a3, sizeof(ts)) < 0) {
                ret = -EFAULT;
                break;
            }
            uint64_t ns = (uint64_t)(ts.tv_sec > 0 ? ts.tv_sec : 0) * 1000000000UL +
                          (uint64_t)(ts.tv_nsec > 0 ? ts.tv_nsec : 0);
            deadline = rel_ns_to_deadline(ns);
        }
        ret = do_epoll_pwait(p, (int)a0, a1, (int)a2, deadline, a4, false);
        break;
    }

    case LNR_BIND: {
        struct file *f = sock_file_of(p, (int)a0);
        if (!f) { ret = -ENOTSOCK; break; }
        if (sock_get_type(f->sock) == SOCK_UNIX) {
            /* sockaddr_un { family, sun_path[108] }: a name for the socket
             * table (same path sock_bind_unix serves to the Malix ABI) */
            struct linux_sockaddr_un sun;
            if (a2 < 2) { ret = -EINVAL; break; }
            memset(&sun, 0, sizeof(sun));
            uint32_t salen = a2 < sizeof(sun) ? (uint32_t)a2 : (uint32_t)sizeof(sun);
            if (copy_from_user(p, &sun, a1, salen) < 0) { ret = -EFAULT; break; }
            if (sun.sun_family != AF_UNIX) { ret = -EAFNOSUPPORT; break; }
            sun.sun_path[UNIX_PATH_MAX - 1] = '\0';
            ret = sock_bind_unix(f->sock, sun.sun_path);
            break;
        }
        if (sock_get_type(f->sock) == 4 /* SOCK_NETLINK */) {
            /* sockaddr_nl { family, pad, pid, groups }: 12 bytes */
            uint8_t nl[12];
            if (a2 < sizeof(nl)) { ret = -EINVAL; break; }
            if (copy_from_user(p, nl, a1, sizeof(nl)) < 0) { ret = -EFAULT; break; }
            uint32_t pid = (uint32_t)nl[4] | ((uint32_t)nl[5] << 8) |
                           ((uint32_t)nl[6] << 16) | ((uint32_t)nl[7] << 24);
            ret = sock_netlink_bind(f->sock, pid, (uint32_t)p->pid);
            break;
        }
        /* sockaddr_in { family, port(be16), ip(be32) } */
        uint8_t sa[8];
        if (copy_from_user(p, sa, a1, sizeof(sa)) < 0) { ret = -EFAULT; break; }
        uint16_t port = (uint16_t)(((uint16_t)sa[2] << 8) | sa[3]);
        uint32_t ip = ((uint32_t)sa[4] << 24) | ((uint32_t)sa[5] << 16) |
                      ((uint32_t)sa[6] << 8) | sa[7];
        ret = sock_bind(f->sock, ip, port);
        break;
    }

    case LNR_LISTEN: {
        struct file *f = sock_file_of(p, (int)a0);
        if (!f) { ret = -ENOTSOCK; break; }
        ret = sock_listen(f->sock, (int)a1);
        break;
    }

    case LNR_ACCEPT:
        ret = do_accept(p, (int)a0, a1, a2, 0);
        break;

    case LNR_ACCEPT4:
        ret = do_accept(p, (int)a0, a1, a2, (uint32_t)a3);
        break;

    case LNR_SENDTO:
    case LNR_SENDMSG:
    case LNR_SENDMMSG: {
        int fd = (int)a0;
        if (!sock_file_of(p, fd)) { ret = -ENOTSOCK; break; }
        if (num == LNR_SENDMMSG) {
            /* sendmmsg(fd, struct mmsghdr[], vlen, flags): several sendmsg()
             * calls; returns how many went out.  (glibc's resolver uses it
             * even for a single query.)  struct mmsghdr = msghdr + len. */
            uint32_t vlen = (uint32_t)a2;
            if (vlen == 0 || vlen > 64) { ret = -EINVAL; break; }
            uint32_t sent = 0;
            while (sent < vlen) {
                struct linux_msghdr mh;
                uint64_t hdr_va = a1 + (uint64_t)sent * (sizeof(mh) + 8U);
                if (copy_from_user(p, &mh, hdr_va, sizeof(mh)) < 0) {
                    ret = sent > 0 ? (int64_t)sent : -EFAULT;
                    break;
                }
                if (mh.msg_controllen != 0) {
                    ret = sent > 0 ? (int64_t)sent : -EOPNOTSUPP;
                    break;
                }
                int64_t n = do_sendmsg(p, fd, (uint64_t)mh.msg_iov, (int)mh.msg_iovlen,
                                     sock_get_type(sock_file_of(p, fd)->sock) == SOCK_DGRAM,
                                     (uint64_t)mh.msg_name, mh.msg_namelen);
                if (n < 0) {
                    ret = sent > 0 ? (int64_t)sent : n;
                    break;
                }
                uint32_t len32 = (uint32_t)n;
                copy_to_user(p, hdr_va + sizeof(mh), &len32, sizeof(len32));
                sent++;
            }
            if (sent == vlen) {
                ret = (int64_t)sent;
            }
            break;
        }
        if (num == LNR_SENDMSG) {
            struct linux_msghdr mh;
            if (copy_from_user(p, &mh, a1, sizeof(mh)) < 0) { ret = -EFAULT; break; }
            if (mh.msg_controllen != 0) { ret = -EOPNOTSUPP; break; }
            ret = do_sendmsg(p, fd, (uint64_t)mh.msg_iov, (int)mh.msg_iovlen,
                             sock_get_type(sock_file_of(p, fd)->sock) == SOCK_DGRAM,
                             (uint64_t)mh.msg_name, mh.msg_namelen);
        } else {
            /* sendto(fd, buf, len, flags, addr, addrlen) */
            ret = do_sendto(p, fd, a1, (size_t)a2, a4, a5);
        }
        break;
    }

    case LNR_RECVFROM:
    case LNR_RECVMSG: {
        int fd = (int)a0;
        if (!sock_file_of(p, fd)) { ret = -ENOTSOCK; break; }
        if (num == LNR_RECVMSG) {
            struct linux_msghdr mh;
            if (copy_from_user(p, &mh, a1, sizeof(mh)) < 0) { ret = -EFAULT; break; }
            ret = do_recvmsg(p, fd, (uint64_t)mh.msg_iov, (int)mh.msg_iovlen,
                             (uint64_t)mh.msg_name, mh.msg_name ? &mh.msg_namelen : NULL);
            if (ret >= 0 && mh.msg_name != 0) {
                uint32_t got = mh.msg_namelen;
                copy_to_user(p, a1 + __builtin_offsetof(struct linux_msghdr, msg_namelen),
                             &got, sizeof(got));
            }
        } else if (a4 != 0) {
            /* recvfrom(fd, buf, len, flags, addr, addrlen *): the room
             * for the address goes in, its length comes out */
            uint32_t ip = 0;
            uint16_t port = 0;
            ret = sys_recvfrom(p, fd, a1, (size_t)a2, &ip, &port);
            if (ret >= 0) {
                /* A stream has no sender for each read: it is the peer's */
                if (sock_get_type(sock_file_of(p, fd)->sock) != SOCK_DGRAM) {
                    sock_get_peer(sock_file_of(p, fd)->sock, &ip, &port);
                }
                int64_t put = put_sockaddr_at(p, a4, a5, ip, port);
                if (put < 0) {
                    ret = put; /* the count of the datagram stands otherwise */
                }
            }
        } else {
            ret = sys_recvfrom(p, fd, a1, (size_t)a2, NULL, NULL);
        }
        break;
    }

    case LNR_SETSOCKOPT:
        ret = do_setsockopt(p, (int)a0, (int)a1, (int)a2);
        break;

    case LNR_GETSOCKOPT:
        ret = do_getsockopt(p, (int)a0, (int)a1, (int)a2, a3, a4);
        break;

    case LNR_GETSOCKNAME: {
        struct file *f = sock_file_of(p, (int)a0);
        if (!f) { ret = -ENOTSOCK; break; }
        if (sock_get_type(f->sock) == 4 /* SOCK_NETLINK */) {
            uint8_t nl[12];
            memset(nl, 0, sizeof(nl));
            nl[0] = 16; /* AF_NETLINK */
            uint32_t pid = sock_netlink_pid(f->sock);
            nl[4] = (uint8_t)pid; nl[5] = (uint8_t)(pid >> 8);
            nl[6] = (uint8_t)(pid >> 16); nl[7] = (uint8_t)(pid >> 24);
            ret = copy_to_user(p, a1, nl, sizeof(nl)) < 0 ? -EFAULT : 0;
            if (ret == 0 && a2) {
                uint32_t sl = sizeof(nl);
                copy_to_user(p, a2, &sl, sizeof(sl));
            }
            break;
        }
        uint32_t lip = 0;
        uint16_t lport = 0;
        sock_get_local(f->sock, &lip, &lport);
        ret = put_sockaddr_at(p, a1, a2, lip, lport);
        break;
    }

    case LNR_SHUTDOWN: {
        struct file *f = sock_file_of(p, (int)a0);
        if (!f) { ret = -ENOTSOCK; break; }
        ret = sock_shutdown(f->sock, (int)a1);
        break;
    }

    case LNR_CONNECT: {
        struct file *f = sock_file_of(p, (int)a0);
        if (!f) { ret = -ENOTSOCK; break; }
        if (a2 < 2) { ret = -EINVAL; break; }
        uint16_t family = 0;
        if (copy_from_user(p, &family, a1, sizeof(family)) < 0) { ret = -EFAULT; break; }
        if (family == AF_UNIX) {
            /* sockaddr_un { family, sun_path[108] }: a name in the socket
             * table; needs no network link */
            struct linux_sockaddr_un sun;
            memset(&sun, 0, sizeof(sun));
            uint32_t salen = a2 < sizeof(sun) ? (uint32_t)a2 : (uint32_t)sizeof(sun);
            if (copy_from_user(p, &sun, a1, salen) < 0) { ret = -EFAULT; break; }
            sun.sun_path[UNIX_PATH_MAX - 1] = '\0';
            ret = sock_connect_unix(f->sock, sun.sun_path);
            break;
        }
        if (!net_has_link()) {
            ret = -ENETUNREACH; /* fail fast: bash probes sockets at startup */
            break;
        }
        /* connect(fd, const struct sockaddr *, socklen_t): the Malix-ABI
         * syscall takes (ip, port) instead, which is what this case used to
         * forward -- the pointer as an address, the length as a port */
        if (a2 < 8) { ret = -EINVAL; break; }
        uint8_t sa[8]; /* sockaddr_in { family, port(be16), ip(be32) } */
        if (copy_from_user(p, sa, a1, sizeof(sa)) < 0) { ret = -EFAULT; break; }
        if (family != 2) { ret = -EAFNOSUPPORT; break; }
        uint16_t port = (uint16_t)(((uint16_t)sa[2] << 8) | sa[3]);
        uint32_t ip = ((uint32_t)sa[4] << 24) | ((uint32_t)sa[5] << 16) |
                      ((uint32_t)sa[6] << 8) | sa[7];
        ret = sock_connect(f->sock, ip, port);
        break;
    }

    case LNR_GETPEERNAME: {
        struct file *f = sock_file_of(p, (int)a0);
        if (!f) { ret = -ENOTSOCK; break; }
        uint32_t ip = 0;
        uint16_t port = 0;
        ret = sock_get_peer(f->sock, &ip, &port);
        if (ret == 0) {
            ret = put_sockaddr_at(p, a1, a2, ip, port);
        }
        break;
    }

    case LNR_REBOOT:
        /* Flush dirty page-cache pages before PSCI (crash consistency) */
        pagecache_flush_all();
        fs_let_go_of_detached();
        if (a0 == 0x4321fedcUL) { /* LINUX_REBOOT_CMD_POWER_OFF */
            psci_poweroff();
        } else if (a0 == 0x01234567UL) { /* LINUX_REBOOT_CMD_RESTART */
            psci_reboot_or_ask_host();
        }
        ret = -EINVAL;
        break;

    default:
        kprintf("[linux-abi] unhandled syscall %lu (pid=%d, %s)\n", num, p->pid, p->name);
        ret = -ENOSYS;
        break;
    }

    tf->x[0] = (uint64_t)ret;
}
