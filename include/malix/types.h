#ifndef MALIX_TYPES_H
#define MALIX_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int64_t  ssize_t;
typedef int64_t  off_t;
typedef int32_t  pid_t;
typedef uint32_t mode_t;

/* File open flags (Linux AArch64-compatible values, measured from glibc 2.41:
 * O_CREAT 0x40 O_EXCL 0x80 O_NOCTTY 0x100 O_TRUNC 0x200 O_APPEND 0x400
 * O_NONBLOCK 0x800 O_DIRECTORY 0x4000 O_NOFOLLOW 0x8000 O_CLOEXEC 0x80000) */
#define O_RDONLY     0x0000
#define O_WRONLY     0x0001
#define O_RDWR       0x0002
#define O_ACCMODE    0x0003
#define O_CREAT      0x0040
#define O_EXCL       0x0080
#define O_NOCTTY     0x0100
#define O_TRUNC      0x0200
#define O_APPEND     0x0400
#define O_NONBLOCK   0x0800
#define O_DIRECTORY  0x4000
#define O_NOFOLLOW   0x8000
#define O_CLOEXEC    0x80000

#define FD_CLOEXEC   1

/* fcntl() commands (the Linux values) */
#define F_DUPFD     0
#define F_GETFD     1
#define F_SETFD     2
#define F_GETFL     3
#define F_SETFL     4

/* File types */
#define FT_NONE    0
#define FT_FILE    1
#define FT_DIR     2
#define FT_DEV     3
#define FT_PIPE    4
#define FT_SOCK    5
#define FT_LNK     6
#define FT_EPOLL   7   /* epoll interest-list pseudo-file */
#define FT_TTY     8   /* tty (console, pty master, pty slave) */
#define FT_FIFO    9   /* named pipe: an inode of a filesystem, opened as a pipe */

/* Reboot commands */
#define MALIX_REBOOT_POWEROFF 1
#define MALIX_REBOOT_RESTART  2

/* Memory protection flags (mmap) */
#define PROT_NONE     0x0
#define PROT_READ     0x1
#define PROT_WRITE    0x2
#define PROT_EXEC     0x4

/* Memory mapping flags (mmap) */
#define MAP_SHARED    0x01
#define MAP_PRIVATE   0x02
#define MAP_FIXED     0x10
#define MAP_ANONYMOUS 0x20
#define MAP_ANON      MAP_ANONYMOUS
#define MAP_FAILED    ((void *)-1)

/* waitpid options (values match Linux) */
#define WNOHANG       1
#define WUNTRACED     2
#define WCONTINUED    8

/* waitpid status encoding (Malix ABI, Linux-compatible where possible):
 *   exited:            raw exit code 0..127
 *   killed by signal:  128 + sig
 *   stopped:           0x7F00 | sig  (Malix layout; the Linux ABI layer
 *                                   re-encodes it as sig << 8 | 0x7F)
 *   continued:         0xFFFF        -> WIFCONTINUED (Linux encoding)
 * The kernel tells the code itself, where Linux moves it up a byte: so
 * a status below 128 is an exit, and its code is the whole of it */
#define WIFEXITED(st)   ((st) >= 0 && (st) < 128)
#define WEXITSTATUS(st) (st)
#define WIFSIGNALED(st) ((st) >= 128 && (st) < 160)
#define WTERMSIG(st)    ((st) - 128)
#define WIFSTOPPED(st)  (((st) & 0xFF00) == 0x7F00)
#define WSTOPSIG(st)    ((st) & 0x7F)
#define WIFCONTINUED(st) ((st) == 0xFFFF)

/* POSIX signals */
#define SIGHUP        1
#define SIGINT        2
#define SIGQUIT       3
#define SIGBUS        7
#define SIGKILL       9
#define SIGSEGV       11
#define SIGPIPE       13
#define SIGALRM       14
#define SIGTERM       15
#define SIGCONT       18
#define SIGSTOP       19
#define SIGTSTP       20
#define SIGTTIN       21
#define SIGTTOU       22
#define SIGCHLD       17
#define SIGVTALRM     26
#define SIGPROF       27
#define NSIG          64  /* room for Linux SIGRTMIN..SIGRTMAX (34..64) */

typedef void (*sighandler_t)(int);
#define SIG_DFL       ((sighandler_t)0)
#define SIG_IGN       ((sighandler_t)1)

/* Standard POSIX-style negative errno values */
#define EPERM      1
#define ENOENT     2
#define ESRCH      3
#define EINTR      4
#define EIO        5
#define ENOEXEC    8
#define EBADF      9
#define ECHILD     10
#define EAGAIN     11
#define ENOMEM     12
#define EFAULT     14
#define EBUSY      16
#define EEXIST     17
#define EXDEV      18
#define ENOTDIR    20
#define EISDIR     21
#define EINVAL     22
#define EMFILE     24
#define ENOSPC     28
#define EROFS      30
#define EMLINK     31
#define EPIPE      32
#define ENOTEMPTY  39
#define ENOSYS     38
#define ENODEV     19
#define ENOTTY     25
#define ENXIO      6
#define EACCES     13
#define E2BIG      7
#define ENAMETOOLONG 36
#define ELOOP      40
#define ENOTSOCK   88
#define ENOTCONN   107
#define EISCONN    106
#define EADDRINUSE 98
#define EAFNOSUPPORT 47
#define ENETUNREACH 101
#define ECONNREFUSED 111
#define EPROTONOSUPPORT 93
#define ESOCKTNOSUPPORT 94
#define EPFNOSUPPORT 96
#define EOPNOTSUPP 95
#define EDESTADDRREQ   89
#define EMSGSIZE       90
#define ETIMEDOUT      110

/* msync flags */
#define MS_SYNC      0x04
#define MS_ASYNC     0x01
#define MS_INVALIDATE 0x02

/* madvise advice */
#define MADV_NORMAL     0
#define MADV_RANDOM     1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED   3
#define MADV_DONTNEED   4

/* Limits */
#define PATH_MAX   256
#define NAME_MAX   64

#endif /* MALIX_TYPES_H */
