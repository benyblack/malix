#include "proc.h"
#include "arch.h"
#include "elf.h"
#include "kprintf.h"
#include "kstring.h"
#include "mmu.h"
#include "smp.h"
#include "spinlock.h"
#include "syscall.h"
#include "timer.h"

/* Internal process state for a slot being initialized in fork/spawn */
#define PSTATE_EMBRYO 5U

static struct spinlock proc_lock = SPINLOCK_INIT;
static struct proc     procs[NPROC];
static uint8_t         kstacks[NPROC][KSTACK_SIZE] __attribute__((aligned(4096)));

static pid_t           next_pid = 1;
static int             rr_cursor = 0;
static pid_t           console_fg_pid = 0;

void proc_init(void) {
    spin_init(&proc_lock);
    memset(procs, 0, sizeof(procs));
    next_pid = 1;
    rr_cursor = 0;
    console_fg_pid = 0;
}

void forkret_c(void) {
    /* Scheduler held proc_lock across swtch() into this new process */
    spin_unlock(&proc_lock);
}

void proc_set_fg_pid(pid_t pid) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    console_fg_pid = pid;
    spin_unlock_irqrestore(&proc_lock, daif);
}

pid_t proc_get_fg_pid(void) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    pid_t pid = console_fg_pid;
    spin_unlock_irqrestore(&proc_lock, daif);
    return pid;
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

void proc_spawn_init(const char *path) {
    struct proc *p = alloc_proc();
    if (!p) {
        kpanic("proc_spawn_init: no proc slot");
    }
    p->ppid = 0;
    p->cwd = fs_inode_get(fs_root());
    p->ofile[0] = fs_open_console(O_RDONLY);
    p->ofile[1] = fs_open_console(O_WRONLY);
    p->ofile[2] = fs_open_console(O_WRONLY);
    if (!p->ofile[0] || !p->ofile[1] || !p->ofile[2]) {
        kpanic("proc_spawn_init: failed to open console");
    }

    char *argv[2] = { (char *)path, NULL };
    int rc = elf_exec(p, path, argv, 1);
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
    if (p->sig_pending != 0) {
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
    memcpy(child->vmas, parent->vmas, sizeof(child->vmas));
    memcpy(child->sig_handlers, parent->sig_handlers, sizeof(child->sig_handlers));
    child->sig_pending = 0;

    child->ppid = parent->pid;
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

void proc_exit(int code) {
    struct proc *p = proc_current();
    if (!p || p->pid == 1) {
        kpanic("init process exited (code=%d)", code);
    }

    /* Release open files and cwd before acquiring proc_lock */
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

    if (console_fg_pid == p->pid) {
        console_fg_pid = 0;
    }

    /* Wake parent waiting in waitpid and notify via SIGCHLD */
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state != PSTATE_UNUSED && procs[i].state != PSTATE_EMBRYO &&
            procs[i].pid == p->ppid) {
            if (procs[i].sig_handlers[SIGCHLD] != (uint64_t)(uintptr_t)SIG_DFL &&
                procs[i].sig_handlers[SIGCHLD] != (uint64_t)(uintptr_t)SIG_IGN) {
                procs[i].sig_pending |= (1U << SIGCHLD);
            }
            woke |= proc_wakeup_locked(&procs[i]);
            break;
        }
    }

    p->exit_code = code;
    p->state = PSTATE_ZOMBIE;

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
            has_child = true;
            if (c->state == PSTATE_ZOMBIE) {
                pid_t cpid = c->pid;
                int code = c->exit_code;
                uint64_t *pt = c->pagetable;
                memset(c, 0, sizeof(*c));
                spin_unlock(&proc_lock);

                mmu_destroy_user_pt(pt);
                if (status_out) {
                    *status_out = code;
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
        if (cur->sig_pending != 0) {
            spin_unlock(&proc_lock);
            return -EINTR;
        }
        proc_sleep_unlock(cur, &proc_lock);
    }
}

int proc_kill(pid_t pid, int sig) {
    if (sig <= 0 || sig >= NSIG) {
        return -EINVAL;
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
        p->sig_pending |= (1U << (uint32_t)sig);
        if (p->state == PSTATE_SLEEPING) {
            p->sleep_chan = NULL;
            p->wake_tick = 0;
            p->state = PSTATE_RUNNABLE;
            woke = true;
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

void proc_check_signals(struct trap_frame *tf) {
    struct proc *p = proc_current();
    if (!p) {
        return;
    }

    for (;;) {
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        uint32_t pending = p->sig_pending;
        if (pending == 0) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return;
        }

        /* Always deliver SIGKILL first if pending */
        if (pending & (1U << SIGKILL)) {
            p->sig_pending &= ~(1U << SIGKILL);
            spin_unlock_irqrestore(&proc_lock, daif);
            proc_exit(128 + SIGKILL);
        }

        int sig = 0;
        for (int s = 1; s < NSIG; s++) {
            uint32_t bit = 1U << (uint32_t)s;
            if (p->sig_pending & bit) {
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
        if (handler == (uint64_t)(uintptr_t)SIG_IGN) {
            continue;
        }
        if (handler == (uint64_t)(uintptr_t)SIG_DFL) {
            if (sig == SIGCHLD) {
                continue;
            }
            proc_exit(128 + sig);
        }

        /* Deliver to user signal handler by saving trap_frame on user stack */
        uint64_t new_sp = ALIGN_DOWN(tf->sp_el0 - sizeof(struct trap_frame), 16);
        if (new_sp < USER_STACK_BASE ||
            copy_to_user(p, new_sp, tf, sizeof(struct trap_frame)) < 0) {
            proc_exit(128 + SIGSEGV);
        }

        tf->sp_el0  = new_sp;
        tf->x[0]    = (uint64_t)sig;
        tf->x[30]   = USER_SIGTRAMP_VA;
        tf->elr_el1 = handler;
        return;
    }
}

int proc_sigreturn(struct trap_frame *tf) {
    struct proc *p = proc_current();
    struct trap_frame saved;
    if (copy_from_user(p, &saved, tf->sp_el0, sizeof(saved)) < 0) {
        proc_exit(128 + SIGSEGV);
    }
    /* Preserve safe EL0t mode bits (clear privileged/DAIF bits) */
    saved.spsr_el1 &= 0xF0000000UL;
    *tf = saved;
    return 0;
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
