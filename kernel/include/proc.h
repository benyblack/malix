#ifndef MALIX_PROC_H
#define MALIX_PROC_H

#include <malix/syscall.h>
#include <malix/types.h>
#include "fs.h"
#include "spinlock.h"
#include "trap.h"

#define NPROC           32
#define NOFILE          16
#define MAX_VMAS        32
#define KSTACK_PAGES    4
#define KSTACK_SIZE     (KSTACK_PAGES * 4096UL)

struct vma {
    uint64_t start;
    uint64_t len;   /* 0 = unused */
    uint32_t prot;
};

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
    uint32_t           state;
    uint32_t           abi;
    uint32_t           cpu_id;
    int                exit_code;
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
    struct vma         vmas[MAX_VMAS];

    uintptr_t          kstack_top;
    struct trap_frame *tf;
    struct context     ctx;
    struct fp_state    fp;

    uint32_t           sig_pending;
    uint64_t           sig_handlers[NSIG];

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
void         proc_check_signals(struct trap_frame *tf);
int          proc_sigreturn(struct trap_frame *tf);
void         proc_set_fg_pid(pid_t pid);
pid_t        proc_get_fg_pid(void);
int          proc_alloc_fd(struct proc *p, struct file *f);
int          proc_list(struct malix_procinfo *out, int max_count);

#endif /* MALIX_PROC_H */
