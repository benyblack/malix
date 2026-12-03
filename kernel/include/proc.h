#ifndef MALIX_PROC_H
#define MALIX_PROC_H

#include <malix/syscall.h>
#include <malix/types.h>
#include "fs.h"
#include "spinlock.h"
#include "trap.h"
#include "vm.h"

#define NPROC           32
#define NOFILE          64
#define KSTACK_PAGES    4
#define KSTACK_SIZE     (KSTACK_PAGES * 4096UL)

/* rt_sigaction flags (Linux values) */
#define SA_NOCLDSTOP    0x00000001UL
#define SA_NOCLDWAIT    0x00000002UL
#define SA_SIGINFO      0x00000004UL
#define SA_RESTART      0x10000000UL
#define SA_RESTORER     0x04000000UL

/* Callee-saved kernel context (must match arch/aarch64/swtch.S) */
struct context {
    uint64_t x19;
    uint64_t x20;
    uint64_t x21;
    uint64_t x22;
    uint64_t x23;
    uint64_t x24;
    uint64_t x25;
    uint64_t x26;
    uint64_t x27;
    uint64_t x28;
    uint64_t x29;
    uint64_t x30;
    uint64_t sp;
};

/* User FP/SIMD + TLS register state (must match arch/aarch64/swtch.S) */
struct fp_state {
    uint64_t q[64];     /* q0..q31 (512 bytes, offsets 0..511) */
    uint64_t fpcr;      /* offset 512 */
    uint64_t fpsr;      /* offset 520 */
    uint64_t tpidr_el0; /* offset 528 */
    uint64_t _pad;      /* offset 536 -> 544 bytes, 16-byte aligned */
} __attribute__((aligned(16)));

#define ABI_MALIX       0U
#define ABI_LINUX       1U

struct proc {
    pid_t              pid;
    pid_t              ppid;
    pid_t              pgrp;      /* process group id */
    pid_t              sid;       /* session id */
    uint32_t           state;
    uint32_t           abi;
    uint32_t           cpu_id;
    int                exit_code;
    uint8_t            stop_sig;  /* signal that stopped us (PSTATE_STOPPED) */
    bool               stop_reported; /* stop already returned by waitpid */
    bool               continued; /* resumed since last waitpid report */
    void              *sleep_chan;
    uint64_t           wake_tick;
    uint64_t           ticks;
    char               name[PROC_NAME_MAX];
    char               exec_path[PATH_MAX];
    uint64_t           clear_child_tid;

    uint64_t          *pagetable;
    uint64_t           brk_start;
    uint64_t           brk_end;
    uint64_t           mmap_next;
    struct vma        *vmas;       /* kmalloc'd array of vma_cap slots */
    uint32_t           vma_cap;    /* slots available in vmas[] */
    struct inode      *exec_inode; /* held ref on the executable (lazy ELF) */
    uint64_t           fd_cloexec; /* FD_CLOEXEC bit per fd (bit i = fd i) */

    uintptr_t          kstack_top;
    struct trap_frame *tf;
    struct context     ctx;
    struct fp_state    fp;

    uint64_t           sig_pending;
    uint64_t           sig_blocked; /* signals blocked from delivery */
    uint64_t           sig_handlers[NSIG];
    uint64_t           sig_act_flags[NSIG];
    uint64_t           sig_sa_mask[NSIG]; /* mask added while handler runs */
    uint64_t           sig_restorer[NSIG];
    uint64_t           sig_saved_blocked; /* mask saved across rt_sigsuspend */
    bool               sig_in_sigsuspend;
    uint64_t           sig_alt_sp;        /* sigaltstack registration (not used
                                           * for actual stack switching) */
    uint32_t           sig_alt_size;
    int32_t            sig_alt_flags;
    uint64_t           robust_head;
    uint32_t           robust_len;

    struct inode      *cwd;
    struct file       *ofile[NOFILE];
};

extern void swtch(struct context *old_ctx, struct context *new_ctx);
extern void forkret_tramp(void);
extern void fp_save(struct fp_state *st);
extern void fp_restore(const struct fp_state *st);

void         proc_init(void);
void         proc_spawn_init(const char *path);
struct proc *proc_current(void);
void         proc_scheduler(void) __attribute__((noreturn));
void         proc_yield(void);
void         proc_sleep(void *chan);
void         proc_sleep_unlock(void *chan, struct spinlock *lk);
void         proc_sleep_ticks(uint64_t ticks);
void         proc_wakeup(void *chan);
void         proc_tick(void);

pid_t        proc_fork(struct trap_frame *tf);
void         proc_exit(int code) __attribute__((noreturn));
pid_t        proc_waitpid(pid_t pid, int *status_out, int options);
int          proc_kill(pid_t pid, int sig);
int          proc_kill_pgrp(pid_t pgrp, int sig);
void         proc_check_signals(struct trap_frame *tf);
int          proc_sigreturn(struct trap_frame *tf);
/* Signals currently actionable: pending, not blocked, not SIG_IGN'd */
uint64_t     sig_actionable_mask(struct proc *p);
/* True when SIGPIPE still has the default disposition and is unblocked */
bool         proc_sigpipe_default(struct proc *p);
/* Change the blocked set: how = 0 BLOCK, 1 UNBLOCK, 2 SETMASK */
void         sig_set_blocked(struct proc *p, uint64_t mask, int how);
/* Close every fd with FD_CLOEXEC set; returns how many were closed */
int          proc_close_cloexec_fds(struct proc *p);
int          proc_list(struct malix_procinfo *out, int max_count);

/* POSIX job control: process groups, sessions, controlling terminal */
int          sys_setpgid_impl(struct proc *p, pid_t pid, pid_t pgid);
pid_t        sys_getpgid_impl(struct proc *p, pid_t pid);
pid_t        sys_getpgrp_impl(struct proc *p);
int          sys_setsid_impl(struct proc *p);
pid_t        sys_getsid_impl(struct proc *p, pid_t pid);
int          tty_tcsetpgrp(struct proc *p, int fd, pid_t pgrp);
pid_t        tty_tcgetpgrp(struct proc *p, int fd);
void         tty_signal_fg_pgrp(int sig); /* Ctrl-C / Ctrl-Z delivery */
bool         tty_background_reader(struct proc *p); /* SIGTTIN check for reads */
bool         tty_has_foreground(void);
bool         tty_is_console_file(struct file *f);

int          proc_alloc_fd(struct proc *p, struct file *f);
int          proc_list(struct malix_procinfo *out, int max_count);

#endif /* MALIX_PROC_H */
