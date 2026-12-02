#include "proc.h"
#include "arch.h"
#include "elf.h"
#include "kprintf.h"
#include "kstring.h"
#include "mmu.h"
#include "syscall.h"
#include "timer.h"

static struct proc procs[NPROC];
static uint8_t     kstacks[NPROC][KSTACK_SIZE] __attribute__((aligned(4096)));

static struct context sched_ctx;
static struct proc   *current_proc;
static pid_t          next_pid = 1;
static int            rr_cursor = 0;
static pid_t          console_fg_pid = 0;

void proc_init(void) {
    memset(procs, 0, sizeof(procs));
    current_proc = NULL;
    next_pid = 1;
    rr_cursor = 0;
    console_fg_pid = 0;
}

void proc_set_fg_pid(pid_t pid) {
    console_fg_pid = pid;
}

pid_t proc_get_fg_pid(void) {
    return console_fg_pid;
}

static struct proc *alloc_proc(void) {
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state == PSTATE_UNUSED) {
            struct proc *p = &procs[i];
            memset(p, 0, sizeof(*p));
            p->pid = next_pid++;
            p->kstack_top = (uintptr_t)&kstacks[i][KSTACK_SIZE];
            p->tf = (struct trap_frame *)(p->kstack_top - sizeof(struct trap_frame));
            return p;
        }
    }
    return NULL;
}

struct proc *proc_current(void) {
    return current_proc;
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
    p->ctx.x30 = (uint64_t)trapret;
    p->state   = PSTATE_RUNNABLE;
}

void proc_scheduler(void) {
    for (;;) {
        bool ran = false;
        for (int i = 0; i < NPROC; i++) {
            int idx = (rr_cursor + i) % NPROC;
            struct proc *p = &procs[idx];
            if (p->state != PSTATE_RUNNABLE) {
                continue;
            }
            rr_cursor = (idx + 1) % NPROC;
            current_proc = p;
            p->state = PSTATE_RUNNING;
            mmu_switch(p->pagetable);
            fp_restore(&p->fp);

            swtch(&sched_ctx, &p->ctx);

            fp_save(&p->fp);
            current_proc = NULL;
            mmu_switch(mmu_kernel_pt());
            ran = true;
        }
        if (!ran) {
            /* No runnable process: wait for timer or UART interrupt */
            irq_enable();
            cpu_wfi();
            irq_disable();
        }
    }
}

void proc_yield(void) {
    struct proc *p = current_proc;
    if (!p) {
        return;
    }
    p->state = PSTATE_RUNNABLE;
    swtch(&p->ctx, &sched_ctx);
}

void proc_sleep(void *chan) {
    struct proc *p = current_proc;
    if (!p) {
        return;
    }
    p->sleep_chan = chan;
    p->state = PSTATE_SLEEPING;
    swtch(&p->ctx, &sched_ctx);
}

void proc_sleep_ticks(uint64_t ticks) {
    struct proc *p = current_proc;
    if (!p || ticks == 0 || p->sig_pending != 0) {
        return;
    }
    p->wake_tick = timer_ticks() + ticks;
    p->sleep_chan = NULL;
    p->state = PSTATE_SLEEPING;
    swtch(&p->ctx, &sched_ctx);
}

void proc_wakeup(void *chan) {
    if (!chan) {
        return;
    }
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state == PSTATE_SLEEPING && procs[i].sleep_chan == chan) {
            procs[i].sleep_chan = NULL;
            procs[i].state = PSTATE_RUNNABLE;
        }
    }
}

void proc_tick(void) {
    uint64_t now = timer_ticks();
    if (current_proc) {
        current_proc->ticks++;
    }
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state == PSTATE_SLEEPING &&
            procs[i].wake_tick != 0 &&
            now >= procs[i].wake_tick) {
            procs[i].wake_tick = 0;
            procs[i].sleep_chan = NULL;
            procs[i].state = PSTATE_RUNNABLE;
        }
    }
}

pid_t proc_fork(struct trap_frame *tf) {
    struct proc *parent = current_proc;
    struct proc *child = alloc_proc();
    if (!child) {
        return -EAGAIN;
    }

    uint64_t *pt = mmu_create_user_pt();
    if (!pt) {
        child->state = PSTATE_UNUSED;
        return -ENOMEM;
    }
    int rc = mmu_copy_user_space(pt, parent->pagetable);
    if (rc < 0) {
        mmu_destroy_user_pt(pt);
        child->state = PSTATE_UNUSED;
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
    child->ctx.x30 = (uint64_t)trapret;
    child->state   = PSTATE_RUNNABLE;

    return child->pid;
}

void proc_exit(int code) {
    struct proc *p = current_proc;
    if (!p || p->pid == 1) {
        kpanic("init process exited (code=%d)", code);
    }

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

    /* Reparent any children to PID 1 (init) */
    struct proc *initp = NULL;
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state != PSTATE_UNUSED && procs[i].pid == 1) {
            initp = &procs[i];
            break;
        }
    }
    bool notify_init = false;
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state != PSTATE_UNUSED && procs[i].ppid == p->pid) {
            procs[i].ppid = 1;
            if (procs[i].state == PSTATE_ZOMBIE) {
                notify_init = true;
            }
        }
    }
    if (notify_init && initp) {
        proc_wakeup(initp);
    }

    if (console_fg_pid == p->pid) {
        console_fg_pid = 0;
    }

    /* Wake parent waiting in waitpid and notify via SIGCHLD */
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state != PSTATE_UNUSED && procs[i].pid == p->ppid) {
            if (procs[i].sig_handlers[SIGCHLD] != (uint64_t)(uintptr_t)SIG_DFL &&
                procs[i].sig_handlers[SIGCHLD] != (uint64_t)(uintptr_t)SIG_IGN) {
                procs[i].sig_pending |= (1U << SIGCHLD);
            }
            proc_wakeup(&procs[i]);
            break;
        }
    }

    p->exit_code = code;
    p->state = PSTATE_ZOMBIE;

    mmu_switch(mmu_kernel_pt());
    swtch(&p->ctx, &sched_ctx);

    kpanic("proc_exit: zombie resumed");
}

pid_t proc_waitpid(pid_t pid, int *status_out, int options) {
    struct proc *cur = current_proc;
    for (;;) {
        bool has_child = false;
        for (int i = 0; i < NPROC; i++) {
            struct proc *c = &procs[i];
            if (c->state == PSTATE_UNUSED || c->ppid != cur->pid) {
                continue;
            }
            if (pid > 0 && c->pid != pid) {
                continue;
            }
            has_child = true;
            if (c->state == PSTATE_ZOMBIE) {
                pid_t cpid = c->pid;
                int code = c->exit_code;
                mmu_destroy_user_pt(c->pagetable);
                memset(c, 0, sizeof(*c));
                if (status_out) {
                    *status_out = code;
                }
                return cpid;
            }
        }
        if (!has_child) {
            return -ECHILD;
        }
        if (options & WNOHANG) {
            return 0;
        }
        if (cur->sig_pending != 0) {
            return -EINTR;
        }
        proc_sleep(cur);
    }
}

int proc_kill(pid_t pid, int sig) {
    if (sig <= 0 || sig >= NSIG) {
        return -EINVAL;
    }
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = &procs[i];
        if (p->state == PSTATE_UNUSED || p->pid != pid) {
            continue;
        }
        if (p->pid == 1 && sig == SIGKILL) {
            return -EPERM;
        }
        if (p->state == PSTATE_ZOMBIE) {
            return 0;
        }
        p->sig_pending |= (1U << (uint32_t)sig);
        if (p->state == PSTATE_SLEEPING) {
            p->sleep_chan = NULL;
            p->wake_tick = 0;
            p->state = PSTATE_RUNNABLE;
        }
        return 0;
    }
    return -ESRCH;
}

void proc_check_signals(struct trap_frame *tf) {
    struct proc *p = current_proc;
    if (!p || p->sig_pending == 0) {
        return;
    }

    /* Always deliver SIGKILL first if pending */
    if (p->sig_pending & (1U << SIGKILL)) {
        p->sig_pending &= ~(1U << SIGKILL);
        proc_exit(128 + SIGKILL);
    }

    for (int sig = 1; sig < NSIG; sig++) {
        uint32_t bit = 1U << (uint32_t)sig;
        if (!(p->sig_pending & bit)) {
            continue;
        }
        p->sig_pending &= ~bit;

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
    struct proc *p = current_proc;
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
    for (int i = 0; i < NPROC && count < max_count; i++) {
        if (procs[i].state == PSTATE_UNUSED) {
            continue;
        }
        out[count].pid   = procs[i].pid;
        out[count].ppid  = procs[i].ppid;
        out[count].state = procs[i].state;
        out[count].ticks = procs[i].ticks;
        strncpy(out[count].name, procs[i].name, PROC_NAME_MAX - 1);
        out[count].name[PROC_NAME_MAX - 1] = '\0';
        count++;
    }
    return count;
}
