#include "linux_abi.h"
#include "arch.h"
#include "elf.h"
#include "fs.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "mmu.h"
#include "pagecache.h"
#include "proc.h"
#include "psci.h"
#include "syscall.h"
#include "timer.h"
#include "vm.h"

/* Linux AArch64 (asm-generic/unistd.h) syscall numbers */
#define LNR_GETCWD          17
#define LNR_DUP             23
#define LNR_DUP3            24
#define LNR_FCNTL           25
#define LNR_IOCTL           29
#define LNR_MKDIRAT         34
#define LNR_UNLINKAT        35
#define LNR_FACCESSAT       48
#define LNR_CHDIR           49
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
#define LNR_READLINKAT      78
#define LNR_NEWFSTATAT      79
#define LNR_FSTAT           80
#define LNR_EXIT            93
#define LNR_EXIT_GROUP      94
#define LNR_SET_TID_ADDRESS 96
#define LNR_FUTEX           98
#define LNR_SET_ROBUST_LIST 99
#define LNR_NANOSLEEP       101
#define LNR_CLOCK_GETTIME   113
#define LNR_CLOCK_GETRES    114
#define LNR_SCHED_YIELD     124
#define LNR_KILL            129
#define LNR_TKILL           130
#define LNR_TGKILL          131
#define LNR_RT_SIGACTION    134
#define LNR_RT_SIGPROCMASK  135
#define LNR_RT_SIGRETURN    139
#define LNR_FSYNC           82
#define LNR_SETPGID         154
#define LNR_GETPGID         155
#define LNR_GETSID          156
#define LNR_SETSID          157
#define LNR_REBOOT          142
#define LNR_UNAME           160
#define LNR_UMASK           166
#define LNR_PRCTL           167
#define LNR_GETTIMEOFDAY    169
#define LNR_GETPID          172
#define LNR_GETPPID         173
#define LNR_GETUID          174
#define LNR_GETEUID         175
#define LNR_GETGID          176
#define LNR_GETEGID         177
#define LNR_GETTID          178
#define LNR_SYSINFO         179
#define LNR_BRK             214
#define LNR_MUNMAP          215
#define LNR_CLONE           220
#define LNR_EXECVE          221
#define LNR_MMAP            222
#define LNR_MPROTECT        226
#define LNR_MSYNC           227
#define LNR_MLOCK           228
#define LNR_MUNLOCK         229
#define LNR_MADVISE         233
/* Note: Linux AArch64 has no tcsetpgrp/tcgetpgrp syscalls (they are the
 * TIOCSPGRP/TIOCGPGRP ioctls below; 213/214 are reserved numbers that collide
 * with brk), so the Linux ABI exposes terminal group control via ioctl. */
#define LNR_WAIT4           260
#define LNR_PRLIMIT64       261
#define LNR_GETRANDOM       278
#define LNR_STATX           291
#define LNR_RSEQ            293
#define LNR_FACCESSAT2      439

#define LINUX_AT_FDCWD      (-100)
#define LINUX_AT_EMPTY_PATH 0x1000U
#define LINUX_ENOTTY        25

#define LINUX_TCGETS        0x5401U
#define LINUX_TIOCGPGRP     0x540FU
#define LINUX_TIOCSPGRP     0x5410U
#define LINUX_TIOCGWINSZ    0x5413U

#define LINUX_F_DUPFD         0
#define LINUX_F_GETFD         1
#define LINUX_F_SETFD         2
#define LINUX_F_GETFL         3
#define LINUX_F_SETFL         4
#define LINUX_F_DUPFD_CLOEXEC 1030

#define LINUX_SEEK_SET      0
#define LINUX_SEEK_CUR      1
#define LINUX_SEEK_END      2

#define LINUX_S_IFMT        0170000U
#define LINUX_S_IFIFO       0010000U
#define LINUX_S_IFCHR       0020000U
#define LINUX_S_IFDIR       0040000U
#define LINUX_S_IFREG       0100000U
#define LINUX_S_IFSOCK      0140000U

#define LINUX_DT_DIR        4U
#define LINUX_DT_CHR        2U
#define LINUX_DT_REG        8U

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

static uint64_t prng_state = 0x9E3779B97F4A7C15UL;

static uint64_t next_rand64(void) {
    uint64_t x = prng_state ^ (timer_ticks() + 1UL);
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    prng_state = x;
    return x;
}

static struct inode *dirfd_base(struct proc *p, int dirfd) {
    if (dirfd == LINUX_AT_FDCWD) {
        return p->cwd;
    }
    if (dirfd >= 0 && dirfd < NOFILE && p->ofile[dirfd] && p->ofile[dirfd]->inode) {
        return p->ofile[dirfd]->inode;
    }
    return NULL;
}

static void fill_linux_stat(struct linux_stat *lst, uint32_t type, uint32_t ino, uint32_t size) {
    memset(lst, 0, sizeof(*lst));
    lst->st_dev     = 1;
    lst->st_ino     = ino ? ino : 1;
    lst->st_nlink   = 1;
    lst->st_size    = (int64_t)size;
    lst->st_blksize = PAGE_SIZE;
    lst->st_blocks  = (int64_t)((size + 511U) / 512U);
    switch (type) {
    case FT_DIR:
        lst->st_mode  = LINUX_S_IFDIR | 0755U;
        lst->st_nlink = 2;
        break;
    case FT_DEV:
        lst->st_mode  = LINUX_S_IFCHR | 0666U;
        lst->st_rdev  = 0x0501;
        break;
    case FT_PIPE:
        lst->st_mode  = LINUX_S_IFIFO | 0600U;
        break;
    case FT_SOCK:
        lst->st_mode  = LINUX_S_IFSOCK | 0666U;
        break;
    default:
        lst->st_mode  = LINUX_S_IFREG | 0755U;
        break;
    }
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
        int64_t n = sys_write(p, fd, iov.iov_base, (size_t)iov.iov_len);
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

static int64_t linux_getdents64(struct proc *p, int fd, uint64_t buf_va, size_t count) {
    if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) {
        return -EBADF;
    }
    struct file *f = p->ofile[fd];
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
            dtype = (de.type == FT_DIR) ? LINUX_DT_DIR
                  : (de.type == FT_DEV) ? LINUX_DT_CHR
                                        : LINUX_DT_REG;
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

static int64_t linux_dup_from(struct proc *p, int oldfd, int minfd) {
    if (oldfd < 0 || oldfd >= NOFILE || !p->ofile[oldfd] || minfd < 0 || minfd >= NOFILE) {
        return -EBADF;
    }
    for (int fd = minfd; fd < NOFILE; fd++) {
        if (!p->ofile[fd]) {
            p->ofile[fd] = fs_file_dup(p->ofile[oldfd]);
            return fd;
        }
    }
    return -EMFILE;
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

    switch (num) {
    case LNR_GETCWD: {
        char buf[PATH_MAX];
        size_t sz = (size_t)a1;
        if (sz > sizeof(buf)) sz = sizeof(buf);
        int rc = fs_get_path(p->cwd, buf, sz);
        if (rc == 0) {
            size_t len = strlen(buf) + 1;
            ret = copy_to_user(p, a0, buf, len) < 0 ? -EFAULT : (int64_t)len;
        } else {
            ret = rc;
        }
        break;
    }

    case LNR_DUP:
        ret = linux_dup_from(p, (int)a0, 0);
        break;

    case LNR_DUP3: {
        int oldfd = (int)a0;
        int newfd = (int)a1;
        if (oldfd < 0 || oldfd >= NOFILE || !p->ofile[oldfd] ||
            newfd < 0 || newfd >= NOFILE) {
            ret = -EBADF;
            break;
        }
        if (oldfd == newfd) {
            ret = -EINVAL;
            break;
        }
        if (p->ofile[newfd]) {
            fs_close(p->ofile[newfd]);
        }
        p->ofile[newfd] = fs_file_dup(p->ofile[oldfd]);
        ret = newfd;
        break;
    }

    case LNR_FCNTL: {
        int fd = (int)a0;
        int cmd = (int)a1;
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) {
            ret = -EBADF;
            break;
        }
        if (cmd == LINUX_F_DUPFD || cmd == LINUX_F_DUPFD_CLOEXEC) {
            ret = linux_dup_from(p, fd, (int)a2);
        } else if (cmd == LINUX_F_GETFD || cmd == LINUX_F_SETFD || cmd == LINUX_F_SETFL) {
            ret = 0;
        } else if (cmd == LINUX_F_GETFL) {
            ret = (int64_t)p->ofile[fd]->flags;
        } else {
            ret = -EINVAL;
        }
        break;
    }

    case LNR_IOCTL: {
        int fd = (int)a0;
        uint32_t req = (uint32_t)a1;
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) {
            ret = -EBADF;
            break;
        }
        if (p->ofile[fd]->type != FT_DEV) {
            ret = -LINUX_ENOTTY;
            break;
        }
        if (req == LINUX_TIOCGWINSZ) {
            struct linux_winsize ws = { .ws_row = 24, .ws_col = 80, .ws_xpixel = 0, .ws_ypixel = 0 };
            ret = copy_to_user(p, a2, &ws, sizeof(ws)) < 0 ? -EFAULT : 0;
        } else if (req == LINUX_TCGETS) {
            /* Linux AArch64 struct termios is 36 bytes (4x u32 + u8 + 19x u8) */
            uint8_t termios[36];
            memset(termios, 0, sizeof(termios));
            ret = copy_to_user(p, a2, termios, sizeof(termios)) < 0 ? -EFAULT : 0;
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
        ret = fs_mkdir(base, path);
        break;
    }

    case LNR_UNLINKAT: {
        struct inode *base = dirfd_base(p, (int)a0);
        char path[PATH_MAX];
        if (!base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        ret = fs_unlink(base, path);
        break;
    }

    case LNR_FACCESSAT:
    case LNR_FACCESSAT2: {
        struct inode *base = dirfd_base(p, (int)a0);
        char path[PATH_MAX];
        if (!base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        struct malix_stat st;
        ret = fs_stat_path(base, path, &st);
        break;
    }

    case LNR_CHDIR: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) { ret = -EFAULT; break; }
        struct inode *in = fs_resolve(p->cwd, path);
        if (!in) { ret = -ENOENT; break; }
        if (in->type != FT_DIR) { fs_inode_put(in); ret = -ENOTDIR; break; }
        fs_inode_put(p->cwd);
        p->cwd = in;
        ret = 0;
        break;
    }

    case LNR_OPENAT: {
        struct inode *base = dirfd_base(p, (int)a0);
        char path[PATH_MAX];
        if (!base) { ret = -EBADF; break; }
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        uint32_t lflags = (uint32_t)a2;
        uint32_t mflags = lflags & (O_ACCMODE | O_CREAT | O_TRUNC | O_APPEND);
        int err = 0;
        struct file *f = fs_open(base, path, mflags, &err);
        if (!f) {
            ret = err;
            break;
        }
        int fd = proc_alloc_fd(p, f);
        if (fd < 0) {
            fs_close(f);
            ret = fd;
            break;
        }
        ret = fd;
        break;
    }

    case LNR_CLOSE: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) {
            ret = -EBADF;
            break;
        }
        fs_close(p->ofile[fd]);
        p->ofile[fd] = NULL;
        ret = 0;
        break;
    }

    case LNR_PIPE2: {
        struct file *rf = NULL;
        struct file *wf = NULL;
        int rc = fs_pipe_create(&rf, &wf);
        if (rc < 0) { ret = rc; break; }
        int fds[2];
        fds[0] = proc_alloc_fd(p, rf);
        if (fds[0] < 0) { fs_close(rf); fs_close(wf); ret = fds[0]; break; }
        fds[1] = proc_alloc_fd(p, wf);
        if (fds[1] < 0) { fs_close(rf); p->ofile[fds[0]] = NULL; fs_close(wf); ret = fds[1]; break; }
        if (copy_to_user(p, a0, fds, sizeof(fds)) < 0) {
            fs_close(rf); fs_close(wf);
            p->ofile[fds[0]] = NULL; p->ofile[fds[1]] = NULL;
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
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) { ret = -EBADF; break; }
        struct file *f = p->ofile[fd];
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
        ret = sys_write(p, (int)a0, a1, (size_t)a2);
        break;

    case LNR_READV:
        ret = linux_readv(p, (int)a0, a1, (int)a2);
        break;

    case LNR_WRITEV:
        ret = linux_writev(p, (int)a0, a1, (int)a2);
        break;

    case LNR_PREAD64: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) { ret = -EBADF; break; }
        uint32_t saved = p->ofile[fd]->offset;
        p->ofile[fd]->offset = (uint32_t)a3;
        ret = sys_read(p, fd, a1, (size_t)a2);
        p->ofile[fd]->offset = saved;
        break;
    }

    case LNR_PWRITE64: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) { ret = -EBADF; break; }
        uint32_t saved = p->ofile[fd]->offset;
        p->ofile[fd]->offset = (uint32_t)a3;
        ret = sys_write(p, fd, a1, (size_t)a2);
        p->ofile[fd]->offset = saved;
        break;
    }

    case LNR_READLINKAT: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        if (strcmp(path, "/proc/self/exe") == 0) {
            const char *exe = p->exec_path[0] ? p->exec_path : "/disk/busybox";
            size_t len = strlen(exe);
            if (len > (size_t)a3) len = (size_t)a3;
            ret = copy_to_user(p, a2, exe, len) < 0 ? -EFAULT : (int64_t)len;
        } else {
            ret = -EINVAL;
        }
        break;
    }

    case LNR_NEWFSTATAT: {
        int dirfd = (int)a0;
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a1, sizeof(path)) < 0) { ret = -EFAULT; break; }
        struct linux_stat lst;
        if (path[0] == '\0' && (a3 & LINUX_AT_EMPTY_PATH)) {
            if (dirfd < 0 || dirfd >= NOFILE || !p->ofile[dirfd]) { ret = -EBADF; break; }
            struct file *f = p->ofile[dirfd];
            fill_linux_stat(&lst, f->type, f->inode ? f->inode->ino : 1,
                            f->inode ? f->inode->size : 0);
        } else {
            struct inode *base = dirfd_base(p, dirfd);
            if (!base) { ret = -EBADF; break; }
            struct malix_stat st;
            int rc = fs_stat_path(base, path, &st);
            if (rc < 0) { ret = rc; break; }
            fill_linux_stat(&lst, st.type, st.ino, st.size);
        }
        ret = copy_to_user(p, a2, &lst, sizeof(lst)) < 0 ? -EFAULT : 0;
        break;
    }

    case LNR_FSTAT: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) { ret = -EBADF; break; }
        struct file *f = p->ofile[fd];
        struct linux_stat lst;
        fill_linux_stat(&lst, f->type, f->inode ? f->inode->ino : 1,
                        f->inode ? f->inode->size : 0);
        ret = copy_to_user(p, a1, &lst, sizeof(lst)) < 0 ? -EFAULT : 0;
        break;
    }

    case LNR_EXIT:
    case LNR_EXIT_GROUP:
        proc_exit((int)a0);
        break;

    case LNR_SET_TID_ADDRESS:
        p->clear_child_tid = a0;
        ret = p->pid;
        break;

    case LNR_FUTEX:
    case LNR_SET_ROBUST_LIST:
    case LNR_MPROTECT:
    case LNR_PRCTL:
        ret = 0;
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

    case LNR_FSYNC: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd] || p->ofile[fd]->type != FT_FILE ||
            !p->ofile[fd]->inode) {
            ret = -EBADF;
            break;
        }
        struct inode *in = p->ofile[fd]->inode;
        if (in->mount) {
            struct pc_key key = { in->mount, in->ino };
            ret = pagecache_sync_key(key);
        } else {
            ret = 0;
        }
        break;
    }

    case LNR_NANOSLEEP: {
        struct linux_timespec ts;
        if (copy_from_user(p, &ts, a0, sizeof(ts)) < 0) { ret = -EFAULT; break; }
        uint64_t ms = (uint64_t)(ts.tv_sec > 0 ? ts.tv_sec : 0) * 1000UL +
                      (uint64_t)(ts.tv_nsec > 0 ? ts.tv_nsec : 0) / 1000000UL;
        uint64_t ticks = (ms * TIMER_HZ + 999UL) / 1000UL;
        if (ticks > 0) proc_sleep_ticks(ticks);
        ret = 0;
        break;
    }

    case LNR_CLOCK_GETTIME: {
        uint64_t ms = timer_uptime_ms();
        struct linux_timespec ts;
        ts.tv_sec  = (int64_t)(1700000000UL + ms / 1000UL);
        ts.tv_nsec = (int64_t)((ms % 1000UL) * 1000000UL);
        ret = copy_to_user(p, a1, &ts, sizeof(ts)) < 0 ? -EFAULT : 0;
        break;
    }

    case LNR_CLOCK_GETRES: {
        struct linux_timespec ts = { .tv_sec = 0, .tv_nsec = 10000000 };
        ret = a1 ? (copy_to_user(p, a1, &ts, sizeof(ts)) < 0 ? -EFAULT : 0) : 0;
        break;
    }

    case LNR_GETTIMEOFDAY: {
        uint64_t ms = timer_uptime_ms();
        struct linux_timeval tv;
        tv.tv_sec  = (int64_t)(1700000000UL + ms / 1000UL);
        tv.tv_usec = (int64_t)((ms % 1000UL) * 1000UL);
        ret = a0 ? (copy_to_user(p, a0, &tv, sizeof(tv)) < 0 ? -EFAULT : 0) : 0;
        break;
    }

    case LNR_SCHED_YIELD:
        proc_yield();
        ret = 0;
        break;

    case LNR_KILL:
    case LNR_TKILL:
        ret = proc_kill((pid_t)a0, (int)a1);
        break;

    case LNR_TGKILL:
        ret = proc_kill((pid_t)a1, (int)a2);
        break;

    case LNR_RT_SIGACTION: {
        int sig = (int)a0;
        if (sig <= 0 || sig >= NSIG) { ret = -EINVAL; break; }
        /* Linux struct sigaction has sa_handler as first uint64_t */
        if (a2 != 0) {
            uint64_t old_sa[4] = { p->sig_handlers[sig], 0, 0, 0 };
            if (copy_to_user(p, a2, old_sa, sizeof(old_sa)) < 0) { ret = -EFAULT; break; }
        }
        if (a1 != 0 && sig != SIGKILL) {
            uint64_t new_handler = 0;
            if (copy_from_user(p, &new_handler, a1, sizeof(new_handler)) < 0) { ret = -EFAULT; break; }
            p->sig_handlers[sig] = new_handler;
        }
        ret = 0;
        break;
    }

    case LNR_RT_SIGPROCMASK: {
        if (a2 != 0) {
            uint64_t zero = 0;
            copy_to_user(p, a2, &zero, sizeof(zero));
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
    case LNR_GETTID:
        ret = p->pid;
        break;

    case LNR_GETPPID:
        ret = p->ppid;
        break;

    case LNR_GETUID:
    case LNR_GETEUID:
    case LNR_GETGID:
    case LNR_GETEGID:
        ret = 0;
        break;

    case LNR_UMASK:
        ret = 022;
        break;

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
        /* Standard fork()/vfork() via clone() */
        pid_t cpid = proc_fork(tf);
        if (cpid > 0 && a1 != 0) {
            /* If a custom child stack was passed, update child's sp_el0 if needed */
        }
        ret = cpid;
        break;
    }

    case LNR_EXECVE: {
        int64_t rc = sys_exec_impl(p, a0, a1);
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
            /* Convert Malix exit status to the Linux wait status encoding;
             * stopped (0x7F00|sig) and continued (0xFFFF) already match. */
            int wstatus;
            if (WIFSTOPPED(status) || status == 0xFFFF) {
                wstatus = status;
            } else if (status >= 128 && status < 160) {
                wstatus = status - 128; /* killed by signal */
            } else {
                wstatus = (status & 0xFF) << 8;
            }
            if (copy_to_user(p, a1, &wstatus, sizeof(wstatus)) < 0) {
                ret = -EFAULT;
                break;
            }
        }
        ret = r;
        break;
    }

    case LNR_PRLIMIT64: {
        if (a3 != 0) {
            struct linux_rlimit64 rl;
            if (a1 == 3) { /* RLIMIT_STACK */
                rl.rlim_cur = USER_STACK_PAGES * PAGE_SIZE;
                rl.rlim_max = USER_STACK_PAGES * PAGE_SIZE;
            } else if (a1 == 7) { /* RLIMIT_NOFILE */
                rl.rlim_cur = NOFILE;
                rl.rlim_max = NOFILE;
            } else {
                rl.rlim_cur = 64UL * 1024UL * 1024UL;
                rl.rlim_max = 64UL * 1024UL * 1024UL;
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
        for (size_t i = 0; i < len; i += 8) {
            uint64_t v = next_rand64();
            size_t c = (len - i < 8) ? (len - i) : 8;
            memcpy(rbuf + i, &v, c);
        }
        ret = copy_to_user(p, a0, rbuf, len) < 0 ? -EFAULT : (int64_t)len;
        break;
    }

    case LNR_REBOOT:
        /* Flush dirty page-cache pages before PSCI (crash consistency) */
        pagecache_flush_all();
        if (a0 == 0x4321fedcUL) { /* LINUX_REBOOT_CMD_POWER_OFF */
            psci_poweroff();
        } else if (a0 == 0x01234567UL) { /* LINUX_REBOOT_CMD_RESTART */
            psci_reboot();
        }
        ret = -EINVAL;
        break;

    case LNR_STATX:
    case LNR_RSEQ:
        ret = -ENOSYS;
        break;

    default:
        kprintf("[linux-abi] unhandled syscall %lu (pid=%d, %s)\n", num, p->pid, p->name);
        ret = -ENOSYS;
        break;
    }

    tf->x[0] = (uint64_t)ret;
}
