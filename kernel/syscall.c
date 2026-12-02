#include "syscall.h"
#include "arch.h"
#include "elf.h"
#include "fs.h"
#include "kstring.h"
#include "mm.h"
#include "mmu.h"
#include "net.h"
#include "proc.h"
#include "psci.h"
#include "smp.h"
#include "timer.h"

#include <malix/syscall.h>

int copy_from_user(struct proc *p, void *kdst, uint64_t uva, size_t len) {
    uint8_t *d = (uint8_t *)kdst;
    size_t done = 0;
    while (done < len) {
        uint64_t pa = mmu_lookup_pa(p->pagetable, uva + done);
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
    size_t done = 0;
    while (done < len) {
        uint64_t pa = mmu_lookup_pa_write(p->pagetable, uva + done);
        if (!pa) {
            return -EFAULT;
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

static int copy_str_from_user(struct proc *p, char *kdst, uint64_t uva, size_t max_len) {
    for (size_t i = 0; i < max_len; i++) {
        uint64_t pa = mmu_lookup_pa(p->pagetable, uva + i);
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

static int64_t sys_exec(struct proc *p, uint64_t path_va, uint64_t argv_va) {
    char path[PATH_MAX];
    if (copy_str_from_user(p, path, path_va, sizeof(path)) < 0) {
        return -EFAULT;
    }

    char argbuf[16][128];
    char *kargv[17];
    int argc = 0;

    if (argv_va != 0) {
        for (; argc < 16; argc++) {
            uint64_t ptr = 0;
            if (copy_from_user(p, &ptr, argv_va + (uint64_t)argc * sizeof(uint64_t), sizeof(ptr)) < 0) {
                return -EFAULT;
            }
            if (ptr == 0) {
                break;
            }
            if (copy_str_from_user(p, argbuf[argc], ptr, sizeof(argbuf[argc])) < 0) {
                return -EFAULT;
            }
            kargv[argc] = argbuf[argc];
        }
    } else {
        strncpy(argbuf[0], path, sizeof(argbuf[0]) - 1);
        argbuf[0][sizeof(argbuf[0]) - 1] = '\0';
        kargv[0] = argbuf[0];
        argc = 1;
    }
    kargv[argc] = NULL;

    return elf_exec(p, path, kargv, argc);
}

static int64_t sys_read(struct proc *p, int fd, uint64_t buf_va, size_t count) {
    if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) {
        return -EBADF;
    }
    if (count == 0) {
        return 0;
    }

    char kbuf[256];
    ssize_t total = 0;
    while ((size_t)total < count) {
        size_t chunk = count - (size_t)total;
        if (chunk > sizeof(kbuf)) {
            chunk = sizeof(kbuf);
        }
        ssize_t n = fs_read(p->ofile[fd], kbuf, chunk);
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
        /* Interactive console, pipe, or socket returns as soon as data is available */
        if (p->ofile[fd]->type == FT_DEV || p->ofile[fd]->type == FT_PIPE ||
            p->ofile[fd]->type == FT_SOCK || (size_t)n < chunk) {
            break;
        }
    }
    return total;
}

static int64_t sys_write(struct proc *p, int fd, uint64_t buf_va, size_t count) {
    if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) {
        return -EBADF;
    }
    if (count == 0) {
        return 0;
    }

    char kbuf[256];
    ssize_t total = 0;
    while ((size_t)total < count) {
        size_t chunk = count - (size_t)total;
        if (chunk > sizeof(kbuf)) {
            chunk = sizeof(kbuf);
        }
        if (copy_from_user(p, kbuf, buf_va + (uint64_t)total, chunk) < 0) {
            return total > 0 ? total : -EFAULT;
        }
        ssize_t n = fs_write(p->ofile[fd], kbuf, chunk);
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

static bool vma_find_overlap(struct proc *p, uint64_t start, uint64_t len, uint64_t *end_out) {
    uint64_t end = start + len;
    for (int i = 0; i < MAX_VMAS; i++) {
        if (p->vmas[i].len == 0) {
            continue;
        }
        uint64_t vs = p->vmas[i].start;
        uint64_t ve = vs + p->vmas[i].len;
        if (start < ve && end > vs) {
            if (end_out) {
                *end_out = ve;
            }
            return true;
        }
    }
    return false;
}

static void vma_remove_range(struct proc *p, uint64_t start, uint64_t len) {
    uint64_t end = start + len;
    for (int i = 0; i < MAX_VMAS; i++) {
        if (p->vmas[i].len == 0) {
            continue;
        }
        uint64_t vs = p->vmas[i].start;
        uint64_t ve = vs + p->vmas[i].len;
        if (end <= vs || start >= ve) {
            continue;
        }
        if (start <= vs && end >= ve) {
            p->vmas[i].len = 0;
        } else if (start <= vs && end < ve) {
            p->vmas[i].start = end;
            p->vmas[i].len   = ve - end;
        } else if (start > vs && end >= ve) {
            p->vmas[i].len = start - vs;
        } else {
            /* Split middle: shrink left, allocate slot for right */
            p->vmas[i].len = start - vs;
            for (int j = 0; j < MAX_VMAS; j++) {
                if (p->vmas[j].len == 0) {
                    p->vmas[j].start = end;
                    p->vmas[j].len   = ve - end;
                    p->vmas[j].prot  = p->vmas[i].prot;
                    break;
                }
            }
        }
    }
}

static int64_t sys_brk(struct proc *p, uint64_t new_brk) {
    if (new_brk == 0) {
        return (int64_t)p->brk_end;
    }
    if (new_brk < p->brk_start || new_brk >= USER_MMAP_BASE) {
        return (int64_t)p->brk_end;
    }

    uint64_t old_pg = ALIGN_UP(p->brk_end, PAGE_SIZE);
    uint64_t new_pg = ALIGN_UP(new_brk, PAGE_SIZE);

    if (new_pg > old_pg) {
        for (uint64_t va = old_pg; va < new_pg; va += PAGE_SIZE) {
            void *pg = palloc_zero();
            if (!pg) {
                for (uint64_t u = old_pg; u < va; u += PAGE_SIZE) {
                    mmu_unmap_user_page(p->pagetable, u);
                }
                return (int64_t)p->brk_end;
            }
            if (mmu_map_user_page(p->pagetable, va, VIRT_TO_PHYS(pg), MMU_USER_RW) < 0) {
                pfree(pg);
                for (uint64_t u = old_pg; u < va; u += PAGE_SIZE) {
                    mmu_unmap_user_page(p->pagetable, u);
                }
                return (int64_t)p->brk_end;
            }
        }
        tlb_flush_all();
    } else if (new_pg < old_pg) {
        for (uint64_t va = new_pg; va < old_pg; va += PAGE_SIZE) {
            mmu_unmap_user_page(p->pagetable, va);
        }
    }

    p->brk_end = new_brk;
    return (int64_t)p->brk_end;
}

static int64_t sys_mmap(struct proc *p, uint64_t addr, uint64_t length,
                        uint32_t prot, uint32_t flags) {
    if (length == 0 || length > (USER_MMAP_LIMIT - USER_MMAP_BASE)) {
        return -EINVAL;
    }
    uint64_t len = ALIGN_UP(length, PAGE_SIZE);
    if (len == 0 || len > (USER_MMAP_LIMIT - USER_MMAP_BASE)) {
        return -ENOMEM;
    }

    uint64_t va = 0;
    if (addr != 0 && (flags & MAP_FIXED)) {
        if ((addr & (PAGE_SIZE - 1UL)) != 0 ||
            addr < USER_VA_MIN ||
            addr + len < addr ||
            addr + len > USER_STACK_GUARD) {
            return -EINVAL;
        }
        va = addr;
        for (uint64_t cur = va; cur < va + len; cur += PAGE_SIZE) {
            mmu_unmap_user_page(p->pagetable, cur);
        }
        vma_remove_range(p, va, len);
    } else {
        if (p->mmap_next >= USER_MMAP_BASE &&
            p->mmap_next + len >= p->mmap_next &&
            p->mmap_next + len <= USER_MMAP_LIMIT &&
            !vma_find_overlap(p, p->mmap_next, len, NULL)) {
            va = p->mmap_next;
        } else {
            uint64_t cand = USER_MMAP_BASE;
            while (cand + len >= cand && cand + len <= USER_MMAP_LIMIT) {
                uint64_t next_end = 0;
                if (!vma_find_overlap(p, cand, len, &next_end)) {
                    va = cand;
                    break;
                }
                cand = ALIGN_UP(next_end, PAGE_SIZE);
            }
        }
        if (va == 0) {
            return -ENOMEM;
        }
    }

    int slot = -1;
    for (int i = 0; i < MAX_VMAS; i++) {
        if (p->vmas[i].len == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return -ENOMEM;
    }

    uint32_t mflags = (prot & PROT_WRITE) ? MMU_USER_RW : MMU_USER_RO;
    if (prot & PROT_EXEC) {
        mflags |= MMU_USER_X;
    }

    for (uint64_t cur = va; cur < va + len; cur += PAGE_SIZE) {
        void *pg = palloc_zero();
        if (!pg) {
            for (uint64_t u = va; u < cur; u += PAGE_SIZE) {
                mmu_unmap_user_page(p->pagetable, u);
            }
            return -ENOMEM;
        }
        if (mmu_map_user_page(p->pagetable, cur, VIRT_TO_PHYS(pg), mflags) < 0) {
            pfree(pg);
            for (uint64_t u = va; u < cur; u += PAGE_SIZE) {
                mmu_unmap_user_page(p->pagetable, u);
            }
            return -ENOMEM;
        }
    }

    p->vmas[slot].start = va;
    p->vmas[slot].len   = len;
    p->vmas[slot].prot  = prot;
    if (va == p->mmap_next) {
        p->mmap_next = va + len;
    }

    tlb_flush_all();
    return (int64_t)va;
}

static int64_t sys_munmap(struct proc *p, uint64_t addr, uint64_t length) {
    if ((addr & (PAGE_SIZE - 1UL)) != 0 || length == 0 ||
        addr < USER_VA_MIN || addr >= USER_VA_LIMIT) {
        return -EINVAL;
    }
    uint64_t len = ALIGN_UP(length, PAGE_SIZE);
    if (len == 0 || addr + len < addr || addr + len > USER_VA_LIMIT) {
        return -EINVAL;
    }
    if (addr <= USER_SIGTRAMP_VA && addr + len > USER_SIGTRAMP_VA) {
        return -EINVAL;
    }

    for (uint64_t va = addr; va < addr + len; va += PAGE_SIZE) {
        mmu_unmap_user_page(p->pagetable, va);
    }
    vma_remove_range(p, addr, len);
    if (addr >= USER_MMAP_BASE && addr + len == p->mmap_next) {
        p->mmap_next = addr;
    }
    return 0;
}

void syscall_dispatch(struct trap_frame *tf) {
    struct proc *p = proc_current();
    uint64_t num = tf->x[8];
    uint64_t a0  = tf->x[0];
    uint64_t a1  = tf->x[1];
    uint64_t a2  = tf->x[2];
    uint64_t a3  = tf->x[3];
    int64_t  ret = -ENOSYS;

    switch (num) {
    case SYS_EXIT:
        proc_exit((int)a0);
        break;

    case SYS_FORK:
        ret = proc_fork(tf);
        break;

    case SYS_EXEC: {
        int64_t rc = sys_exec(p, a0, a1);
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
        proc_sleep_ticks(ticks);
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
        struct file *f = fs_open(p->cwd, path, (uint32_t)a1, &err);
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

    case SYS_CLOSE: {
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

    case SYS_STAT: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        struct malix_stat st;
        int rc = fs_stat_path(p->cwd, path, &st);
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
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) {
            ret = -EBADF;
            break;
        }
        struct malix_dirent de;
        int rc = fs_readdir_idx(p->ofile[fd], (uint32_t)a1, &de);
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
        ret = fs_mkdir(p->cwd, path);
        break;
    }

    case SYS_UNLINK: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = fs_unlink(p->cwd, path);
        break;
    }

    case SYS_CHDIR: {
        char path[PATH_MAX];
        if (copy_str_from_user(p, path, a0, sizeof(path)) < 0) {
            ret = -EFAULT;
            break;
        }
        struct inode *in = fs_resolve(p->cwd, path);
        if (!in) {
            ret = -ENOENT;
            break;
        }
        if (in->type != FT_DIR) {
            fs_inode_put(in);
            ret = -ENOTDIR;
            break;
        }
        if (p->cwd) {
            fs_inode_put(p->cwd);
        }
        p->cwd = in;
        ret = 0;
        break;
    }

    case SYS_GETCWD: {
        char buf[PATH_MAX];
        size_t sz = (size_t)a1;
        if (sz > sizeof(buf)) {
            sz = sizeof(buf);
        }
        int rc = fs_get_path(p->cwd, buf, sz);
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
        if (oldfd < 0 || oldfd >= NOFILE || !p->ofile[oldfd] ||
            newfd < 0 || newfd >= NOFILE) {
            ret = -EBADF;
            break;
        }
        if (oldfd == newfd) {
            ret = newfd;
            break;
        }
        if (p->ofile[newfd]) {
            fs_close(p->ofile[newfd]);
        }
        p->ofile[newfd] = fs_file_dup(p->ofile[oldfd]);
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
        fds[0] = proc_alloc_fd(p, rf);
        if (fds[0] < 0) {
            fs_close(rf);
            fs_close(wf);
            ret = fds[0];
            break;
        }
        fds[1] = proc_alloc_fd(p, wf);
        if (fds[1] < 0) {
            fs_close(rf);
            p->ofile[fds[0]] = NULL;
            fs_close(wf);
            ret = fds[1];
            break;
        }
        if (copy_to_user(p, a0, fds, sizeof(fds)) < 0) {
            fs_close(rf);
            fs_close(wf);
            p->ofile[fds[0]] = NULL;
            p->ofile[fds[1]] = NULL;
            ret = -EFAULT;
            break;
        }
        ret = 0;
        break;
    }

    case SYS_BRK:
        ret = sys_brk(p, a0);
        break;

    case SYS_MMAP:
        ret = sys_mmap(p, a0, a1, (uint32_t)a2, (uint32_t)a3);
        break;

    case SYS_MUNMAP:
        ret = sys_munmap(p, a0, a1);
        break;

    case SYS_KILL:
        ret = proc_kill((pid_t)a0, (int)a1);
        break;

    case SYS_SIGACTION: {
        int sig = (int)a0;
        uint64_t handler = a1;
        if (sig <= 0 || sig >= NSIG || sig == SIGKILL) {
            ret = -EINVAL;
            break;
        }
        uint64_t old = p->sig_handlers[sig];
        p->sig_handlers[sig] = handler;
        ret = (int64_t)old;
        break;
    }

    case SYS_SIGRETURN:
        proc_sigreturn(tf);
        return;

    case SYS_TCSETPGRP:
        proc_set_fg_pid((pid_t)a0);
        ret = 0;
        break;

    case SYS_IOCTL: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd]) {
            ret = -EBADF;
            break;
        }
        ret = fs_ioctl(p->ofile[fd], (uint32_t)a1, a2);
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
        struct malix_procinfo info[NPROC];
        int count = proc_list(info, max);
        if (count > 0 && copy_to_user(p, a0, info, (size_t)count * sizeof(info[0])) < 0) {
            ret = -EFAULT;
            break;
        }
        ret = count;
        break;
    }

    case SYS_MEMINFO: {
        struct malix_meminfo mi;
        mi.page_size   = PAGE_SIZE;
        mi.total_pages = mm_total_pages();
        mi.free_pages  = mm_free_pages();
        mi.total_bytes = mi.total_pages * PAGE_SIZE;
        mi.free_bytes  = mi.free_pages * PAGE_SIZE;
        ret = copy_to_user(p, a0, &mi, sizeof(mi)) < 0 ? -EFAULT : 0;
        break;
    }

    case SYS_UPTIME:
        ret = (int64_t)timer_uptime_ms();
        break;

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
        int fd = proc_alloc_fd(p, f);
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
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd] || p->ofile[fd]->type != FT_SOCK) {
            ret = -EBADF;
            break;
        }
        ret = sock_bind(p->ofile[fd]->sock, (uint32_t)a1, (uint16_t)a2);
        break;
    }

    case SYS_LISTEN: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd] || p->ofile[fd]->type != FT_SOCK) {
            ret = -EBADF;
            break;
        }
        ret = sock_listen(p->ofile[fd]->sock, (int)a1);
        break;
    }

    case SYS_ACCEPT: {
        int fd = (int)a0;
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd] || p->ofile[fd]->type != FT_SOCK) {
            ret = -EBADF;
            break;
        }
        uint32_t pip = 0;
        uint16_t pport = 0;
        int err = 0;
        struct socket *cs = sock_accept(p->ofile[fd]->sock, &pip, &pport, &err);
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
        int cfd = proc_alloc_fd(p, cf);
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
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd] || p->ofile[fd]->type != FT_SOCK) {
            ret = -EBADF;
            break;
        }
        ret = sock_connect(p->ofile[fd]->sock, (uint32_t)a1, (uint16_t)a2);
        break;
    }

    case SYS_SEND:
        ret = sys_write(p, (int)a0, a1, (size_t)a2);
        break;

    case SYS_RECV:
        ret = sys_read(p, (int)a0, a1, (size_t)a2);
        break;

    case SYS_PING: {
        uint32_t rtt = 0;
        int rc = net_ping((uint32_t)a0, (uint16_t)a1, &rtt);
        ret = (rc < 0) ? rc : (int64_t)rtt;
        break;
    }

    case SYS_REBOOT:
        if (a0 == MALIX_REBOOT_POWEROFF) {
            psci_poweroff();
        } else if (a0 == MALIX_REBOOT_RESTART) {
            psci_reboot();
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
