#include "syscall.h"
#include "arch.h"
#include "elf.h"
#include "kmalloc.h"
#include "fs.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "mmu.h"
#include "net.h"
#include "pagecache.h"
#include "poll.h"
#include "proc.h"
#include "psci.h"
#include "smp.h"
#include "pagecache.h"
#include "spinlock.h"
#include "timer.h"
#include "virtio_blk.h"
#include "vm.h"

#include <malix/syscall.h>

int copy_from_user(struct proc *p, void *kdst, uint64_t uva, size_t len) {
    uint8_t *d = (uint8_t *)kdst;
    bool is_cur = (p == proc_current());
    size_t done = 0;
    while (done < len) {
        if (is_cur) {
            /* Fault the page in if it lives in a lazy VMA (e.g. the stack) */
            vm_ensure_mapped(p, uva + done, false);
        }
        uint64_t pa = mmu_lookup_pa(p->mm->pagetable, uva + done);
        if (!pa) {
            return -EFAULT;
        }
        size_t chunk = PAGE_SIZE - ((uva + done) & (PAGE_SIZE - 1UL));
        if (chunk > len - done) {
            chunk = len - done;
        }
        memcpy(d + done, (const void *)PHYS_TO_VIRT(pa), chunk);
        done += chunk;
    }
    return 0;
}

int copy_to_user(struct proc *p, uint64_t uva, const void *ksrc, size_t len) {
    const uint8_t *s = (const uint8_t *)ksrc;
    bool is_cur = (p == proc_current());
    size_t done = 0;
    while (done < len) {
        if (is_cur) {
            /* Fault the page in (allocating / COW-breaking as needed) */
            vm_ensure_mapped(p, uva + done, true);
        }
        uint64_t pa = mmu_lookup_pa_write(p->mm->pagetable, uva + done);
        if (!pa) {
            if (is_cur && vm_handle_fault(p, uva + done, true, false) == 0) {
                pa = mmu_lookup_pa_write(p->mm->pagetable, uva + done);
            }
            if (!pa) {
                return -EFAULT;
            }
        }
        if (pagecache_owns_pa(pa)) {
            /* A kernel write into a MAP_SHARED file page bypasses the
             * fault-time dirty marking: record it so writeback keeps it */
            pagecache_mark_dirty((void *)PHYS_TO_VIRT(pa & PAGE_MASK));
        }
        size_t chunk = PAGE_SIZE - ((uva + done) & (PAGE_SIZE - 1UL));
        if (chunk > len - done) {
            chunk = len - done;
        }
        memcpy((void *)PHYS_TO_VIRT(pa), s + done, chunk);
        done += chunk;
    }
    return 0;
}

/* What one read and one write carry through the kernel at a time: a page.
 * The cache of a file is made of pages, a pipe takes a page whole, and a
 * segment of TCP carries 1400 bytes.  The buffer is on the kernel stack,
 * which read and write enter at the top of.  Of its 32 KiB, the deepest a
 * read or a write went, over the suites with a pattern laid over each
 * stack at the entry of every use, was 20032 bytes: a send on a socket,
 * under python3.13, where the page sits on the network's own frames.  The
 * chains the page is not on went no deeper: connect's, the deepest of
 * them, at 18816. */
#define IO_CHUNK 4096U

/* Makes the pages of the program's memory at `uva` resident and writable,
 * as copy_to_user would make them, and copies nothing.  A read takes from
 * a pipe, a socket or a device what it then hands to copy_to_user: asked
 * first, this makes the copy one that cannot fail. */
int user_range_ready(struct proc *p, uint64_t uva, size_t len) {
    bool is_cur = (p == proc_current());
    size_t done = 0;
    while (done < len) {
        if (is_cur) {
            vm_ensure_mapped(p, uva + done, true);
        }
        uint64_t pa = mmu_lookup_pa_write(p->mm->pagetable, uva + done);
        if (!pa) {
            if (is_cur && vm_handle_fault(p, uva + done, true, false) == 0) {
                pa = mmu_lookup_pa_write(p->mm->pagetable, uva + done);
            }
            if (!pa) {
                return -EFAULT;
            }
        }
        done += PAGE_SIZE - ((uva + done) & (PAGE_SIZE - 1UL));
    }
    return 0;
}

/* Whether what a read takes from this file is gone from the file once it
 * is taken: a pipe, a socket, a device.  A file's bytes stay where they
 * are, and the offset is all that a failed copy costs. */
static bool read_consumes(const struct file *f) {
    return f->type == FT_PIPE || f->type == FT_SOCK || f->type == FT_DEV || f->type == FT_TTY;
}

int copy_str_from_user(struct proc *p, char *kdst, uint64_t uva, size_t max_len) {
    bool is_cur = (p == proc_current());
    for (size_t i = 0; i < max_len; i++) {
        if (is_cur) {
            vm_ensure_mapped(p, uva + i, false);
        }
        uint64_t pa = mmu_lookup_pa(p->mm->pagetable, uva + i);
        if (!pa) {
            return -EFAULT;
        }
        char c = *(const char *)PHYS_TO_VIRT(pa);
        kdst[i] = c;
        if (c == '\0') {
            return 0;
        }
    }
    kdst[max_len - 1] = '\0';
    return -EINVAL;
}

int64_t sys_exec_impl(struct proc *p, uint64_t path_va, uint64_t argv_va) {
    char path[PATH_MAX];
    if (copy_str_from_user(p, path, path_va, sizeof(path)) < 0) {
        return -EFAULT;
    }

    /* Build the argv on the heap, the pointers and the strings: the kernel
     * stack is 32 KiB and exec is the deepest call there is.  More than
     * EXEC_MAX_ARGC arguments is -E2BIG; they used to be dropped in
     * silence.  The Malix exec syscall carries no envp: Linux-ABI binaries
     * receive the kernel default environment. */
    char **kargv = (char **)kmalloc((EXEC_MAX_ARGC + 1) * sizeof(char *));
    if (!kargv) {
        return -ENOMEM;
    }
    int argc = 0;
    int64_t rc = 0;

    if (argv_va != 0) {
        for (;;) {
            uint64_t ptr = 0;
            if (copy_from_user(p, &ptr, argv_va + (uint64_t)argc * sizeof(uint64_t), sizeof(ptr)) < 0) {
                rc = -EFAULT;
                break;
            }
            if (ptr == 0) {
                break;
            }
            if (argc == EXEC_MAX_ARGC) {
                rc = -E2BIG;
                break;
            }
            char *s = (char *)kmalloc(PATH_MAX);
            if (!s) {
                rc = -ENOMEM;
                break;
            }
            if (copy_str_from_user(p, s, ptr, PATH_MAX) < 0) {
                kfree(s);
                rc = -EFAULT;
                break;
            }
            kargv[argc++] = s;
        }
    } else {
        kargv[0] = (char *)path;
        argc = 1;
    }
    if (rc == 0) {
        kargv[argc] = NULL;
        rc = elf_exec(p, path, kargv, argc, NULL, 0);
    }
    for (int i = 0; i < argc && kargv[i] != (char *)path; i++) {
        kfree(kargv[i]);
    }
    kfree(kargv);
    return rc;
}

int64_t sys_read(struct proc *p, int fd, uint64_t buf_va, size_t count) {
    if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
        return -EBADF;
    }
    struct file *f = proc_get_file(p, fd);
    if (count == 0) {
        return 0;
    }

    char kbuf[IO_CHUNK];
    bool consumes = read_consumes(f);
    ssize_t total = 0;
    while ((size_t)total < count) {
        size_t chunk = count - (size_t)total;
        if (chunk > sizeof(kbuf)) {
            chunk = sizeof(kbuf);
        }
        /* What this read takes, it cannot put back: the program's buffer is
         * made good for it before anything is taken */
        if (consumes && user_range_ready(p, buf_va + (uint64_t)total, chunk) < 0) {
            return total > 0 ? total : -EFAULT;
        }
        ssize_t n = fs_read(f, kbuf, chunk);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        if (n == 0) {
            break;
        }
        if (copy_to_user(p, buf_va + (uint64_t)total, kbuf, (size_t)n) < 0) {
            return -EFAULT;
        }
        total += n;
        /* Console, pipe, or socket returns as soon as data is available */
        if (f->type == FT_DEV || f->type == FT_PIPE ||
            f->type == FT_SOCK || (size_t)n < chunk) {
            break;
        }
    }
    return total;
}

int64_t sys_write(struct proc *p, int fd, uint64_t buf_va, size_t count) {
    if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
        return -EBADF;
    }
    if (count == 0) {
        return 0;
    }

    char kbuf[IO_CHUNK];
    ssize_t total = 0;
    while ((size_t)total < count) {
        size_t chunk = count - (size_t)total;
        if (chunk > sizeof(kbuf)) {
            chunk = sizeof(kbuf);
        }
        if (copy_from_user(p, kbuf, buf_va + (uint64_t)total, chunk) < 0) {
            return total > 0 ? total : -EFAULT;
        }
        ssize_t n = fs_write(proc_get_file(p, fd), kbuf, chunk);
        if (n < 0) {
            return total > 0 ? total : n;
        }
        total += n;
        if ((size_t)n < chunk) {
            break;
        }
    }
    return total;
}

/* A datagram to `ip:port`, or to the peer connect named when `ip` is 0:
 * what SYS_SENDTO and the Linux ABI's sendto come to.  A datagram is no
 * longer than the buffer, so it is one copy from the program. */
int64_t sys_sendto(struct proc *p, int fd, uint64_t buf_va, size_t count,
                   uint32_t ip, uint16_t port) {
    struct file *f = (fd < 0 || fd >= NOFILE) ? NULL : proc_get_file(p, fd);
    if (!f) {
        return -EBADF;
    }
    if (f->type != FT_SOCK) {
        return -ENOTSOCK;
    }
    if (sock_get_type(f->sock) != SOCK_DGRAM) {
        return sys_write(p, fd, buf_va, count); /* a stream sends where it is connected */
    }
    if (count > UDP_MAX_PAYLOAD) {
        return -EMSGSIZE;
    }
    char kbuf[UDP_MAX_PAYLOAD]; /* no datagram is longer, and the stack is the kernel's tightest thing */
    if (count > 0 && copy_from_user(p, kbuf, buf_va, count) < 0) {
        return -EFAULT;
    }
    return fs_sendto(f, kbuf, count, ip, port);
}

/* One datagram out, with who sent it in `ip` and `port` when they are
 * given.  They are the kernel's to fill: the ABI of Malix hands the two to
 * the program as they are, and the Linux ABI dresses them as a sockaddr. */
int64_t sys_recvfrom(struct proc *p, int fd, uint64_t buf_va, size_t count,
                     uint32_t *ip, uint16_t *port) {
    struct file *f = (fd < 0 || fd >= NOFILE) ? NULL : proc_get_file(p, fd);
    if (!f) {
        return -EBADF;
    }
    if (f->type != FT_SOCK) {
        return -ENOTSOCK;
    }
    if (sock_get_type(f->sock) != SOCK_DGRAM) {
        return sys_read(p, fd, buf_va, count);
    }
    if (count == 0) {
        return 0;
    }
    if (count > UDP_MAX_PAYLOAD) {
        count = UDP_MAX_PAYLOAD; /* no datagram is longer */
    }
    if (user_range_ready(p, buf_va, count) < 0) {
        return -EFAULT;
    }
    char kbuf[UDP_MAX_PAYLOAD];
    uint32_t from_ip = 0;
    uint16_t from_port = 0;
    ssize_t n = fs_recvfrom(f, kbuf, count, &from_ip, &from_port);
    if (n < 0) {
        return n;
    }
    if (copy_to_user(p, buf_va, kbuf, (size_t)n) < 0) {
        return -EFAULT;
    }
    if (ip) {
        *ip = from_ip;
    }
    if (port) {
        *port = from_port;
    }
    return n;
}

/* Malix's ABI: the address and the port go to the program as two words */
static int64_t sys_recvfrom_abi(struct proc *p, int fd, uint64_t buf_va, size_t count,
                                uint64_t ip_va, uint64_t port_va) {
    uint32_t ip = 0;
    uint16_t port = 0;
    int64_t n = sys_recvfrom(p, fd, buf_va, count, &ip, &port);
    if (n < 0) {
        return n;
    }
    if (ip_va != 0 && copy_to_user(p, ip_va, &ip, sizeof(ip)) < 0) {
        return -EFAULT;
    }
    if (port_va != 0 && copy_to_user(p, port_va, &port, sizeof(port)) < 0) {
        return -EFAULT;
    }
    return n;
}

/* Lazy brk: only adjusts the brk cursor and the heap VMA; pages materialize
 * on first fault.  vm_brk_resize takes the mm lock itself, so cursor reads
 * and updates are bracketed without holding it across the call. */
static uint64_t brk_end_read(struct proc *p) {
    uint64_t daif = spin_lock_irqsave(&p->mm->lock);
    uint64_t cur = p->mm->brk_end;
    spin_unlock_irqrestore(&p->mm->lock, daif);
    return cur;
}

int64_t sys_brk_impl(struct proc *p, uint64_t new_brk) {
    if (new_brk == 0) {
        return (int64_t)brk_end_read(p);
    }
    {
        uint64_t daif = spin_lock_irqsave(&p->mm->lock);
        bool bad = new_brk < p->mm->brk_start || new_brk >= USER_MMAP_BASE;
        spin_unlock_irqrestore(&p->mm->lock, daif);
        if (bad) {
            return (int64_t)brk_end_read(p);
        }
    }

    uint64_t old_end = brk_end_read(p);
    uint64_t old_pg = ALIGN_UP(old_end, PAGE_SIZE);
    uint64_t new_pg = ALIGN_UP(new_brk, PAGE_SIZE);

    if (vm_brk_resize(p, old_pg, new_pg) < 0) {
        return (int64_t)brk_end_read(p);
    }

    uint64_t daif = spin_lock_irqsave(&p->mm->lock);
    p->mm->brk_end = new_brk;
    uint64_t cur = p->mm->brk_end;
    spin_unlock_irqrestore(&p->mm->lock, daif);
    return (int64_t)cur;
}

/* mmap(addr, len, prot, flags[, fd, offset]) — anonymous and file-backed
 * mappings are both lazily populated by the page-fault handler. */
int64_t sys_mmap_impl(struct proc *p, uint64_t addr, uint64_t length,
                      uint32_t prot, uint32_t flags, int fd, uint64_t offset) {
    return vm_mmap(p, addr, length, prot, flags, fd, offset);
}

int64_t sys_munmap_impl(struct proc *p, uint64_t addr, uint64_t length) {
    return vm_munmap(p, addr, length);
}

void syscall_dispatch(struct trap_frame *tf) {
    struct proc *p = proc_current();
    uint64_t num = tf->x[8];
    uint64_t a0  = tf->x[0];
    uint64_t a1  = tf->x[1];
    uint64_t a2  = tf->x[2];
    uint64_t a3  = tf->x[3];
    uint64_t a4  = tf->x[4];
    uint64_t a5  = tf->x[5];
    int64_t  ret = -ENOSYS;

    /* Periodic page-cache flush tick (~2 s dirty age); runs here rather than
     * in the timer IRQ so virtio-blk I/O never happens in interrupt context. */
    pagecache_maybe_flush();
    /* the inodes whose last reference went under a spinlock are let go of here, with none held */
    fs_release_retired();

    switch (num) {
    case SYS_EXIT:
        proc_exit(EXIT_STATUS((int)a0));
        break;

    case SYS_FORK:
        ret = proc_fork(tf);
        break;

    case SYS_EXEC: {
        int64_t rc = sys_exec_impl(p, a0, a1);
        if (rc == 0) {
            /* elf_exec already set tf->x[0] = argc, tf->x[1] = argv */
            return;
        }
        ret = rc;
        break;
    }

    case SYS_WAITPID: {
        int status = 0;
        pid_t r = proc_waitpid((pid_t)a0, a1 ? &status : NULL, (int)a2);
        if (r > 0 && a1 != 0) {
            /* Malix's own ABI is told the code itself, and 128 + the signal
             * for a death, as its WIF* macros read it (types.h); a stop
             * (0x7f00 | signal) and a continuation (0xffff) are the kernel's
             * own words already */
            bool stopped = (status & 0xFF00) == 0x7F00 && (status & 0x7F) != 0;
            if (status != 0xFFFF && !stopped) {
                status = (status & 0x7F) ? 128 + (status & 0x7F) : (status >> 8) & 0xFF;
            }
            if (copy_to_user(p, a1, &status, sizeof(status)) < 0) {
                ret = -EFAULT;
                break;
            }
        }
        ret = r;
        break;
    }

    case SYS_GETPID:
        ret = p->pid;
        break;

    case SYS_YIELD:
        proc_yield();
        ret = 0;
        break;

    case SYS_SLEEP: {
        uint64_t ms = a0;
        uint64_t ticks = (ms * TIMER_HZ + 999UL) / 1000UL;
        if (ticks == 0 && ms > 0) {
            ticks = 1;
        }
        proc_sleep_whole(ticks);
        ret = 0;
        break;
    }

    case SYS_READ:
        ret = sys_read(p, (int)a0, a1, (size_t)a2);
        break;

    case SYS_WRITE:
        ret = sys_write(p, (int)a0, a1, (size_t)a2);
        break;

    case SYS_OPEN: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        int err = 0;
        /* a new file gets the bits the program names, less the umask */
        uint32_t mode = (uint32_t)a2 & ~proc_get_umask(p);
        struct file *f = fs_open(proc_get_cwd(p), path, (uint32_t)a1, mode, &err);
        if (!f) {
            ret = err;
            break;
        }
        int fd = proc_alloc_fd(f);
        if (fd < 0) {
            fs_close(f);
            ret = fd;
            break;
        }
        ret = fd;
        break;
    }

    case SYS_CLOSE: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
            ret = -EBADF;
            break;
        }
        proc_close_fd(p, (int)fd);
        ret = 0;
        break;
    }

    case SYS_LSTAT:
    case SYS_STAT: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        struct malix_stat st;
        int rc = (num == SYS_LSTAT) ? fs_stat_path_nofollow(proc_get_cwd(p), path, &st)
                                    : fs_stat_path(proc_get_cwd(p), path, &st);
        if (rc == 0) {
            if (copy_to_user(p, a1, &st, sizeof(st)) < 0) {
                rc = -EFAULT;
            }
        }
        ret = rc;
        break;
    }

    case SYS_READDIR: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
            ret = -EBADF;
            break;
        }
        struct malix_dirent de;
        int rc = fs_readdir_idx(proc_get_file(p, fd), (uint32_t)a1, &de);
        if (rc > 0) {
            if (copy_to_user(p, a2, &de, sizeof(de)) < 0) {
                rc = -EFAULT;
            }
        }
        ret = rc;
        break;
    }

    case SYS_MKDIR: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = fs_mkdir(proc_get_cwd(p), path, (uint32_t)a1 & ~proc_get_umask(p));
        break;
    }

    case SYS_CHMOD: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = fs_chmod(proc_get_cwd(p), path, (uint32_t)a1);
        break;
    }

    case SYS_UTIME: {
        /* the time in nanoseconds since the epoch, read from A1; a null
         * pointer asks for now */
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        uint64_t when = timer_walltime_ns();
        if (a1 != 0 && copy_from_user(p, &when, a1, sizeof(when)) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = fs_utime(proc_get_cwd(p), path, when);
        break;
    }

    case SYS_UNLINK: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = fs_unlink(proc_get_cwd(p), path);
        break;
    }
    case SYS_RENAME: {
        char old[PATH_MAX];
        char new[PATH_MAX];
        if (copy_str_from_user(p, old, a0, sizeof(old)) < 0 ||
            copy_str_from_user(p, new, a1, sizeof(new)) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = fs_rename(proc_get_cwd(p), old, proc_get_cwd(p), new);
        break;
    }
    case SYS_SYMLINK: {
        char target[PATH_MAX];
        char linkpath[PATH_MAX];
        if (copy_str_from_user(p, target, a0, sizeof(target)) < 0 ||
            copy_str_from_user(p, linkpath, a1, sizeof(linkpath)) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = fs_symlink(proc_get_cwd(p), target, linkpath);
        break;
    }
    case SYS_LINK: {
        char oldpath[PATH_MAX];
        char newpath[PATH_MAX];
        if (copy_str_from_user(p, oldpath, a0, sizeof(oldpath)) < 0 ||
            copy_str_from_user(p, newpath, a1, sizeof(newpath)) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = fs_link(proc_get_cwd(p), oldpath, proc_get_cwd(p), newpath, false);
        break;
    }
    case SYS_READLINK: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        size_t size = (size_t)a2;
        if (size > PATH_MAX) {
            size = PATH_MAX;
        }
        if (size == 0) {
            ret = -EINVAL;
            break;
        }
        struct inode *in = fs_resolve_nofollow(proc_get_cwd(p), path);
        if (!in) {
            ret = -ENOENT;
            break;
        }
        char target[PATH_MAX];
        ssize_t n = fs_readlink(in, target, size);
        fs_inode_put(in);
        if (n < 0) {
            ret = n;
            break;
        }
        ret = copy_to_user(p, a1, target, (size_t)n) < 0 ? -EFAULT : n;
        break;
    }

    case SYS_CHDIR: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        struct inode *in = fs_resolve(proc_get_cwd(p), path);
        if (!in) {
            ret = -ENOENT;
            break;
        }
        if (in->type != FT_DIR) {
            fs_inode_put(in);
            ret = -ENOTDIR;
            break;
        }
        ret = fs_may_access(in, MAY_EXEC);
        if (ret) {
            fs_inode_put(in);
            break;
        }
        proc_set_cwd(p, in);
        ret = 0;
        break;
    }

    case SYS_GETCWD: {
        char buf[PATH_MAX];
        size_t sz = (size_t)a1;
        if (sz > sizeof(buf)) {
            sz = sizeof(buf);
        }
        int rc = fs_get_path(proc_get_cwd(p), buf, sz);
        if (rc == 0) {
            size_t len = strlen(buf) + 1;
            if (copy_to_user(p, a0, buf, len) < 0) {
                rc = -EFAULT;
            }
        }
        ret = rc;
        break;
    }

    case SYS_DUP2: {
        int oldfd = (int)a0;
        int newfd = (int)a1;
        if (oldfd < 0 || oldfd >= NOFILE || !proc_get_file(p, oldfd) ||
            newfd < 0 || newfd >= NOFILE) {
            ret = -EBADF;
            break;
        }
        if (oldfd == newfd) {
            ret = newfd;
            break;
        }
        proc_close_fd(p, newfd);
        proc_set_file(p, newfd, fs_file_dup(proc_get_file(p, oldfd)));
        ret = newfd;
        break;
    }

    case SYS_PIPE: {
        struct file *rf = NULL;
        struct file *wf = NULL;
        int rc = fs_pipe_create(&rf, &wf);
        if (rc < 0) {
            ret = rc;
            break;
        }
        int fds[2];
        fds[0] = proc_alloc_fd(rf);
        if (fds[0] < 0) {
            fs_close(rf);
            fs_close(wf);
            ret = fds[0];
            break;
        }
        fds[1] = proc_alloc_fd(wf);
        if (fds[1] < 0) {
            fs_close(rf);
            proc_set_file(p, fds[0], NULL);
            fs_close(wf);
            ret = fds[1];
            break;
        }
        if (copy_to_user(p, a0, fds, sizeof(fds)) < 0) {
            fs_close(rf);
            fs_close(wf);
            proc_set_file(p, fds[0], NULL);
            proc_set_file(p, fds[1], NULL);
            ret = -EFAULT;
            break;
        }
        ret = 0;
        break;
    }

    case SYS_BRK:
        ret = sys_brk_impl(p, a0);
        break;

    case SYS_MMAP:
        /* mmap(addr, len, prot, flags, fd, offset) */
        ret = sys_mmap_impl(p, a0, a1, (uint32_t)a2, (uint32_t)a3,
                            (int)(int64_t)a4, a5);
        break;

    case SYS_MUNMAP:
        ret = sys_munmap_impl(p, a0, a1);
        break;

    case SYS_MSYNC:
        ret = vm_msync(p, a0, a1);
        break;

    case SYS_MADVISE:
        if (a2 == MADV_DONTNEED) {
            ret = vm_madvise_dontneed(p, a0, a1);
        } else {
            ret = 0; /* other advice is advisory-only */
        }
        break;

    case SYS_MLOCK:
    case SYS_MUNLOCK:
        ret = 0; /* no-op: single-address-space kernel, nothing to pin */
        break;

    case SYS_FSYNC: {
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
            ret = 0; /* ramfs content is already persistent in memory */
        }
        break;
    }

    case SYS_KILL:
        ret = proc_kill((pid_t)a0, (int)a1);
        break;

    case SYS_KILLPG:
        ret = proc_kill_pgrp((pid_t)a0, (int)a1);
        break;

    case SYS_SETPGID:
        ret = sys_setpgid_impl(p, (pid_t)a0, (pid_t)a1);
        break;

    case SYS_GETPGID:
        ret = sys_getpgid_impl(p, (pid_t)a0);
        break;

    case SYS_GETPGRP:
        ret = sys_getpgrp_impl(p);
        break;

    case SYS_SETSID:
        ret = sys_setsid_impl(p);
        break;

    case SYS_GETSID:
        ret = sys_getsid_impl(p, (pid_t)a0);
        break;

    case SYS_TCSETPGRP:
        /* tcsetpgrp(fd, pgrp): move the terminal's foreground group */
        ret = tty_tcsetpgrp(p, (int)a0, (pid_t)a1);
        break;

    case SYS_TCGETPGRP:
        ret = tty_tcgetpgrp(p, (int)a0);
        break;

    case SYS_SIGACTION: {
        int sig = (int)a0;
        uint64_t handler = a1;
        if (sig <= 0 || sig >= NSIG || sig == SIGKILL) {
            ret = -EINVAL;
            break;
        }
        uint64_t old = p->sighand->sig_handlers[sig];
        p->sighand->sig_handlers[sig] = handler;
        ret = (int64_t)old;
        break;
    }

    case SYS_SIGRETURN:
        proc_sigreturn(tf);
        return;

    case SYS_IOCTL: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
            ret = -EBADF;
            break;
        }
        ret = fs_ioctl(proc_get_file(p, fd), (uint32_t)a1, a2);
        break;
    }

    case SYS_UNAME: {
        struct malix_utsname u;
        memset(&u, 0, sizeof(u));
        strcpy(u.sysname,  "Malix");
        strcpy(u.nodename, "malix");
        strcpy(u.release,  "0.1.0");
        {
            uint32_t ncpus = smp_online_cpus();
            char *vp = u.version;
            const char *prefix = "#1 SMP (";
            while (*prefix) *vp++ = *prefix++;
            if (ncpus >= 10U) {
                *vp++ = (char)('0' + (ncpus / 10U));
            }
            *vp++ = (char)('0' + (ncpus % 10U));
            const char *suffix = (ncpus == 1U) ? " CPU) AArch64" : " CPUs) AArch64";
            while (*suffix) *vp++ = *suffix++;
            *vp = '\0';
        }
        strcpy(u.machine,  "aarch64");
        /* Read /etc/hostname if present */
        struct inode *hn = fs_resolve(fs_root(), "/etc/hostname");
        if (hn) {
            if (hn->type == FT_FILE && hn->size > 0) {
                char hbuf[32];
                ssize_t n = fs_read_inode(hn, 0, hbuf, sizeof(hbuf) - 1);
                if (n > 0) {
                    hbuf[n] = '\0';
                    for (ssize_t i = 0; i < n; i++) {
                        if (hbuf[i] == '\n' || hbuf[i] == '\r') {
                            hbuf[i] = '\0';
                            break;
                        }
                    }
                    if (hbuf[0] != '\0') {
                        strcpy(u.nodename, hbuf);
                    }
                }
            }
            fs_inode_put(hn);
        }
        ret = copy_to_user(p, a0, &u, sizeof(u)) < 0 ? -EFAULT : 0;
        break;
    }

    case SYS_PS: {
        int max = (int)a1;
        if (max <= 0) {
            ret = 0;
            break;
        }
        if (max > NPROC) {
            max = NPROC;
        }
        /* NPROC entries no longer fit a 16 KiB kernel stack */
        struct malix_procinfo *info = kmalloc((size_t)max * sizeof(*info));
        if (!info) {
            ret = -ENOMEM;
            break;
        }
        int count = proc_list(info, max);
        ret = count;
        if (count > 0 && copy_to_user(p, a0, info, (size_t)count * sizeof(*info)) < 0) {
            ret = -EFAULT;
        }
        kfree(info);
        break;
    }

    case SYS_MEMINFO: {
        struct malix_meminfo mi;
        mi.page_size   = PAGE_SIZE;
        mi.total_pages = mm_total_pages();
        mi.free_pages  = mm_free_pages();
        mi.total_bytes = mi.total_pages * PAGE_SIZE;
        mi.free_bytes  = mi.free_pages * PAGE_SIZE;
        mi.cached_pages = pagecache_page_count();
        virtio_blk_counts(&mi.disk_reads, &mi.disk_writes);
        ret = copy_to_user(p, a0, &mi, sizeof(mi)) < 0 ? -EFAULT : 0;
        break;
    }

    case SYS_UPTIME:
        ret = (int64_t)timer_uptime_ms();
        break;

    case SYS_WALLTIME:
        ret = (int64_t)timer_walltime_ns();
        break;

    case SYS_SETTIME:
        ret = timer_set_walltime_ns(a0) ? 0 : -EINVAL;
        break;

    case SYS_POLL: {
        /* poll(fds, nfds, timeout_ms): timeout < 0 waits forever,
         * 0 scans once; shares the readiness core with the Linux ABI */
        int nfds = (int)a1;
        if (nfds < 0 || nfds > NOFILE * 2) {
            ret = -EINVAL;
            break;
        }
        int scan = nfds < NOFILE ? nfds : NOFILE;
        struct pollfd *pfds = scan > 0
            ? (struct pollfd *)kmalloc((size_t)scan * sizeof(*pfds)) : NULL;
        if (scan > 0 && !pfds) {
            ret = -ENOMEM;
            break;
        }
        if (scan > 0 && copy_from_user(p, pfds, a0,
                                       (size_t)scan * sizeof(*pfds)) < 0) {
            kfree(pfds);
            ret = -EFAULT;
            break;
        }
        uint64_t deadline = 0;
        if ((int64_t)a2 >= 0) {
            int timeout_ms = (int)a2;
            if (timeout_ms > 0) {
                uint64_t ns = (uint64_t)timeout_ms * 1000000UL;
                uint64_t tick_ns = 1000000000UL / TIMER_HZ;
                deadline = timer_ticks() + (ns + tick_ns - 1UL) / tick_ns;
            } else {
                deadline = timer_ticks(); /* 0: a single non-blocking scan */
            }
        }
        ret = poll_wait(p, pfds, scan, deadline);
        if (scan > 0) {
            if (copy_to_user(p, a0, pfds, (size_t)scan * sizeof(*pfds)) < 0 &&
                ret >= 0) {
                ret = -EFAULT;
            }
            kfree(pfds);
        }
        break;
    }

    case SYS_SOCKET: {
        struct socket *s = sock_create((int)a0, (int)a1, (int)a2);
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
        break;
    }

    case SYS_BIND: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd) || proc_get_file(p, fd)->type != FT_SOCK) {
            ret = -EBADF;
            break;
        }
        ret = sock_bind(proc_get_file(p, fd)->sock, (uint32_t)a1, (uint16_t)a2);
        break;
    }

    case SYS_LISTEN: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd) || proc_get_file(p, fd)->type != FT_SOCK) {
            ret = -EBADF;
            break;
        }
        ret = sock_listen(proc_get_file(p, fd)->sock, (int)a1);
        break;
    }

    case SYS_ACCEPT: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd) || proc_get_file(p, fd)->type != FT_SOCK) {
            ret = -EBADF;
            break;
        }
        uint32_t pip = 0;
        uint16_t pport = 0;
        int err = 0;
        struct socket *cs = sock_accept(proc_get_file(p, fd)->sock, &pip, &pport, &err, (proc_get_file(p, fd)->flags & O_NONBLOCK) != 0);
        if (!cs) {
            ret = err < 0 ? err : -EIO;
            break;
        }
        struct file *cf = fs_file_from_socket(cs);
        if (!cf) {
            sock_close(cs);
            ret = -EMFILE;
            break;
        }
        int cfd = proc_alloc_fd(cf);
        if (cfd < 0) {
            fs_close(cf);
            ret = cfd;
            break;
        }
        if (a1 != 0) copy_to_user(p, a1, &pip, sizeof(pip));
        if (a2 != 0) copy_to_user(p, a2, &pport, sizeof(pport));
        ret = cfd;
        break;
    }

    case SYS_CONNECT: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd) || proc_get_file(p, fd)->type != FT_SOCK) {
            ret = -EBADF;
            break;
        }
        ret = sock_connect(proc_get_file(p, fd)->sock, (uint32_t)a1, (uint16_t)a2);
        break;
    }

    case SYS_SEND:
        ret = sys_write(p, (int)a0, a1, (size_t)a2);
        break;

    case SYS_RECV:
        ret = sys_read(p, (int)a0, a1, (size_t)a2);
        break;

    case SYS_BIND_PATH:
    case SYS_CONNECT_PATH: {
        /* bind_path(fd, name) / connect_path(fd, name): AF_UNIX stream
         * sockets under a kernel-internal name; copied in from user */
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd) ||
            proc_get_file(p, fd)->type != FT_SOCK) {
            ret = -EBADF;
            break;
        }
        /* Room above UNIX_PATH_MAX so an over-long name reaches
         * sock_bind_unix as a length error, not a silent truncation */
        char name[UNIX_PATH_MAX + 4];
        int crc = copy_str_from_user(p, name, a1, sizeof(name));
        if (crc == -EINVAL) {
            ret = -ENAMETOOLONG; /* no NUL inside the window: too long */
            break;
        }
        if (crc < 0) {
            ret = crc; /* -EFAULT: unmapped user memory */
            break;
        }
        struct socket *s = proc_get_file(p, fd)->sock;
        if (num == SYS_BIND_PATH) {
            ret = sock_bind_unix(s, name);
        } else {
            ret = sock_connect_unix(s, name);
        }
        break;
    }

    case SYS_FCNTL: {
        /* fcntl(fd, cmd, arg): descriptor flags (F_GETFD/F_SETFD), file
         * status flags (F_GETFL/F_SETFL: O_APPEND and O_NONBLOCK) and
         * F_DUPFD, with the Linux commands and values.  The status flags
         * live in the open file description, as dup'd descriptors share. */
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !proc_get_file(p, fd)) {
            ret = -EBADF;
            break;
        }
        struct file *f = proc_get_file(p, fd);
        switch ((int)a1) {
        case F_DUPFD: {
            int min = (int)a2;
            if (min < 0 || min >= NOFILE) {
                ret = -EINVAL;
                break;
            }
            int newfd = -1;
            for (int i = min; i < NOFILE; i++) {
                if (!proc_get_file(p, i)) {
                    newfd = i;
                    break;
                }
            }
            if (newfd < 0) {
                ret = -EMFILE;
                break;
            }
            proc_set_file(p, newfd, fs_file_dup(f));
            p->fdtab->fd_cloexec &= ~(1ULL << newfd);
            ret = newfd;
            break;
        }
        case F_GETFD:
            ret = (p->fdtab->fd_cloexec & (1ULL << fd)) ? FD_CLOEXEC : 0;
            break;
        case F_SETFD:
            if (a2 & FD_CLOEXEC) {
                p->fdtab->fd_cloexec |= (1ULL << fd);
            } else {
                p->fdtab->fd_cloexec &= ~(1ULL << fd);
            }
            ret = 0;
            break;
        case F_GETFL:
            ret = f->flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
            break;
        case F_SETFL:
            f->flags = (f->flags & ~(uint32_t)(O_APPEND | O_NONBLOCK)) |
                       (uint32_t)(a2 & (O_APPEND | O_NONBLOCK));
            ret = 0;
            break;
        default:
            ret = -EINVAL;
            break;
        }
        break;
    }

    case SYS_PING: {
        uint32_t rtt = 0;
        int rc = net_ping((uint32_t)a0, (uint16_t)a1, &rtt);
        ret = (rc < 0) ? rc : (int64_t)rtt;
        break;
    }

    case SYS_SENDTO:
        ret = sys_sendto(p, (int)a0, a1, (size_t)a2, (uint32_t)a3, (uint16_t)a4);
        break;

    case SYS_RECVFROM:
        ret = sys_recvfrom_abi(p, (int)a0, a1, (size_t)a2, a3, a4);
        break;

    case SYS_REBOOT:
        if (a0 == MALIX_REBOOT_POWEROFF || a0 == MALIX_REBOOT_RESTART) {
            /* Crash-consistency: flush all dirty page-cache pages before the
             * PSCI call so the disk always survives a clean poweroff */
            pagecache_flush_all();
            fs_let_go_of_detached();
            if (a0 == MALIX_REBOOT_POWEROFF) {
                psci_poweroff();
            } else {
                psci_reboot_or_ask_host();
            }
        } else {
            ret = -EINVAL;
        }
        break;

    default:
        ret = -ENOSYS;
        break;
    }

    tf->x[0] = (uint64_t)ret;
}
