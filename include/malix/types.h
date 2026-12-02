#ifndef MALIX_TYPES_H
#define MALIX_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int64_t  ssize_t;
typedef int64_t  off_t;
typedef int32_t  pid_t;
typedef uint32_t mode_t;

/* File open flags */
#define O_RDONLY   0x0000
#define O_WRONLY   0x0001
#define O_RDWR     0x0002
#define O_ACCMODE  0x0003
#define O_CREAT    0x0040
#define O_TRUNC    0x0200
#define O_APPEND   0x0400

/* File types */
#define FT_NONE    0
#define FT_FILE    1
#define FT_DIR     2
#define FT_DEV     3
#define FT_PIPE    4
#define FT_SOCK    5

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

/* waitpid options */
#define WNOHANG       1

/* POSIX signals */
#define SIGINT        2
#define SIGKILL       9
#define SIGSEGV       11
#define SIGPIPE       13
#define SIGTERM       15
#define SIGCHLD       17
#define NSIG          32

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
#define EEXIST     17
#define ENOTDIR    20
#define EISDIR     21
#define EINVAL     22
#define EMFILE     24
#define ENOSPC     28
#define EPIPE      32
#define ENOTEMPTY  39
#define ENOSYS     38

/* Limits */
#define PATH_MAX   256
#define NAME_MAX   64

#endif /* MALIX_TYPES_H */
