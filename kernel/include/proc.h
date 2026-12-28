#ifndef MALIX_PROC_H
#define MALIX_PROC_H

#include <malix/syscall.h>
#include <malix/types.h>
#include "fs.h"
#include "spinlock.h"
#include "trap.h"
#include "vm.h"

#define NPROC           160
#define NOFILE          64
/* A thread's kernel stack.  The deepest chain of calls a thread makes in
 * the kernel is exec's, through the file system: 7 KiB of frames as gcc
 * builds the kernel, 11 KiB as mcc does, and an interrupt can nest on top.
 * 16 KiB was not enough for the second. */
#define KSTACK_PAGES    8
#define KSTACK_SIZE     (KSTACK_PAGES * 4096UL)

/* Internal process state for a slot that finished exiting but whose kernel
 * stack is still in play, and for slots being initialized in fork/clone
 * (deliberately outside the public PSTATE_* range).  PSTATE_LIMBO marks a
 * group leader whose own thread exited while siblings live: the slot stays
 * as the group anchor (kill/waitpid/ps must still see the process) but is
 * never scheduled. */
#define PSTATE_EMBRYO   32U
#define PSTATE_DEAD     33U
#define PSTATE_LIMBO    34U
#define PSTATE_EXITING  35U /* thread is tearing itself down on its own CPU:
                             * lookups treat it like DEAD, the slot is still
                             * in use until its final swtch */

/* What wait tells of how a process ended, in the encoding Linux uses: the
 * code of an exit in bits 15..8, the signal of a death in bits 6..0.  The
 * kernel kept an exit's code as it came and a death as 128 + the signal,
 * and so could not tell a process that left with 128 or more from one
 * killed by a signal: a program of Linux saw a third of all exit codes as
 * deaths. */
#define EXIT_STATUS(code) ((((int)(code)) & 0xFF) << 8)
#define DEATH_STATUS(sig) ((sig) & 0x7F)

/* rt_sigaction flags (Linux values) */
#define SA_NOCLDSTOP    0x00000001UL
#define SA_NOCLDWAIT    0x00000002UL
#define SA_SIGINFO      0x00000004UL
#define SA_ONSTACK      0x08000000UL
#define SA_RESTART      0x10000000UL
#define SA_NODEFER      0x40000000UL
#define SA_RESTORER     0x04000000UL /* x86-only: accepted and ignored here
                                        * (handlers return via the sigtramp page) */

/* Linux clone(2) flag bits (aarch64) */
#define CLONE_SIGNAL_MASK   0x000000FFUL /* CSIGNAL: exit signal in low byte */
#define CLONE_PIDFD         0x00001000UL
#define CLONE_VM            0x00000100UL
#define CLONE_FS            0x00000200UL
#define CLONE_FILES         0x00000400UL
#define CLONE_SIGHAND       0x00000800UL
#define CLONE_VFORK         0x00004000UL
#define CLONE_PARENT        0x00008000UL
#define CLONE_THREAD        0x00010000UL
#define CLONE_SYSVSEM       0x00040000UL
#define CLONE_SETTLS        0x00080000UL
#define CLONE_PARENT_SETTID 0x00100000UL
#define CLONE_CHILD_CLEARTID 0x00200000UL
#define CLONE_DETACHED      0x00400000UL
#define CLONE_UNTRACED      0x00800000UL
#define CLONE_CHILD_SETTID  0x01000000UL
#define CLONE_NEWNS         0x00020000UL
#define CLONE_NEWUTS        0x04000000UL
#define CLONE_NEWIPC        0x08000000UL
#define CLONE_NEWUSER       0x10000000UL
#define CLONE_NEWPID        0x20000000UL
#define CLONE_NEWNET        0x40000000UL
#define CLONE_IO            0x80000000UL

/* futex(2) operations and flags */
#define FUTEX_WAIT          0U
#define FUTEX_WAKE          1U
#define FUTEX_FD            2U
#define FUTEX_REQUEUE       3U
#define FUTEX_CMP_REQUEUE   4U
#define FUTEX_WAKE_OP       5U
#define FUTEX_LOCK_PI       6U
#define FUTEX_UNLOCK_PI     7U
#define FUTEX_TRYLOCK_PI    8U
#define FUTEX_WAIT_BITSET   9U
#define FUTEX_WAKE_BITSET   10U
#define FUTEX_WAIT_REQUEUE_PI 11U
#define FUTEX_CMP_REQUEUE_PI  12U
#define FUTEX_PRIVATE_FLAG    128U
#define FUTEX_CLOCK_REALTIME  256U
#define FUTEX_BITSET_MATCH_ANY 0xFFFFFFFFU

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

/* Shared open-file table (CLONE_FILES) */
struct fdtable {
    struct file       *ofile[NOFILE];
    uint64_t           fd_cloexec; /* FD_CLOEXEC bit per fd (bit i = fd i) */
    int                refcnt;
    struct spinlock    lock;
};

/* A few notes of signals wait in every thread and in every process: a
 * real-time signal sent with a value, the signal of a timer.  One more than
 * these is refused, as Linux refuses a queue that is full, EAGAIN */
#define NSIG_NOTES 8

/* What a signal carries, as Linux's siginfo tells it: SI_QUEUE for a signal
 * sent with a value by sigqueue, SI_TIMER for the signal of a timer, which
 * says also which timer and how many of its expiries went without a signal */
struct sig_note {
    uint8_t            sig;
    int32_t            code;
    uint32_t           timer_id;
    int32_t            overrun;
    pid_t              pid;
    uint32_t           uid;
    uint64_t           value;
};

/* siginfo as Linux's AArch64 lays it out: the three words, then, from the
 * offset 16 the union needs for the address of a fault, what each kind of
 * signal says of itself */
struct linux_siginfo_k {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    union {
        uint8_t _pad[112];
        struct {           /* SI_USER/SI_TKILL */
            int32_t pid;
            int32_t uid;
        } kill;
        struct {           /* SIGCHLD */
            int32_t pid;
            int32_t uid;
            int32_t status;
            int32_t utime;
            int32_t stime;
        } sigchld;
        struct {
            uint64_t addr;
        } fault;
        struct {           /* SI_QUEUE: a signal sent with a value (pid 16, uid 20, value 24) */
            int32_t pid;
            int32_t uid;
            uint64_t value;
        } rt;
        struct {           /* SI_TIMER: the signal of a timer (id 16, overrun 20, value 24) */
            int32_t id;
            int32_t overrun;
            uint64_t value;
        } timer;
    } _sifields;
};

#define SI_QUEUE        (-1)
#define SI_TIMER        (-2)
#define SI_KERNEL       0x80

/* Shared signal dispositions (CLONE_SIGHAND) */
struct sighand {
    uint64_t           sig_handlers[NSIG];
    uint64_t           sig_act_flags[NSIG];
    uint64_t           sig_sa_mask[NSIG]; /* mask added while handler runs */
    int                refcnt;
    struct spinlock    lock;
};

/* Shared fs context (CLONE_FS): working directory + umask */
struct fs_ctx {
    struct inode      *cwd;
    uint32_t           umask;
    int                refcnt;
    struct spinlock    lock;
};

/* One thread of execution. Threads of one process (CLONE_THREAD) share mm,
 * fdtable, sighand, fs_ctx and the group bookkeeping anchored in the leader. */
struct proc {
    pid_t              pid;       /* kernel thread id (gettid) */
    pid_t              tgid;      /* thread-group id = the visible pid */
    struct proc       *leader;    /* group leader (anchor for shared state) */
    struct proc       *gnext;     /* next thread of this group (leader-anchored) */
    int                nthreads;  /* leader only: live threads incl. self */
    pid_t              ppid;      /* real parent's tgid */
    pid_t              pgrp;      /* process group id */
    pid_t              sid;       /* session id */
    /* Who the thread is: its user and its group, real, effective and saved,
     * and the two its files are opened as, which go with the effective ones
     * and are moved alone by setfsuid and setfsgid.  A child has its parent's,
     * a thread its maker's; the kernel's own threads are root's.  An
     * effective user of 0 is root: the bits of a file refuse it nothing. */
    uint32_t           uid;
    uint32_t           euid;
    uint32_t           suid;
    uint32_t           fsuid;
    uint32_t           gid;
    uint32_t           egid;
    uint32_t           sgid;
    uint32_t           fsgid;
    /* Why the last path the thread resolved came to nothing: -EACCES where a
     * directory of the way refused to be searched, and 0 where it did not */
    int                resolve_err;
    uint32_t           state;
    uint32_t           abi;
    uint32_t           cpu_id;
    int                exit_code; /* EXIT_STATUS or DEATH_STATUS; leader: of the group */
    uint8_t            stop_sig;      /* signal that stopped us (PSTATE_STOPPED) */
    uint8_t            group_stop_sig; /* leader: pending whole-group stop signal*/
    bool               stop_reported; /* stop already returned by waitpid */
    bool               continued; /* resumed since last waitpid report */
    bool               dying;     /* exit_group in flight: die at next check */
    bool               exec_orphan; /* detached from group by execve-from-thread */
    bool               group_exiting; /* leader: exit_group code recorded */
    bool               woke;      /* made runnable since it last gave way at a tick: it goes before the rest */
    void              *sleep_chan;
    uint64_t           wake_tick;
    uint64_t           ticks;
    /* The interval timers of the process, on its leader (setitimer), in ticks
     * of the timer: the real one is due at IT_REAL_AT and again every
     * IT_REAL_IV; the virtual and the profiling ones count the ticks a thread
     * of the process runs, IT_VIRT_LEFT and IT_PROF_LEFT of them, and then
     * again every IT_VIRT_IV and IT_PROF_IV.  0 is no timer and no again. */
    uint64_t           it_real_at;
    uint32_t           it_real_iv;
    uint32_t           it_virt_left;
    uint32_t           it_virt_iv;
    uint32_t           it_prof_left;
    uint32_t           it_prof_iv;
    char               name[PROC_NAME_MAX];
    char               exec_path[PATH_MAX];

    uint64_t           clear_child_tid;   /* set_tid_address / CLONE_CHILD_CLEARTID */
    uint64_t           child_settid_va;   /* pending CLONE_CHILD_SETTID address:
                                           * written on the child's first entry
                                           * (its COW space is RO before that) */
    uint64_t           robust_head;
    uint32_t           robust_len;

    /* futex waiter bookkeeping (valid only while enqueued) */
    uint64_t           futex_key;
    uint32_t           futex_bits;
    bool               futex_on_list;
    struct proc       *futex_next;

    struct mm         *mm;
    struct fdtable    *fdtab;
    struct sighand    *sighand;
    struct fs_ctx     *fsx;

    /* Per-thread signal state */
    uint64_t           sig_pending;       /* thread-directed */
    uint64_t           sig_pending_grp;   /* process-directed (leader only) */
    uint64_t           sig_blocked;       /* signals blocked from delivery */
    uint64_t           sig_saved_blocked; /* mask saved across rt_sigsuspend */
    bool               sig_in_sigsuspend;
    uint64_t           sig_suspend_saved;   /* the mask of before the sigsuspend */
    /* Signals that carry something with them, waiting to be taken: those sent
     * to the thread, and on the leader those sent to the process.  The bit
     * of a signal says that it is pending; a note says what: the code, the
     * value the sender gave, the timer it comes of and its overruns */
    struct sig_note    notes[NSIG_NOTES];
    struct sig_note    notes_grp[NSIG_NOTES];
    /* The signals a call of sigtimedwait waits for, blocked or not: one of
     * them wakes the thread from its sleep */
    uint64_t           sig_wait_set;
    uint64_t           sig_alt_sp;        /* sigaltstack registration */
    uint32_t           sig_alt_size;
    int32_t            sig_alt_flags;
    bool               sig_on_alt;        /* currently running on altstack */

    /* vfork: parent blocked until we exec or die.  child->vfork_parent is
     * who to wake; parent->vfork_child is the condition anchor the parent
     * loops on (its own slot stays valid across the child's exit). */
    struct proc       *vfork_parent;
    struct proc       *vfork_child;

    uintptr_t          kstack_top;
    struct trap_frame *tf;
    /* The call the thread is returning from, as its caller made it: its
     * number and its first argument, which the return value displaces.  Kept
     * only from the call to its return to the user, for a call a signal cuts
     * short to be taken again; 0 at every other frame (no call has that
     * number) */
    uint64_t           syscall_nr;
    uint64_t           syscall_arg0;
    struct context     ctx;
    struct fp_state    fp;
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
void         proc_sleep_whole(uint64_t ticks);
void         proc_wakeup(void *chan);
void         proc_tick(void);

/* Sleep on chan with a timeout (in ticks; 0 = none).  Caller holds `lk` (may
 * be NULL or &proc_lock); it is released while sleeping and re-acquired on
 * resume.  The waker must hold `lk` while changing the awaited condition AND
 * calling proc_wakeup, so the wakeup can never land between the condition
 * check and the sleep itself. */
void         proc_sleep_timeout(void *chan, struct spinlock *lk, uint64_t ticks);
/* proc_lock for the sleep paths that re-check state under the scheduler's
 * lock: taken and let go with spin_lock and spin_unlock, the kinds that
 * count the locks a CPU holds, never the raw or the irqsave kinds.  The
 * count crosses the switch: a sleeper switches out holding the lock, the
 * scheduler lets go of that count when the switch comes back to it, and
 * the sleeper, resumed, lets go of the count the scheduler made. */
void         proc_lock_take(void);
void         proc_lock_give(void);
/* Sleep on chan with the scheduler lock held (proc_lock_take); absolute
 * deadline tick or 0 = forever.  Returns with proc_lock still held. */
void         proc_sleep_registered(void *chan, uint64_t deadline_tick);
/* Wake one specific sleeper (futex); proc_lock must be held */
void         proc_wake_one_locked(struct proc *w);
/* Keep the per-CPU TTBR0 cache in sync after this proc's page table changed
 * under it (exec).  Switches immediately when p is current. */
void         proc_sync_cpu_pt(struct proc *p, uint64_t *pt);

pid_t        proc_fork(struct trap_frame *tf);
/* Linux clone(2): fork-style, vfork, and thread creation.  Returns child tid
 * (0 in the child when it runs, like fork) or a negative errno. */
pid_t        proc_clone(struct trap_frame *tf, uint64_t flags, uint64_t newsp,
                        uint64_t parent_tid, uint64_t tls, uint64_t child_tid);
/* Both take the status wait will tell, EXIT_STATUS(code) for a program's
 * exit and DEATH_STATUS(sig) where the kernel kills for a fault or a signal */
void         proc_exit(int status) __attribute__((noreturn));  /* exit_group semantics */
void         proc_thread_exit(int status) __attribute__((noreturn)); /* exit(2) */
void         proc_exec_becomes_leader(void); /* execve from a sub-thread */
pid_t        proc_waitpid(pid_t pid, int *status_out, int options);
int          proc_kill(pid_t pid, int sig);
int          proc_kill_pgrp(pid_t pgrp, int sig);
/* True while a terminal-owning session still has its leader */
bool         proc_session_leader_alive(pid_t sid);
/* Controlling terminal hung up: SIGHUP+SIGCONT to the session leader */
void         proc_hangup_session(pid_t sid);
int          proc_tgkill(pid_t tgid, pid_t tid, int sig);
/* Who the thread P is, and the calls that change it, by Linux's rules: an
 * effective user of 0 may become anyone; another may take for its effective
 * or its saved user or group only one of the three it already has, and for
 * its real one the effective or the saved one.  -EPERM where it may not.
 * setfsuid and setfsgid tell the one before, changed or not.  The three of
 * a kind are got and put at once, for getresuid, setresuid and their like. */
struct proc_ids {
    uint32_t           real;
    uint32_t           effective;
    uint32_t           saved;
};
bool         proc_is_root(struct proc *p);
void         proc_get_ids(struct proc *p, bool user, struct proc_ids *out);
int          proc_setresuid(struct proc *p, uint32_t r, uint32_t e, uint32_t s);
int          proc_setresgid(struct proc *p, uint32_t r, uint32_t e, uint32_t s);
int          proc_setreuid(struct proc *p, uint32_t r, uint32_t e);
int          proc_setregid(struct proc *p, uint32_t r, uint32_t e);
int          proc_setuid(struct proc *p, uint32_t id);
int          proc_setgid(struct proc *p, uint32_t id);
uint32_t     proc_setfsuid(struct proc *p, uint32_t id);
uint32_t     proc_setfsgid(struct proc *p, uint32_t id);
/* The exec of a file of MODE, owned by UID and GID, makes the thread P what
 * its bits say: the effective user and group become the owner's where the
 * set-user-id and the set-group-id bits are set, and the saved ones follow */
void         proc_exec_identity(struct proc *p, uint32_t mode, uint32_t uid, uint32_t gid);
/* A signal with something said of it.  rt_sigqueueinfo and rt_tgsigqueueinfo
 * send SIG to the process TGID, or to the thread TID of it where TID is not
 * -1, with the note NOTE; its signo must be SIG, and its code none of the
 * kernel's own.  rt_sigtimedwait takes a signal of SET, blocked or not, and
 * tells it, with its note where it has one, or -EAGAIN after TICKS of the
 * timer, where TIMED says there is a limit, or -EINTR where another signal
 * will be taken at the return to user. */
int          proc_sigqueueinfo(pid_t tgid, pid_t tid, int sig, const struct sig_note *note);
int          proc_sigtimedwait(struct proc *p, uint64_t set, uint64_t ticks, bool timed,
                               int *sig_out, struct sig_note *note_out);
/* The timers of POSIX, of the process of P: made with a clock, a signal, the
 * value the signal carries and the thread it comes to where SIGEV_THREAD_ID
 * says so, and told by an id.  Set to go off after VALUE ticks and again
 * every IV, with what was there told back; the time still and the again told;
 * how many expiries went while the signal before was out there; and gone
 * with timer_delete and with the process.  -EINVAL for a clock, a signal, a
 * way of telling or an id that is none; -ENOMEM where no timer is free. */
int          proc_timer_create(struct proc *p, int clock, int signo, int notify, uint64_t value,
                               pid_t tid, int *id_out);
int          proc_timer_delete(struct proc *p, int id);
int          proc_timer_settime(struct proc *p, int id, uint64_t value_ns, uint64_t iv_ns,
                               bool absolute, uint64_t *old_value_ns, uint64_t *old_iv_ns);
int          proc_timer_gettime(struct proc *p, int id, uint64_t *value_ns, uint64_t *iv_ns);
int          proc_timer_getoverrun(struct proc *p, int id, int *overrun);
void         proc_timers_release(struct proc *leader);
/* The interval timers of the process P, WHICH of ITIMER_REAL, ITIMER_VIRTUAL
 * and ITIMER_PROF, in ticks of the timer: set to go off after VALUE and again
 * every INTERVAL where that is not 0, with what was there told back.  The
 * real one raises SIGALRM when it is due; the other two count the ticks a
 * thread of the process runs, and raise SIGVTALRM and SIGPROF.  A child
 * starts with none. */
#define ITIMER_REAL    0
#define ITIMER_VIRTUAL 1
#define ITIMER_PROF    2
int          proc_setitimer(struct proc *p, int which, uint64_t value, uint64_t interval,
                            uint64_t *old_value, uint64_t *old_interval);
int          proc_getitimer(struct proc *p, int which, uint64_t *value, uint64_t *interval);
void         proc_check_signals(struct trap_frame *tf);
/* A fault of the thread's own doing, as a page of a file that the file no
 * longer has: the signal is the thread's, and a thread that has it blocked
 * or ignores it dies of it at once, as the faulting instruction would only
 * fault again */
void         proc_force_sig(struct proc *p, int sig);
int          proc_sigreturn(struct trap_frame *tf);
/* Signals currently actionable: thread+group pending, not blocked, not IGN'd */
uint64_t     sig_actionable_mask(struct proc *p);
/* True when SIGPIPE still has the default disposition and is unblocked */
bool         proc_sigpipe_default(struct proc *p);
/* Change the blocked set: how = 0 BLOCK, 1 UNBLOCK, 2 SETMASK */
void         sig_set_blocked(struct proc *p, uint64_t mask, int how);
/* A sigset_t as Linux lays it out keeps signal 1 in bit 0 and signal 64 in
 * bit 63; the kernel keeps signal n in bit n, and NSIG leaves none for the
 * 64th.  The Linux ABI shifts a mask at its edge, coming in and going out:
 * through sigprocmask, sigaction, sigpending, sigsuspend and the waits that
 * take a mask, and through the frame a handler's sigreturn reads it from */
static inline uint64_t sig_mask_from_linux(uint64_t linux_mask) {
    return linux_mask << 1;
}
static inline uint64_t sig_mask_to_linux(uint64_t mask) {
    return mask >> 1;
}
/* End a wait that was given a mask in place of the process's.  Ended by a
 * signal, the mask given stays until the signal is taken at the return to
 * EL0: the handler runs under it, and its frame keeps the mask of before for
 * sigreturn to put back, as for sigsuspend.  Ended otherwise, the mask of
 * before is put back here */
void         sig_wait_end(struct proc *p, uint64_t saved_blocked, bool interrupted);
/* Close every fd with FD_CLOEXEC set; returns how many were closed */
int          proc_close_cloexec_fds(struct proc *p);
int          proc_alloc_fd(struct file *f);
int          proc_list(struct malix_procinfo *out, int max_count);
/* The two below are for the files of /proc, and take no lock: they are
 * called with the lock of the files held, which a fork's copy of a mapping
 * takes under the lock of a space, as a thread waking takes that under the
 * lock of the table.  They read the table and check what they read. */
int          proc_get_info(pid_t pid, struct malix_procinfo *out);
pid_t        proc_listed_pid(int index);
void         proc_check_kstack(const struct proc *p);
void         vfork_wake_parent(struct proc *child);
/* fd accessors on the (possibly shared) file table; NULL when fd is bad */
struct file *proc_get_file(struct proc *p, int fd);
void         proc_set_file(struct proc *p, int fd, struct file *f);
/* Close the file occupying fd (if any) and clear the slot */
void         proc_close_fd(struct proc *p, int fd);
/* Sub-object lifecycle (exported for exec's sighand unshare) */
struct sighand *sighand_create(void);
void            sighand_release(struct sighand *sh);
void            fdtab_release(struct fdtable *t);
void            fsx_release(struct fs_ctx *fx);

/* Working directory access (fs_ctx, CLONE_FS-shared) */
struct inode *proc_get_cwd(struct proc *p);
/* Swap in a new cwd (steals the caller's reference, drops the old one) */
void         proc_set_cwd(struct proc *p, struct inode *in);

/* umask (CLONE_FS shared) */
uint32_t     proc_get_umask(struct proc *p);
void         proc_set_umask(struct proc *p, uint32_t mask);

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

#endif /* MALIX_PROC_H */
