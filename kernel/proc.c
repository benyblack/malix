#include "proc.h"
#include "arch.h"
#include "elf.h"
#include "kprintf.h"
#include "kstring.h"
#include "mmu.h"
#include "timer.h"

static struct proc procs[NPROC];
static uint8_t     kstacks[NPROC][KSTACK_SIZE] __attribute__((aligned(4096)));

static struct context sched_ctx;
static struct proc   *current_proc;
static pid_t          next_pid = 1;
static int            rr_cursor = 0;

void proc_init(void) {
    memset(procs, 0, sizeof(procs));
    current_proc = NULL;
    next_pid = 1;
    rr_cursor = 0;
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
    p->cwd = fs_root();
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

            swtch(&sched_ctx, &p->ctx);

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
    if (!p || ticks == 0) {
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
    child->ppid = parent->pid;
    child->cwd = parent->cwd;
    strncpy(child->name, parent->name, PROC_NAME_MAX - 1);

    for (int fd = 0; fd < NOFILE; fd++) {
        if (parent->ofile[fd]) {
            child->ofile[fd] = fs_file_dup(parent->ofile[fd]);
        }
    }

    /* Duplicate trap frame so child returns from fork() with 0 */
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

    /* Wake parent waiting in waitpid */
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state != PSTATE_UNUSED && procs[i].pid == p->ppid) {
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

pid_t proc_waitpid(pid_t pid, int *status_out) {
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
        proc_sleep(cur);
    }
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
