#ifndef MALIX_PROC_H
#define MALIX_PROC_H

#include <malix/syscall.h>
#include <malix/types.h>
#include "fs.h"
#include "trap.h"

#define NPROC           32
#define NOFILE          16
#define KSTACK_PAGES    2
#define KSTACK_SIZE     (KSTACK_PAGES * 4096UL)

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

struct proc {
    pid_t              pid;
    pid_t              ppid;
    uint32_t           state;
    int                exit_code;
    void              *sleep_chan;
    uint64_t           wake_tick;
    uint64_t           ticks;
    char               name[PROC_NAME_MAX];

    uint64_t          *pagetable;
    uintptr_t          kstack_top;
    struct trap_frame *tf;
    struct context     ctx;

    struct inode      *cwd;
    struct file       *ofile[NOFILE];
};

extern void swtch(struct context *old_ctx, struct context *new_ctx);

void         proc_init(void);
void         proc_spawn_init(const char *path);
struct proc *proc_current(void);
void         proc_scheduler(void) __attribute__((noreturn));
void         proc_yield(void);
void         proc_sleep(void *chan);
void         proc_sleep_ticks(uint64_t ticks);
void         proc_wakeup(void *chan);
void         proc_tick(void);

pid_t        proc_fork(struct trap_frame *tf);
void         proc_exit(int code) __attribute__((noreturn));
pid_t        proc_waitpid(pid_t pid, int *status_out);
int          proc_alloc_fd(struct proc *p, struct file *f);
int          proc_list(struct malix_procinfo *out, int max_count);

#endif /* MALIX_PROC_H */
