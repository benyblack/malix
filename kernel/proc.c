#include "proc.h"
#include "arch.h"
#include "elf.h"
#include "kprintf.h"
#include "kstring.h"
#include "mmu.h"
#include "pagecache.h"
#include "smp.h"
#include "spinlock.h"
#include "syscall.h"
#include "timer.h"

/* Internal process state for a slot being initialized in fork/spawn
 * (deliberately outside the public PSTATE_* range) */
#define PSTATE_EMBRYO 32U

static struct spinlock proc_lock = SPINLOCK_INIT;
static struct proc     procs[NPROC];
static uint8_t         kstacks[NPROC][KSTACK_SIZE] __attribute__((aligned(4096)));

static pid_t           next_pid = 1;
static int             rr_cursor = 0;

/* Controlling terminal (the console): session that owns it + foreground pgrp */
struct tty_state {
    pid_t session;
    pid_t fg_pgrp;
};
static struct tty_state console_tty;

void proc_init(void) {
    spin_init(&proc_lock);
    memset(procs, 0, sizeof(procs));
    next_pid = 1;
    rr_cursor = 0;
    console_tty.session = 0;
    console_tty.fg_pgrp = 0;
}

void forkret_c(void) {
    /* Scheduler held proc_lock across swtch() into this new process */
    spin_unlock(&proc_lock);
}

static struct proc *alloc_proc(void) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state == PSTATE_UNUSED) {
            struct proc *p = &procs[i];
            memset(p, 0, sizeof(*p));
            p->state = PSTATE_EMBRYO;
            p->pid = next_pid++;
            p->kstack_top = (uintptr_t)&kstacks[i][KSTACK_SIZE];
            p->tf = (struct trap_frame *)(p->kstack_top - sizeof(struct trap_frame));
            spin_unlock_irqrestore(&proc_lock, daif);
            return p;
        }
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    return NULL;
}

struct proc *proc_current(void) {
    return smp_cpu()->current;
}

int proc_alloc_fd(struct proc *p, struct file *f) {
    for (int fd = 0; fd < NOFILE; fd++) {
        if (!p->ofile[fd]) {
            p->ofile[fd] = f;
            return fd;
        }
    }
    return -EMFILE;
}

/* --- Controlling terminal --- */

bool tty_is_console_file(struct file *f) {
    if (!f || f->type != FT_DEV || !f->inode || !f->inode->dev) {
        return false;
    }
    return strcmp(f->inode->name, "console") == 0 || strcmp(f->inode->name, "tty") == 0;
}

int sys_setsid_impl(struct proc *p) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state != PSTATE_UNUSED && procs[i].state != PSTATE_EMBRYO &&
            procs[i].pgrp == p->pid) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return -EPERM; /* caller is a process group leader */
        }
    }
    p->sid  = p->pid;
    p->pgrp = p->pid;
    /* Claim the console as this session's controlling terminal */
    console_tty.session = p->sid;
    console_tty.fg_pgrp = p->pgrp;
    spin_unlock_irqrestore(&proc_lock, daif);
    return 0;
}

int sys_setpgid_impl(struct proc *p, pid_t pid, pid_t pgid) {
    if (pid < 0 || pgid < 0) {
        return -EINVAL;
    }
    struct proc *target = (pid == 0) ? p : NULL;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    if (!target) {
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = &procs[i];
            if (q->state != PSTATE_UNUSED && q->state != PSTATE_EMBRYO && q->pid == pid) {
                target = q;
                break;
            }
        }
    }
    if (!target) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -ESRCH;
    }
    if (target != p && target->ppid != p->pid) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -ESRCH;
    }
    if (target->sid != p->sid) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -EPERM; /* must stay in the caller's session */
    }
    if (target->state == PSTATE_ZOMBIE) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -ESRCH;
    }
    if (pgid == 0 || pgid == target->pid) {
        target->pgrp = target->pid; /* create/join own group */
    } else {
        /* pgid must name an existing group within the same session */
        bool found = false;
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = &procs[i];
            if (q->state != PSTATE_UNUSED && q->state != PSTATE_EMBRYO &&
                q->pgrp == pgid && q->sid == target->sid) {
                found = true;
                break;
            }
        }
        if (!found) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return -EPERM;
        }
        target->pgrp = pgid;
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    return 0;
}

static pid_t pgid_of_impl(pid_t pid, pid_t fallback) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    pid_t res = fallback;
    if (pid == 0) {
        res = fallback;
    } else {
        res = -ESRCH;
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = &procs[i];
            if (q->state != PSTATE_UNUSED && q->state != PSTATE_EMBRYO && q->pid == pid) {
                res = q->pgrp;
                break;
            }
        }
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    return res;
}

pid_t sys_getpgid_impl(struct proc *p, pid_t pid) {
    return pgid_of_impl(pid, p->pgrp);
}

pid_t sys_getpgrp_impl(struct proc *p) {
    return p->pgrp;
}

static pid_t sid_of_impl(pid_t pid, pid_t fallback) {
    if (pid == 0) {
        return fallback;
    }
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    pid_t res = -ESRCH;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = &procs[i];
        if (q->state != PSTATE_UNUSED && q->state != PSTATE_EMBRYO && q->pid == pid) {
            res = q->sid;
            break;
        }
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    return res;
}

pid_t sys_getsid_impl(struct proc *p, pid_t pid) {
    return sid_of_impl(pid, p->sid);
}

int tty_tcsetpgrp(struct proc *p, int fd, pid_t pgrp) {
    if (fd < 0 || fd >= NOFILE || !p->ofile[fd] || !tty_is_console_file(p->ofile[fd])) {
        return -ENOTTY;
    }
    if (pgrp <= 0) {
        return -EINVAL;
    }
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    /* The new foreground group must belong to the caller's session */
    bool in_session = false;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = &procs[i];
        if (q->state != PSTATE_UNUSED && q->state != PSTATE_EMBRYO &&
            q->pgrp == pgrp && q->sid == p->sid) {
            in_session = true;
            break;
        }
    }
    if (!in_session) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -EPERM;
    }
    console_tty.fg_pgrp = pgrp;
    spin_unlock_irqrestore(&proc_lock, daif);
    return 0;
}

pid_t tty_tcgetpgrp(struct proc *p, int fd) {
    if (fd < 0 || fd >= NOFILE || !p->ofile[fd] || !tty_is_console_file(p->ofile[fd])) {
        return -ENOTTY;
    }
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    pid_t fg = console_tty.fg_pgrp;
    spin_unlock_irqrestore(&proc_lock, daif);
    return fg;
}

/* Deliver a signal to every member of the terminal's foreground group */
void tty_signal_fg_pgrp(int sig) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    pid_t fg = console_tty.fg_pgrp;
    bool woke = false;
    if (fg > 0) {
        for (int i = 0; i < NPROC; i++) {
            struct proc *p = &procs[i];
            if (p->state == PSTATE_UNUSED || p->state == PSTATE_EMBRYO ||
                p->pgrp != fg) {
                continue;
            }
            if (p->sig_handlers[sig] != (uint64_t)(uintptr_t)SIG_IGN) {
                p->sig_pending |= (1ULL << (uint32_t)sig);
                if (p->state == PSTATE_SLEEPING) {
                    p->sleep_chan = NULL;
                    p->wake_tick = 0;
                    p->state = PSTATE_RUNNABLE;
                    woke = true;
                }
            }
        }
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    if (woke) {
        smp_wakeup_others();
    }
}

/* True when a process would read the tty from a background group */
bool tty_background_reader(struct proc *p) {
    if (!p || p->sid == 0) {
        return false;
    }
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    bool bg = console_tty.session == p->sid && console_tty.fg_pgrp != 0 &&
              p->pgrp != console_tty.fg_pgrp;
    spin_unlock_irqrestore(&proc_lock, daif);
    return bg;
}

/* True when a session owns the console and has a foreground group */
bool tty_has_foreground(void) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    bool has = console_tty.session != 0 && console_tty.fg_pgrp != 0;
    spin_unlock_irqrestore(&proc_lock, daif);
    return has;
}

/* --- Scheduler & process lifecycle --- */

void proc_spawn_init(const char *path) {
    struct proc *p = alloc_proc();
    if (!p) {
        kpanic("proc_spawn_init: no proc slot");
    }
    p->ppid = 0;
    p->pgrp = p->pid; /* init is its own session/group leader */
    p->sid  = p->pid;
    p->cwd = fs_inode_get(fs_root());
    p->ofile[0] = fs_open_console(O_RDONLY);
    p->ofile[1] = fs_open_console(O_WRONLY);
    p->ofile[2] = fs_open_console(O_WRONLY);
    if (!p->ofile[0] || !p->ofile[1] || !p->ofile[2]) {
        kpanic("proc_spawn_init: failed to open console");
    }

    char *argv[2] = { (char *)path, NULL };
    int rc = elf_exec(p, path, argv, 1, NULL, 0);
    if (rc < 0) {
        kpanic("proc_spawn_init: failed to load %s (err=%d)", path, rc);
    }

    memset(&p->ctx, 0, sizeof(p->ctx));
    p->ctx.sp  = (uint64_t)p->tf;
    p->ctx.x30 = (uint64_t)forkret_tramp;

    uint64_t daif = spin_lock_irqsave(&proc_lock);
    p->state = PSTATE_RUNNABLE;
    spin_unlock_irqrestore(&proc_lock, daif);
    smp_wakeup_others();
}

void proc_scheduler(void) {
    struct cpu *c = smp_cpu();
    irq_disable();

    for (;;) {
        struct proc *chosen = NULL;

        spin_lock(&proc_lock);
        for (int i = 0; i < NPROC; i++) {
            int idx = (rr_cursor + i) % NPROC;
            if (procs[idx].state == PSTATE_RUNNABLE) {
                rr_cursor = (idx + 1) % NPROC;
                chosen = &procs[idx];
                chosen->state = PSTATE_RUNNING;
                chosen->cpu_id = c->id;
                c->current = chosen;
                break;
            }
        }

        if (chosen) {
            mmu_switch(chosen->pagetable);
            fp_restore(&chosen->fp);

            /* Keep proc_lock held across swtch(); resumed process releases it */
            swtch(&c->sched_ctx, &chosen->ctx);

            /* Returned from process with proc_lock held */
            fp_save(&chosen->fp);
            c->current = NULL;
            mmu_switch(mmu_kernel_pt());
            spin_unlock(&proc_lock);
        } else {
            spin_unlock(&proc_lock);
            /* No runnable process: wait for timer, UART, or SGI interrupt */
            irq_enable();
            cpu_wfi();
            irq_disable();
        }
    }
}

void proc_yield(void) {
    struct proc *p = proc_current();
    if (!p) {
        return;
    }
    spin_lock(&proc_lock);
    p->state = PSTATE_RUNNABLE;
    swtch(&p->ctx, &smp_cpu()->sched_ctx);
    spin_unlock(&proc_lock);
}

void proc_sleep_unlock(void *chan, struct spinlock *lk) {
    struct proc *p = proc_current();
    if (!p) {
        return;
    }
    if (lk != &proc_lock) {
        spin_lock(&proc_lock);
        if (lk) {
            spin_unlock(lk);
        }
    }

    p->sleep_chan = chan;
    p->state = PSTATE_SLEEPING;
    swtch(&p->ctx, &smp_cpu()->sched_ctx);
    p->sleep_chan = NULL;

    if (lk != &proc_lock) {
        spin_unlock(&proc_lock);
        if (lk) {
            spin_lock(lk);
        }
    }
}

void proc_sleep(void *chan) {
    proc_sleep_unlock(chan, NULL);
}

void proc_sleep_ticks(uint64_t ticks) {
    struct proc *p = proc_current();
    if (!p || ticks == 0) {
        return;
    }
    spin_lock(&proc_lock);
    if (sig_actionable_mask(p) != 0) {
        spin_unlock(&proc_lock);
        return;
    }
    p->wake_tick = timer_ticks() + ticks;
    p->sleep_chan = NULL;
    p->state = PSTATE_SLEEPING;
    swtch(&p->ctx, &smp_cpu()->sched_ctx);
    p->wake_tick = 0;
    spin_unlock(&proc_lock);
}

static bool proc_wakeup_locked(void *chan) {
    if (!chan) {
        return false;
    }
    bool woke = false;
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state == PSTATE_SLEEPING && procs[i].sleep_chan == chan) {
            procs[i].sleep_chan = NULL;
            procs[i].state = PSTATE_RUNNABLE;
            woke = true;
        }
    }
    return woke;
}

void proc_wakeup(void *chan) {
    if (!chan) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    bool woke = proc_wakeup_locked(chan);
    spin_unlock_irqrestore(&proc_lock, daif);
    if (woke) {
        smp_wakeup_others();
    }
}

void proc_tick(void) {
    struct proc *cur = proc_current();
    if (cur) {
        cur->ticks++;
    }
    if (smp_cpu_id() != 0) {
        return;
    }

    uint64_t now = timer_ticks();
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state == PSTATE_SLEEPING &&
            procs[i].wake_tick != 0 &&
            now >= procs[i].wake_tick) {
            procs[i].wake_tick = 0;
            procs[i].sleep_chan = NULL;
            procs[i].state = PSTATE_RUNNABLE;
            woke = true;
        }
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    if (woke) {
        smp_wakeup_others();
    }
}

pid_t proc_fork(struct trap_frame *tf) {
    struct proc *parent = proc_current();
    struct proc *child = alloc_proc();
    if (!child) {
        return -EAGAIN;
    }

    uint64_t *pt = mmu_create_user_pt();
    if (!pt) {
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        child->state = PSTATE_UNUSED;
        spin_unlock_irqrestore(&proc_lock, daif);
        return -ENOMEM;
    }
    int rc = mmu_copy_user_space(pt, parent->pagetable);
    if (rc < 0) {
        mmu_destroy_user_pt(pt); /* ref-aware per-PTE release */
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        child->state = PSTATE_UNUSED;
        spin_unlock_irqrestore(&proc_lock, daif);
        return rc;
    }
    rc = vm_copy_vmas(child, parent);
    if (rc < 0) {
        mmu_destroy_user_pt(pt);
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        child->state = PSTATE_UNUSED;
        spin_unlock_irqrestore(&proc_lock, daif);
        return rc;
    }

    child->pagetable = pt;
    child->brk_start = parent->brk_start;
    child->brk_end   = parent->brk_end;
    child->mmap_next = parent->mmap_next;
    child->exec_inode = parent->exec_inode ? fs_inode_get(parent->exec_inode) : NULL;
    memcpy(child->sig_handlers, parent->sig_handlers, sizeof(child->sig_handlers));
    memcpy(child->sig_act_flags, parent->sig_act_flags, sizeof(child->sig_act_flags));
    memcpy(child->sig_sa_mask, parent->sig_sa_mask, sizeof(child->sig_sa_mask));
    memcpy(child->sig_restorer, parent->sig_restorer, sizeof(child->sig_restorer));
    child->sig_pending = 0;
    child->sig_blocked = parent->sig_blocked; /* blocked mask inherited */
    child->fd_cloexec = 0;                    /* close-on-exec bits are NOT inherited */
    /* sigaltstack / robust list are cleared in the child (Linux behavior) */

    child->ppid = parent->pid;
    child->pgrp = parent->pgrp; /* fork inherits process group + session */
    child->sid  = parent->sid;
    child->abi  = parent->abi;
    child->cwd = fs_inode_get(parent->cwd);
    strncpy(child->name, parent->name, PROC_NAME_MAX - 1);
    strncpy(child->exec_path, parent->exec_path, PATH_MAX - 1);

    for (int fd = 0; fd < NOFILE; fd++) {
        if (parent->ofile[fd]) {
            child->ofile[fd] = fs_file_dup(parent->ofile[fd]);
        }
    }

    /* Duplicate trap frame and live FP/SIMD + TLS state */
    fp_save(&parent->fp);
    child->fp = parent->fp;
    *child->tf = *tf;
    child->tf->x[0] = 0;

    memset(&child->ctx, 0, sizeof(child->ctx));
    child->ctx.sp  = (uint64_t)child->tf;
    child->ctx.x30 = (uint64_t)forkret_tramp;

    pid_t cpid = child->pid;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    child->state = PSTATE_RUNNABLE;
    spin_unlock_irqrestore(&proc_lock, daif);
    smp_wakeup_others();

    return cpid;
}

/* Deliver a signal to every member of a process group (kill(-pgrp)/killpg).
 * Must be called with proc_lock held. */
static int kill_pgrp_locked(pid_t pgrp, int sig, bool *woke_out) {
    int delivered = 0;
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = &procs[i];
        if (p->state == PSTATE_UNUSED || p->state == PSTATE_EMBRYO || p->pgrp != pgrp) {
            continue;
        }
        if (p->pid == 1 && sig == SIGKILL) {
            continue;
        }
        if (p->state == PSTATE_ZOMBIE) {
            continue;
        }
        delivered++;
        if (sig == SIGCONT && p->state == PSTATE_STOPPED) {
            /* SIGCONT always resumes a stopped process */
            p->state = PSTATE_RUNNABLE;
            p->continued = true;
            /* Stop signals are superseded by the continue */
            p->sig_pending &= ~((1ULL << SIGTSTP) | (1ULL << SIGTTIN) | (1ULL << SIGTTOU));
            if (p->sig_handlers[SIGCONT] != (uint64_t)(uintptr_t)SIG_DFL &&
                p->sig_handlers[SIGCONT] != (uint64_t)(uintptr_t)SIG_IGN) {
                p->sig_pending |= (1ULL << SIGCONT);
            }
            *woke_out = true;
            continue;
        }
        if (p->sig_handlers[sig] != (uint64_t)(uintptr_t)SIG_IGN) {
            p->sig_pending |= (1ULL << (uint32_t)sig);
        }
        if (sig == SIGCONT) {
            /* DFL/IGN SIGCONT just discards pending stop signals */
            p->sig_pending &= ~((1ULL << SIGTSTP) | (1ULL << SIGTTIN) | (1ULL << SIGTTOU));
        }
        if (sig == SIGKILL && p->state == PSTATE_STOPPED) {
            /* SIGKILL must kill even stopped processes: wake them so the
             * trap-return signal check can run proc_exit */
            p->state = PSTATE_RUNNABLE;
            *woke_out = true;
        } else if (p->state == PSTATE_SLEEPING) {
            p->sleep_chan = NULL;
            p->wake_tick = 0;
            p->state = PSTATE_RUNNABLE;
            *woke_out = true;
        }
    }
    return delivered > 0 ? 0 : -ESRCH;
}

int proc_kill_pgrp(pid_t pgrp, int sig) {
    if (sig <= 0 || sig >= NSIG) {
        return -EINVAL;
    }
    if (pgrp <= 0) {
        return -EINVAL;
    }
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    int rc = kill_pgrp_locked(pgrp, sig, &woke);
    spin_unlock_irqrestore(&proc_lock, daif);
    if (woke) {
        smp_wakeup_others();
    }
    return rc;
}

int proc_kill(pid_t pid, int sig) {
    if (sig <= 0 || sig >= NSIG) {
        return -EINVAL;
    }
    if (pid == -1) {
        /* Broadcast to everyone except init and ourselves */
        bool any = false;
        bool woke = false;
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        pid_t me = proc_current() ? proc_current()->pid : 0;
        for (int i = 0; i < NPROC; i++) {
            struct proc *p = &procs[i];
            if (p->state == PSTATE_UNUSED || p->state == PSTATE_EMBRYO ||
                p->pid <= 1 || p->pid == me) {
                continue;
            }
            any = true;
            kill_pgrp_locked(p->pgrp, sig, &woke);
        }
        spin_unlock_irqrestore(&proc_lock, daif);
        if (woke) {
            smp_wakeup_others();
        }
        return any ? 0 : -ESRCH;
    }
    if (pid < 0) {
        return proc_kill_pgrp(-pid, sig);
    }

    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = &procs[i];
        if (p->state == PSTATE_UNUSED || p->state == PSTATE_EMBRYO || p->pid != pid) {
            continue;
        }
        if (p->pid == 1 && sig == SIGKILL) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return -EPERM;
        }
        if (p->state == PSTATE_ZOMBIE) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return 0;
        }
        if (sig == SIGCONT && p->state == PSTATE_STOPPED) {
            p->state = PSTATE_RUNNABLE;
            p->continued = true;
            p->sig_pending &= ~((1ULL << SIGTSTP) | (1ULL << SIGTTIN) | (1ULL << SIGTTOU));
            if (p->sig_handlers[SIGCONT] != (uint64_t)(uintptr_t)SIG_DFL &&
                p->sig_handlers[SIGCONT] != (uint64_t)(uintptr_t)SIG_IGN) {
                p->sig_pending |= (1ULL << SIGCONT);
            }
            woke = true;
        } else {
            if (p->sig_handlers[sig] != (uint64_t)(uintptr_t)SIG_IGN) {
                p->sig_pending |= (1ULL << (uint32_t)sig);
            }
            if (sig == SIGCONT) {
                p->sig_pending &= ~((1ULL << SIGTSTP) | (1ULL << SIGTTIN) | (1ULL << SIGTTOU));
            }
            if (sig == SIGKILL && p->state == PSTATE_STOPPED) {
                p->state = PSTATE_RUNNABLE;
                woke = true;
            } else if (p->state == PSTATE_SLEEPING) {
                p->sleep_chan = NULL;
                p->wake_tick = 0;
                p->state = PSTATE_RUNNABLE;
                woke = true;
            }
        }
        spin_unlock_irqrestore(&proc_lock, daif);
        if (woke) {
            smp_wakeup_others();
        }
        return 0;
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    return -ESRCH;
}

/* --- Signal masks & helpers --- */

uint64_t sig_actionable_mask(struct proc *p) {
    uint64_t mask = p->sig_pending & ~p->sig_blocked;
    for (int s = 1; s < NSIG; s++) {
        if (p->sig_handlers[s] == (uint64_t)(uintptr_t)SIG_IGN) {
            mask &= ~(1ULL << s);
        }
    }
    return mask;
}

/* True when SIGPIPE (or another signal) still has the default disposition
 * and is not blocked, i.e. an occurrence must kill the process */
bool proc_sigpipe_default(struct proc *p) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    bool fatal = p->sig_handlers[SIGPIPE] == (uint64_t)(uintptr_t)SIG_DFL &&
                 (p->sig_blocked & (1ULL << SIGPIPE)) == 0;
    spin_unlock_irqrestore(&proc_lock, daif);
    return fatal;
}

void sig_set_blocked(struct proc *p, uint64_t mask, int how) {
    if (how == 0) {        /* SIG_BLOCK */
        p->sig_blocked |= mask;
    } else if (how == 1) { /* SIG_UNBLOCK */
        p->sig_blocked &= ~mask;
    } else {               /* SIG_SETMASK */
        p->sig_blocked = mask;
    }
    /* SIGKILL/SIGSTOP can never be blocked */
    p->sig_blocked &= ~((1ULL << SIGKILL) | (1ULL << SIGSTOP));
}

int proc_close_cloexec_fds(struct proc *p) {
    int closed = 0;
    for (int fd = 0; fd < NOFILE; fd++) {
        if (p->ofile[fd] && (p->fd_cloexec & (1ULL << fd))) {
            fs_close(p->ofile[fd]);
            p->ofile[fd] = NULL;
            closed++;
        }
    }
    p->fd_cloexec = 0;
    return closed;
}

/* Is the Linux-ABI syscall in x8 restartable after a SA_RESTART handler? */
static bool sig_syscall_restartable(uint64_t nr) {
    /* read, readv, wait4, nanosleep, clock_nanosleep (aarch64 numbers) */
    return nr == 63UL || nr == 65UL || nr == 260UL || nr == 101UL || nr == 115UL;
}

/* Stop the calling process (SIGTSTP/SIGTTIN/SIGTTOU default disposition).
 * Called from the trap-return signal check: the trap frame is preserved so a
 * later SIGCONT resumes exactly where the process left off. */
static void proc_stop_self(int sig) {
    struct proc *p = proc_current();
    if (!p) {
        return;
    }
    bool woke = false;
    spin_lock(&proc_lock);
    p->state = PSTATE_STOPPED;
    p->stop_sig = (uint8_t)sig;
    p->stop_reported = false;
    p->continued = false;
    /* Notify the parent so waitpid(WUNTRACED) can return promptly */
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = &procs[i];
        if (q->state != PSTATE_UNUSED && q->state != PSTATE_EMBRYO &&
            q->pid == p->ppid) {
            if (q->sig_handlers[SIGCHLD] != (uint64_t)(uintptr_t)SIG_DFL &&
                q->sig_handlers[SIGCHLD] != (uint64_t)(uintptr_t)SIG_IGN &&
                !(q->sig_act_flags[SIGCHLD] & SA_NOCLDSTOP)) {
                q->sig_pending |= (1ULL << SIGCHLD);
            }
            woke |= proc_wakeup_locked(q);
            break;
        }
    }
    /* Keep proc_lock held across swtch(); resumed process releases it */
    swtch(&p->ctx, &smp_cpu()->sched_ctx);
    spin_unlock(&proc_lock);
    if (woke) {
        smp_wakeup_others();
    }
}

void proc_check_signals(struct trap_frame *tf) {
    struct proc *p = proc_current();
    if (!p) {
        return;
    }

    for (;;) {
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        uint64_t pending = sig_actionable_mask(p);
        if (pending == 0) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return;
        }

        /* Always deliver SIGKILL first if pending */
        if (pending & (1ULL << SIGKILL)) {
            p->sig_pending &= ~(1ULL << SIGKILL);
            spin_unlock_irqrestore(&proc_lock, daif);
            proc_exit(128 + SIGKILL);
        }

        int sig = 0;
        for (int s = 1; s < NSIG; s++) {
            uint64_t bit = 1ULL << s;
            if (pending & bit) {
                p->sig_pending &= ~bit;
                sig = s;
                break;
            }
        }
        spin_unlock_irqrestore(&proc_lock, daif);

        if (sig == 0) {
            return;
        }

        uint64_t handler = p->sig_handlers[sig];
        uint64_t flags   = p->sig_act_flags[sig];
        if (handler == (uint64_t)(uintptr_t)SIG_IGN) {
            continue;
        }
        if (handler == (uint64_t)(uintptr_t)SIG_DFL) {
            if (sig == SIGCHLD) {
                continue;
            }
            if (sig == SIGCONT) {
                continue; /* running already: nothing to resume */
            }
            if (sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU || sig == SIGSTOP) {
                proc_stop_self(sig);
                continue;
            }
            proc_exit(128 + sig);
        }

        /* Deliver to user signal handler: frame = saved trap_frame followed by
         * the mask to restore at rt_sigreturn (Linux ABI). */
        uint64_t orig_ret = tf->x[0];
        uint64_t orig_nr  = tf->x[8];
        uint64_t deliver_mask = p->sig_blocked | p->sig_sa_mask[sig];
        uint64_t new_sp = ALIGN_DOWN(tf->sp_el0 - sizeof(struct trap_frame), 16);
        if (p->abi == ABI_LINUX) {
            new_sp = ALIGN_DOWN(new_sp - 8, 16);
        }
        if (vm_ensure_mapped(p, new_sp, true) < 0 ||
            copy_to_user(p, new_sp, tf, sizeof(struct trap_frame)) < 0) {
            proc_exit(128 + SIGSEGV);
        }
        if (p->abi == ABI_LINUX) {
            if (copy_to_user(p, new_sp + sizeof(struct trap_frame),
                             &deliver_mask, sizeof(deliver_mask)) < 0) {
                proc_exit(128 + SIGSEGV);
            }
        }

        tf->sp_el0  = new_sp;
        tf->x[0]    = (uint64_t)sig;
        tf->x[1]    = 0;
        tf->x[2]    = 0;
        /* SA_RESTORER (always set by glibc) jumps back via the provided
         * stub; otherwise the shared kernel trampoline page */
        tf->x[30]   = (flags & SA_RESTORER) ? p->sig_restorer[sig] : USER_SIGTRAMP_VA;
        tf->elr_el1 = handler;

        /* Handler runs with the signal's own mask additionally blocked */
        p->sig_blocked = deliver_mask;

        /* SA_RESTART: the interrupted syscall returned -EINTR; rewind elr to
         * re-execute the svc when the handler returns. */
        if (p->abi == ABI_LINUX && (flags & SA_RESTART) &&
            orig_ret == (uint64_t)-EINTR && sig_syscall_restartable(orig_nr)) {
            tf->elr_el1 -= 4;
        }
        return;
    }
}

int proc_sigreturn(struct trap_frame *tf) {
    struct proc *p = proc_current();
    struct trap_frame saved;
    if (copy_from_user(p, &saved, tf->sp_el0, sizeof(saved)) < 0) {
        proc_exit(128 + SIGSEGV);
    }
    /* Restore the blocked mask saved below the frame at delivery (Linux ABI);
     * Malix-ABI frames carry no mask and never block signals. */
    if (p->abi == ABI_LINUX) {
        uint64_t restore_mask = 0;
        if (copy_from_user(p, &restore_mask,
                           tf->sp_el0 + sizeof(struct trap_frame),
                           sizeof(restore_mask)) < 0) {
            proc_exit(128 + SIGSEGV);
        }
        p->sig_blocked = restore_mask;
    }
    /* Preserve safe EL0t mode bits (clear privileged/DAIF bits) */
    saved.spsr_el1 &= 0xF0000000UL;
    *tf = saved;
    return 0;
}

/* Orphaned process group rule (POSIX 3.3.2.2): when a process exits, any
 * stopped process in its group whose group no longer has a member with a
 * parent in a different group of the same session gets SIGHUP+SIGCONT. */
static void notify_orphaned_pgrp_locked(struct proc *p, bool *woke_out) {
    bool orphaned = false;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = &procs[i];
        if (q->state != PSTATE_STOPPED || q->pgrp != p->pgrp || q->sid != p->sid) {
            continue;
        }
        /* Does q have a parent in a different group of this session? */
        bool has_outside_parent = false;
        for (int j = 0; j < NPROC; j++) {
            struct proc *par = &procs[j];
            if (par->state == PSTATE_UNUSED || par->state == PSTATE_EMBRYO ||
                par->pid != q->ppid) {
                continue;
            }
            if (par->sid == q->sid && par->pgrp != q->pgrp) {
                has_outside_parent = true;
            }
            break;
        }
        if (!has_outside_parent) {
            orphaned = true;
        }
    }
    if (orphaned) {
        kill_pgrp_locked(p->pgrp, SIGHUP, woke_out);
        bool w2 = false;
        kill_pgrp_locked(p->pgrp, SIGCONT, &w2);
        *woke_out |= w2;
    }
}

void proc_exit(int code) {
    struct proc *p = proc_current();
    if (!p || p->pid == 1) {
        kpanic("init process exited (code=%d)", code);
    }

    /* Release open files, address space and exec inode before proc_lock */
    for (int fd = 0; fd < NOFILE; fd++) {
        if (p->ofile[fd]) {
            fs_close(p->ofile[fd]);
            p->ofile[fd] = NULL;
        }
    }
    if (p->cwd) {
        fs_inode_put(p->cwd);
        p->cwd = NULL;
    }
    vm_destroy_mm(p);
    if (p->exec_inode) {
        struct pc_key key = { p->exec_inode->mount, p->exec_inode->ino };
        fs_inode_put(p->exec_inode);
        p->exec_inode = NULL;
        pagecache_evict_clean(key);
    }

    spin_lock(&proc_lock);

    /* Reparent any children to PID 1 (init) */
    struct proc *initp = NULL;
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state != PSTATE_UNUSED && procs[i].state != PSTATE_EMBRYO &&
            procs[i].pid == 1) {
            initp = &procs[i];
            break;
        }
    }
    bool notify_init = false;
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state != PSTATE_UNUSED && procs[i].state != PSTATE_EMBRYO &&
            procs[i].ppid == p->pid) {
            procs[i].ppid = 1;
            if (procs[i].state == PSTATE_ZOMBIE) {
                notify_init = true;
            }
        }
    }
    bool woke = false;
    if (notify_init && initp) {
        woke |= proc_wakeup_locked(initp);
    }

    if (console_tty.fg_pgrp == p->pid) {
        console_tty.fg_pgrp = 0;
    }

    /* Orphaned process group rule: resume + hang up stopped group members */
    notify_orphaned_pgrp_locked(p, &woke);

    /* SA_NOCLDWAIT / SIGCHLD-ignored: children auto-reap (no zombie, no
     * SIGCHLD) — Linux releases the slot here instead of at waitpid */
    bool auto_reap = false;
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state != PSTATE_UNUSED && procs[i].state != PSTATE_EMBRYO &&
            procs[i].pid == p->ppid) {
            auto_reap = procs[i].sig_handlers[SIGCHLD] == (uint64_t)(uintptr_t)SIG_IGN ||
                        (procs[i].sig_act_flags[SIGCHLD] & SA_NOCLDWAIT) != 0;
            if (!auto_reap &&
                procs[i].sig_handlers[SIGCHLD] != (uint64_t)(uintptr_t)SIG_DFL) {
                procs[i].sig_pending |= (1ULL << SIGCHLD);
            }
            if (!auto_reap) {
                woke |= proc_wakeup_locked(&procs[i]);
            }
            break;
        }
    }

    p->exit_code = code;
    p->state = auto_reap ? PSTATE_UNUSED : PSTATE_ZOMBIE;

    if (woke) {
        smp_wakeup_others();
    }

    /* Keep proc_lock held across swtch(); scheduler switches TTBR0 and unlocks */
    swtch(&p->ctx, &smp_cpu()->sched_ctx);

    kpanic("proc_exit: zombie resumed");
}

pid_t proc_waitpid(pid_t pid, int *status_out, int options) {
    struct proc *cur = proc_current();
    spin_lock(&proc_lock);
    for (;;) {
        bool has_child = false;
        for (int i = 0; i < NPROC; i++) {
            struct proc *c = &procs[i];
            if (c->state == PSTATE_UNUSED || c->state == PSTATE_EMBRYO ||
                c->ppid != cur->pid) {
                continue;
            }
            if (pid > 0 && c->pid != pid) {
                continue;
            }
            if (pid < -1 && c->pgrp != -pid) {
                continue;
            }
            if (pid == -1 || pid == 0) {
                /* any child (0: any in our group is subsumed by -1 here) */
            }
            has_child = true;
            if (c->state == PSTATE_ZOMBIE) {
                pid_t cpid = c->pid;
                int code = c->exit_code;
                uint64_t *pt = c->pagetable;
                struct inode *exec_in = c->exec_inode;
                memset(c, 0, sizeof(*c));
                spin_unlock(&proc_lock);

                mmu_destroy_user_pt(pt);
                if (exec_in) {
                    struct pc_key key = { exec_in->mount, exec_in->ino };
                    fs_inode_put(exec_in);
                    pagecache_evict_clean(key);
                }
                if (status_out) {
                    *status_out = code;
                }
                return cpid;
            }
            if (c->state == PSTATE_STOPPED && (options & WUNTRACED) && !c->stop_reported) {
                pid_t cpid = c->pid;
                int st = (0x7F << 8) | c->stop_sig;
                c->stop_reported = true;
                spin_unlock(&proc_lock);
                if (status_out) {
                    *status_out = st;
                }
                return cpid;
            }
            if (c->state != PSTATE_STOPPED && c->continued && (options & WCONTINUED)) {
                pid_t cpid = c->pid;
                c->continued = false;
                spin_unlock(&proc_lock);
                if (status_out) {
                    *status_out = 0xFFFF; /* WIFCONTINUED */
                }
                return cpid;
            }
        }
        if (!has_child) {
            spin_unlock(&proc_lock);
            return -ECHILD;
        }
        if (options & WNOHANG) {
            spin_unlock(&proc_lock);
            return 0;
        }
        if (sig_actionable_mask(cur) != 0) {
            spin_unlock(&proc_lock);
            return -EINTR;
        }
        proc_sleep_unlock(cur, &proc_lock);
    }
}

int proc_list(struct malix_procinfo *out, int max_count) {
    int count = 0;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NPROC && count < max_count; i++) {
        if (procs[i].state == PSTATE_UNUSED || procs[i].state == PSTATE_EMBRYO) {
            continue;
        }
        out[count].pid    = procs[i].pid;
        out[count].ppid   = procs[i].ppid;
        out[count].pgrp   = procs[i].pgrp;
        out[count].sid    = procs[i].sid;
        out[count].state  = procs[i].state;
        out[count].cpu_id = procs[i].cpu_id;
        out[count].ticks  = procs[i].ticks;
        strncpy(out[count].name, procs[i].name, PROC_NAME_MAX - 1);
        out[count].name[PROC_NAME_MAX - 1] = '\0';
        count++;
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    return count;
}
