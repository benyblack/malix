#include "proc.h"
#include "arch.h"
#include "elf.h"
#include "filelock.h"
#include "fs.h"
#include "futex.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "mmu.h"
#include "pagecache.h"
#include "smp.h"
#include "spinlock.h"
#include "syscall.h"
#include "tty.h"
#include "timer.h"

static struct spinlock proc_lock = SPINLOCK_INIT;
static struct proc     procs[NPROC];
static uint8_t         kstacks[NPROC][KSTACK_SIZE] __attribute__((aligned(4096)));

static pid_t           next_pid = 1;
static int             rr_cursor = 0;
static int             dead_count = 0; /* PSTATE_DEAD slots awaiting reuse */

/* The kernel stacks sit back to back in one array, so a thread that runs off
 * the bottom of its own stack lands in the top of the previous slot -- the
 * next thread's saved trap frame -- and corrupts it without a trace.  The
 * lowest words of a stack in use carry a pattern; a thread whose pattern is
 * gone when it is about to leave the kernel is the one that overflowed. */
#define KSTACK_GUARD_WORDS 16
#define KSTACK_GUARD       0x4d414c49584b5347UL /* "MALIXKSG" */

static void kstack_guard_arm(const struct proc *p) {
    uint64_t *guard = (uint64_t *)(p->kstack_top - KSTACK_SIZE);
    for (int i = 0; i < KSTACK_GUARD_WORDS; i++) {
        guard[i] = KSTACK_GUARD;
    }
}

void proc_check_kstack(const struct proc *p) {
    if (!p) {
        return;
    }
    const uint64_t *guard = (const uint64_t *)(p->kstack_top - KSTACK_SIZE);
    for (int i = 0; i < KSTACK_GUARD_WORDS; i++) {
        if (guard[i] != KSTACK_GUARD) {
            kpanic("kernel stack overflow: pid %d (%s) wrote past the bottom of "
                   "its %lu KiB stack", p->pid, p->name, KSTACK_SIZE / 1024UL);
        }
    }
}

/* Whether a state is of a process that takes part in lookups: slot_live's
 * test, for a state read without the lock */
static bool state_alive(uint32_t state) {
    return state != PSTATE_UNUSED && state != PSTATE_EMBRYO && state != PSTATE_DEAD &&
           state != PSTATE_EXITING;
}

/* A slot that takes part in process-table lookups: neither free nor being
 * built, and not torn down (DEAD) or tearing itself down (EXITING). */
static bool slot_live(const struct proc *q) {
    return state_alive(q->state);
}

/* The table of processes is read by the files of /proc without its lock.
 * An open of /proc/<pid>/status takes the lock of the files, and took the
 * lock of the table for its record; and the lock of the table is taken
 * before the lock of the files the long way round: a thread that wakes with
 * the table's lock handed over writes into the user's memory under the lock
 * of its space, and a fork's copy of a mapping takes a file's inode under
 * the lock of the parent's space.  Three locks in a ring: the witness of
 * the locks saw each of the three orders taken, and two CPUs taking them
 * round at once would wait for each other for ever.  So the table is read
 * here without its lock, and what was read is checked.
 *
 * A slot is set up and let go of under the lock, and its count below says
 * odd from the one to the other.  A reading looks at the count before and
 * after, and takes what it read where the two are the same and even: a slot
 * whose count moved was not alive at one end of the reading, and is passed
 * over.  Nothing in a slot is followed by a reading, its values and its
 * name are copied and that is all, so a slot half let go of is harmless.
 * What a live slot says as it changes is what the one reading it saw. */
static uint32_t slot_epoch[NPROC];

/* the count of slot I, and after it what is read of the slot */
static uint32_t epoch_of(int i) {
    uint32_t e = *(volatile uint32_t *)&slot_epoch[i];
    __asm__ volatile("dmb ishld" ::: "memory");
    return e;
}

/* a slot is being set up or let go of: its count says so until it is */
static void epoch_changes(int i) {
    slot_epoch[i]++;
}

/* what was written into the slot is seen before the count that says it is
 * whole again */
static void epoch_whole_again(int i) {
    __asm__ volatile("dmb ish" ::: "memory");
    slot_epoch[i]++;
}

/* whether what was read of slot I since its count was WAS is what the slot
 * held all the while: it was neither set up nor let go of meanwhile */
static bool epoch_steady(int i, uint32_t was) {
    /* what was read of the slot comes before the count read after it */
    __asm__ volatile("dmb ishld" ::: "memory");
    return (was & 1U) == 0U && *(volatile uint32_t *)&slot_epoch[i] == was;
}

/* proc_lock held.  A slot that was being set up is made alive.  Its state
 * is seen after all the rest of it by a reading that takes no lock. */
static void slot_go_alive(struct proc *p) {
    __asm__ volatile("dmb ish" ::: "memory");
    p->state = PSTATE_RUNNABLE;
    p->woke = true;
}

/* Whether a slot read without the lock is of a process alive, and then all
 * that it reads of the slot is of that process: the state that says alive
 * came after the rest, and is read first */
static bool slot_alive_reading(const volatile struct proc *p) {
    uint32_t state = p->state;
    __asm__ volatile("dmb ishld" ::: "memory");
    return state_alive(state);
}

static bool proc_wakeup_locked(void *chan);
static void join_group_stop_locked(struct proc *p, bool *woke_out);

void proc_init(void) {
    spin_init(&proc_lock);
    memset(procs, 0, sizeof(procs));
    next_pid = 1;
    rr_cursor = 0;
    dead_count = 0;
}

void forkret_c(void) {
    /* Scheduler held proc_lock across swtch() into this new process */
    struct proc *p = proc_current();
    if (p && p->child_settid_va) {
        /* CLONE_CHILD_SETTID: store the tid through the child's own mm now
         * that it is current (the COW-fork space is read-only beforehand) */
        uint32_t tid = (uint32_t)p->pid;
        copy_to_user(p, p->child_settid_va, &tid, sizeof(tid));
        p->child_settid_va = 0;
    }
    spin_unlock(&proc_lock);
}

static struct proc *alloc_proc(void) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state == PSTATE_UNUSED) {
            struct proc *p = &procs[i];
            epoch_changes(i);
            memset(p, 0, sizeof(*p));
            p->state = PSTATE_EMBRYO;
            p->pid = next_pid++;
            p->kstack_top = (uintptr_t)&kstacks[i][KSTACK_SIZE];
            kstack_guard_arm(p);
            p->tf = (struct trap_frame *)(p->kstack_top - sizeof(struct trap_frame));
            epoch_whole_again(i);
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

/* --- Shared sub-objects: mm / fdtable / sighand / fs context --- */

static struct mm *mm_create(void) {
    return vm_mm_create();
}

static struct fdtable *fdtab_create(void) {
    struct fdtable *t = (struct fdtable *)kzalloc(sizeof(*t));
    if (!t) {
        return NULL;
    }
    spin_init(&t->lock);
    t->refcnt = 1;
    return t;
}

struct sighand *sighand_create(void) {
    struct sighand *sh = (struct sighand *)kzalloc(sizeof(*sh));
    if (!sh) {
        return NULL;
    }
    spin_init(&sh->lock);
    sh->refcnt = 1;
    return sh;
}

static struct fs_ctx *fsx_create(void) {
    struct fs_ctx *fx = (struct fs_ctx *)kzalloc(sizeof(*fx));
    if (!fx) {
        return NULL;
    }
    spin_init(&fx->lock);
    fx->refcnt = 1;
    /* A file a process makes without naming its bits is 0644 and a directory
     * 0755, as on a Unix: the 022 that init's children inherit elsewhere */
    fx->umask = 022;
    return fx;
}

/* Drop one mm reference; the address space is released on the last one */
static void mm_drop(struct mm *m) {
    vm_mm_release(m);
}

void fdtab_release(struct fdtable *t) {
    if (!t) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&t->lock);
    int rc = --t->refcnt;
    spin_unlock_irqrestore(&t->lock, daif);
    if (rc > 0) {
        return;
    }
    for (int fd = 0; fd < NOFILE; fd++) {
        if (t->ofile[fd]) {
            fs_close(t->ofile[fd]);
            t->ofile[fd] = NULL;
        }
    }
    kfree(t);
}

void sighand_release(struct sighand *sh) {
    if (!sh) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&sh->lock);
    int rc = --sh->refcnt;
    spin_unlock_irqrestore(&sh->lock, daif);
    if (rc == 0) {
        kfree(sh);
    }
}

void fsx_release(struct fs_ctx *fx) {
    if (!fx) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&fx->lock);
    int rc = --fx->refcnt;
    spin_unlock_irqrestore(&fx->lock, daif);
    if (rc > 0) {
        return;
    }
    if (fx->cwd) {
        fs_inode_put(fx->cwd);
    }
    kfree(fx);
}

/* Fresh fdtable copy (with file refs) for child from parent.  -ENOMEM on
 * failure (child->fdtab == NULL). */
static int fdtab_copy_from(struct proc *child, struct proc *parent) {
    child->fdtab = fdtab_create();
    if (!child->fdtab) {
        return -ENOMEM;
    }
    uint64_t d2 = spin_lock_irqsave(&parent->fdtab->lock);
    for (int fd = 0; fd < NOFILE; fd++) {
        if (parent->fdtab->ofile[fd]) {
            /* the lock of the table is held: the reference of the table is
             * the file's while it is, and the lock of the files, which
             * sleeps, is not taken here */
            child->fdtab->ofile[fd] = fs_file_hold(parent->fdtab->ofile[fd]);
        }
    }
    spin_unlock_irqrestore(&parent->fdtab->lock, d2);
    return 0;
}

/* Fresh sighand copy (dispositions preserved) for child from parent. */
static int sighand_copy_from(struct proc *child, struct proc *parent) {
    child->sighand = sighand_create();
    if (!child->sighand) {
        return -ENOMEM;
    }
    uint64_t daif = spin_lock_irqsave(&parent->sighand->lock);
    memcpy(child->sighand->sig_handlers, parent->sighand->sig_handlers,
           sizeof(child->sighand->sig_handlers));
    memcpy(child->sighand->sig_act_flags, parent->sighand->sig_act_flags,
           sizeof(child->sighand->sig_act_flags));
    memcpy(child->sighand->sig_sa_mask, parent->sighand->sig_sa_mask,
           sizeof(child->sighand->sig_sa_mask));
    spin_unlock_irqrestore(&parent->sighand->lock, daif);
    return 0;
}

/* Fresh fs ctx copy (cwd ref) for child from parent. */
static int fsx_copy_from(struct proc *child, struct proc *parent) {
    child->fsx = fsx_create();
    if (!child->fsx) {
        return -ENOMEM;
    }
    child->fsx->cwd = fs_inode_get(parent->fsx->cwd);
    child->fsx->umask = parent->fsx->umask;
    return 0;
}

/* The context of files, the handlers of signals and the table of descriptors
 * a fork copied for its child (proc_clone, before it takes the lock of its
 * address space), let go of: the fork failed after them */
static void fork_copies_release(struct proc *child) {
    if (child->fdtab) {
        fdtab_release(child->fdtab);
        child->fdtab = NULL;
    }
    if (child->sighand) {
        sighand_release(child->sighand);
        child->sighand = NULL;
    }
    if (child->fsx) {
        fsx_release(child->fsx);
        child->fsx = NULL;
    }
}

/* A fork's copy of the rest of the parent's space, its page tables copied:
 * the cursors, the program's inode and the mappings.  The caller holds the
 * parent's lock, which keeps a sibling thread from changing a mapping or
 * breaking COW in the middle of the copy. */
static int mm_copy_rest(struct mm *child, struct mm *parent) {
    child->brk_start = parent->brk_start;
    child->brk_end   = parent->brk_end;
    child->mmap_next = parent->mmap_next;
    /* The lock of the parent's space is held, and the lock of the files
     * sleeps: the inode of the program is held as the mappings' files are. */
    if (parent->exec_inode) {
        child->exec_inode = fs_inode_hold(parent->exec_inode);
    }
    return vm_copy_vmas(child, parent);
}

/* Share the sub-objects with an existing process (CLONE_VM/FILES/SIGHAND/FS) */
static void proc_share_ref(struct proc *child, struct proc *parent, uint64_t flags) {
    uint64_t daif;
    if (flags & CLONE_VM) {
        daif = spin_lock_irqsave(&parent->mm->lock);
        parent->mm->refcnt++;
        spin_unlock_irqrestore(&parent->mm->lock, daif);
        child->mm = parent->mm;
    } else {
        child->mm = NULL; /* caller (fork path) builds a fresh one */
    }
    if (flags & CLONE_FILES) {
        daif = spin_lock_irqsave(&parent->fdtab->lock);
        parent->fdtab->refcnt++;
        spin_unlock_irqrestore(&parent->fdtab->lock, daif);
        child->fdtab = parent->fdtab;
    }
    if (flags & CLONE_SIGHAND) {
        daif = spin_lock_irqsave(&parent->sighand->lock);
        parent->sighand->refcnt++;
        spin_unlock_irqrestore(&parent->sighand->lock, daif);
        child->sighand = parent->sighand;
    }
    if (flags & CLONE_FS) {
        daif = spin_lock_irqsave(&parent->fsx->lock);
        parent->fsx->refcnt++;
        spin_unlock_irqrestore(&parent->fsx->lock, daif);
        child->fsx = parent->fsx;
    }
}

int proc_alloc_fd(struct file *f) {
    struct proc *p = proc_current();
    if (!p || !p->fdtab) {
        return -EMFILE;
    }
    uint64_t daif = spin_lock_irqsave(&p->fdtab->lock);
    int fd = -EMFILE;
    for (int i = 0; i < NOFILE; i++) {
        if (!p->fdtab->ofile[i]) {
            p->fdtab->ofile[i] = f;
            fd = i;
            break;
        }
    }
    spin_unlock_irqrestore(&p->fdtab->lock, daif);
    return fd;
}

struct file *proc_get_file(struct proc *p, int fd) {
    if (fd < 0 || fd >= NOFILE || !p->fdtab) {
        return NULL;
    }
    uint64_t daif = spin_lock_irqsave(&p->fdtab->lock);
    struct file *f = p->fdtab->ofile[fd];
    spin_unlock_irqrestore(&p->fdtab->lock, daif);
    return f;
}

void proc_set_file(struct proc *p, int fd, struct file *f) {
    if (fd < 0 || fd >= NOFILE || !p->fdtab) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&p->fdtab->lock);
    p->fdtab->ofile[fd] = f;
    spin_unlock_irqrestore(&p->fdtab->lock, daif);
}

void proc_close_fd(struct proc *p, int fd) {
    struct file *f = NULL;
    if (fd < 0 || fd >= NOFILE || !p->fdtab) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&p->fdtab->lock);
    f = p->fdtab->ofile[fd];
    p->fdtab->ofile[fd] = NULL;
    p->fdtab->fd_cloexec &= ~(1ULL << fd);
    spin_unlock_irqrestore(&p->fdtab->lock, daif);
    if (f) {
        /* As POSIX has the record locks: any descriptor of a file that
         * closes takes the process's locks on it */
        filelock_file_closed(p, f);
        fs_close(f);
    }
}

/* Keep the per-CPU TTBR0 cache in sync after this proc's page table changed
 * under it (exec).  Switches immediately when p is current. */
void proc_sync_cpu_pt(struct proc *p, uint64_t *pt) {
    struct cpu *c = smp_cpu();
    if (p == c->current) {
        if (c->cur_pt != pt) {
            mmu_switch(pt);
        }
        c->cur_pt = pt;
    }
}

int proc_close_cloexec_fds(struct proc *p) {
    int closed = 0;
    struct fdtable *t = p->fdtab;
    if (!t) {
        return 0;
    }
    uint64_t daif = spin_lock_irqsave(&t->lock);
    for (int fd = 0; fd < NOFILE; fd++) {
        if (t->ofile[fd] && (t->fd_cloexec & (1ULL << fd))) {
                struct file *f = t->ofile[fd];
                t->ofile[fd] = NULL;
                spin_unlock_irqrestore(&t->lock, daif);
                filelock_file_closed(p, f);
                fs_close(f);
            closed++;
            daif = spin_lock_irqsave(&t->lock);
        }
    }
    t->fd_cloexec = 0;
    spin_unlock_irqrestore(&t->lock, daif);
    return closed;
}

struct inode *proc_get_cwd(struct proc *p) {
    return p->fsx ? p->fsx->cwd : NULL;
}

/* Swap in a new cwd (steals the caller's reference, drops the old one) */
void proc_set_cwd(struct proc *p, struct inode *in) {
    struct inode *old = p->fsx->cwd;
    p->fsx->cwd = in;
    if (old) {
        fs_inode_put(old);
    }
}

uint32_t proc_get_umask(struct proc *p) {
    uint64_t daif = spin_lock_irqsave(&p->fsx->lock);
    uint32_t m = p->fsx->umask;
    spin_unlock_irqrestore(&p->fsx->lock, daif);
    return m;
}

void proc_set_umask(struct proc *p, uint32_t mask) {
    uint64_t daif = spin_lock_irqsave(&p->fsx->lock);
    p->fsx->umask = mask;
    spin_unlock_irqrestore(&p->fsx->lock, daif);
}

/* --- Controlling terminal --- */

bool tty_is_console_file(struct file *f) {
    if (!f || f->type != FT_DEV || !f->inode || !f->inode->dev) {
        return false;
    }
    return strcmp(f->inode->name, "console") == 0 || strcmp(f->inode->name, "tty") == 0;
}

/* True while the session's leader (the controlling process of a terminal
 * it owns) is still running.  proc_lock held. */
static bool session_leader_alive_locked(pid_t sid) {
    if (sid <= 0) {
        return false;
    }
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = &procs[i];
        if (q->leader == q && q->tgid == sid && q->sid == sid && slot_live(q) &&
            q->state != PSTATE_ZOMBIE) {
            return true;
        }
    }
    return false;
}

bool proc_session_leader_alive(pid_t sid) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    bool alive = session_leader_alive_locked(sid);
    spin_unlock_irqrestore(&proc_lock, daif);
    return alive;
}

int sys_setsid_impl(struct proc *p) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = &procs[i];
        if (slot_live(q) && q->leader == q && q->pgrp == p->tgid) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return -EPERM; /* caller is a process group leader */
        }
    }
    p->sid  = p->tgid;
    p->pgrp = p->tgid;
    /* The console is the controlling terminal of the session that finds it
     * unowned (the login shell at startup; Malix sh job control relies on
     * it).  A daemon's setsid() must not take it away from the shell that
     * started it. */
    struct tty *con = tty_console();
    if (!session_leader_alive_locked(tty_session_of(con))) {
        tty_set_session(con, p->sid);
        tty_set_fg_pgrp(con, p->pgrp);
    }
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
            if (slot_live(q) && q->leader == q && q->tgid == pid) {
                target = q;
                break;
            }
        }
    }
    if (!target) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -ESRCH;
    }
    if (target != p && target->ppid != p->tgid) {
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
    if (pgid == 0 || pgid == target->tgid) {
        target->pgrp = target->tgid; /* create/join own group */
    } else {
        /* pgid must name an existing group within the same session */
        bool found = false;
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = &procs[i];
            if (slot_live(q) && q->leader == q &&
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
            if (slot_live(q) && q->leader == q && q->tgid == pid) {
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
        if (slot_live(q) && q->leader == q && q->tgid == pid) {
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

/* Resolve the tty of an fd (any FT_TTY; masters control their slave) */
static struct tty *tty_of_fd(struct proc *p, int fd) {
    struct file *f = proc_get_file(p, fd);
    if (!f || f->type != FT_TTY || !f->tty) {
        return NULL;
    }
    return f->tty;
}

int tty_tcsetpgrp(struct proc *p, int fd, pid_t pgrp) {
    struct tty *t = tty_of_fd(p, fd);
    if (!t) {
        return -ENOTTY;
    }
    if (pgrp <= 0) {
        return -EINVAL;
    }
    pid_t tsid = tty_session_of(t);
    if (tsid != 0 && tsid != p->sid) {
        /* a terminal whose session leader is gone can be adopted */
        if (proc_session_leader_alive(tsid)) {
            return -ENOTTY;
        }
        tsid = 0;
    }
    if (tsid == 0) {
        /* Unclaimed tty: the caller's session becomes the owner */
        tty_set_session(t, p->sid);
    }
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    /* The new foreground group must belong to the caller's session */
    bool in_session = false;
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = &procs[i];
        if (slot_live(q) && q->leader == q &&
            q->pgrp == pgrp && q->sid == p->sid) {
            in_session = true;
            break;
        }
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    if (!in_session) {
        return -EPERM;
    }
    tty_set_fg_pgrp(t, pgrp);
    return 0;
}

pid_t tty_tcgetpgrp(struct proc *p, int fd) {
    struct tty *t = tty_of_fd(p, fd);
    if (!t) {
        return -ENOTTY;
    }
    return tty_tcgetpgrp_tty(t);
}

/* --- Signal group-directed delivery helpers (proc_lock held) --- */

/* The group's sighand: leader->sighand is NULL once the leader's own thread
 * exited (LIMBO anchor), so walk to the first live thread.  proc_lock held. */
static struct sighand *group_sighand_locked(struct proc *leader) {
    if (leader->sighand) {
        return leader->sighand;
    }
    for (struct proc *t = leader->gnext; t; t = t->gnext) {
        if (t->state != PSTATE_EXITING && t->sighand) {
            return t->sighand;
        }
    }
    return NULL;
}

/* proc_lock held.  A process made runnable, that was sleeping or stopped, goes
 * before those that have had their slices (proc_yield says of one that it
 * has), and the CPU that makes it runnable gives way to it before it goes
 * back to user mode.  A shell, a window and a sleeper whose time has come
 * answer at once under a build, where in the round-robin each waited behind
 * every process that was compiling. */
static void make_runnable_locked(struct proc *p) {
    p->state = PSTATE_RUNNABLE;
    p->woke = true;
    smp_cpu()->need_resched = true;
}

/* Bring a thread back from its wait to take SIG, if it is waiting and SIG is
 * one it would take now.  One for which SIG is blocked keeps sleeping: woken,
 * it would come back from its wait to find nothing to take.  Says whether it
 * was woken.  proc_lock held */
static bool proc_wake_for_signal_locked(struct proc *t, int sig) {
    uint64_t bit = 1ULL << (uint32_t)sig;
    /* a thread in sigtimedwait wakes for a signal of its set, blocked or not */
    if (t->state != PSTATE_SLEEPING ||
        ((sig_actionable_mask(t) | t->sig_wait_set) & bit) == 0) {
        return false;
    }
    t->sleep_chan = NULL;
    t->wake_tick = 0;
    make_runnable_locked(t);
    return true;
}

/* Set a process-directed signal on the group: stays pending until a thread
 * that does not block it takes it at trap-return */
static void group_signal_locked(struct proc *leader, int sig, bool *woke_out) {
    struct sighand *sh = group_sighand_locked(leader);
    if (!sh || sh->sig_handlers[sig] != (uint64_t)(uintptr_t)SIG_IGN) {
        leader->sig_pending_grp |= (1ULL << (uint32_t)sig);
    }
    /* The threads that would take it now come back from their waits to find it */
    for (struct proc *t = leader; t; t = t->gnext) {
        *woke_out |= proc_wake_for_signal_locked(t, sig);
    }
}

/* --- Signals with a note, and the timers of POSIX --- */

#define NTIMERS 64

struct ktimer {
    struct proc *leader;      /* the process that made it; NULL: free */
    struct proc *thread;      /* SIGEV_THREAD_ID: the one thread it comes to */
    uint64_t     value;       /* what the signal carries */
    uint64_t     at;          /* the tick of the next expiry; 0: set to none */
    uint64_t     iv;          /* again every so many ticks; 0: once */
    uint32_t     id;
    uint32_t     overrun;     /* expiries whose signal was not sent, since the last settime */
    uint8_t      signo;       /* 0: SIGEV_NONE, which sends nothing */
    uint8_t      to_thread;
    uint8_t      clock;       /* 0: the time of day; the others the one clock of ticks */
    bool         out;         /* the signal of the last expiry has not been taken */
};

#define TICK_NS (1000000000UL / TIMER_HZ)

static uint64_t ns_to_ticks(uint64_t ns) {
    return ns == 0U ? 0U : (ns + TICK_NS - 1UL) / TICK_NS;
}

static uint64_t ticks_to_ns(uint64_t ticks) {
    return ticks * TICK_NS;
}

static struct ktimer ktimers[NTIMERS];
static uint32_t next_timer_id = 1;

#define SIGEV_SIGNAL    0
#define SIGEV_NONE      1
#define SIGEV_THREAD_ID 4

/* proc_lock held.  A note of a signal for the thread T, its own or its
 * process's where GROUP says so: the oldest place that is free, and false
 * where none is. */
static bool note_add(struct proc *t, bool group, const struct sig_note *n) {
    struct proc *led = t->leader ? t->leader : t;
    struct sig_note *ring = group ? led->notes_grp : t->notes;
    for (int i = 0; i < NSIG_NOTES; i++) {
        if (ring[i].sig == 0) {
            ring[i] = *n;
            return true;
        }
    }
    return false;
}

/* proc_lock held.  The oldest note of SIG waiting for T, its own first and
 * then its process's, taken away.  Says where it was, 1 the thread's, 2 the
 * process's, 0 none.  A timer whose signal is taken is told that its signal
 * is no longer out there. */
static int note_take(struct proc *t, int sig, struct sig_note *out) {
    struct proc *led = t->leader ? t->leader : t;
    for (int pass = 0; pass < 2; pass++) {
        struct sig_note *ring = (pass == 0) ? t->notes : led->notes_grp;
        for (int i = 0; i < NSIG_NOTES; i++) {
            if (ring[i].sig != (uint8_t)sig) {
                continue;
            }
            *out = ring[i];
            for (int j = i; j < NSIG_NOTES - 1; j++) {
                ring[j] = ring[j + 1];
            }
            ring[NSIG_NOTES - 1].sig = 0;
            if (out->code == SI_TIMER) {
                for (int k = 0; k < NTIMERS; k++) {
                    if (ktimers[k].leader == led && ktimers[k].id == out->timer_id) {
                        /* the expiries that went while this signal was out
                         * there are said by it, as Linux fills them in at
                         * the taking */
                        out->overrun = (int32_t)ktimers[k].overrun;
                        ktimers[k].out = false;
                    }
                }
            }
            return pass == 0 ? 1 : 2;
        }
    }
    return 0;
}

/* proc_lock held.  Where a note of SIG still waits for T: 1 its own, 2 its
 * process's, 0 nowhere.  A signal sent twice is two signals on Linux, and
 * each note left keeps the signal pending. */
static int notes_remain(struct proc *t, int sig) {
    struct proc *led = t->leader ? t->leader : t;
    for (int i = 0; i < NSIG_NOTES; i++) {
        if (t->notes[i].sig == (uint8_t)sig) {
            return 1;
        }
    }
    for (int i = 0; i < NSIG_NOTES; i++) {
        if (led->notes_grp[i].sig == (uint8_t)sig) {
            return 2;
        }
    }
    return 0;
}

/* proc_lock held.  SIG taken by T: where a note of it is left, it is pending
 * still, for the next taking */
static void note_keeps_pending(struct proc *t, int sig) {
    int where = notes_remain(t, sig);
    if (where == 1) {
        t->sig_pending |= (1ULL << (uint32_t)sig);
    } else if (where == 2) {
        struct proc *led = t->leader ? t->leader : t;
        led->sig_pending_grp |= (1ULL << (uint32_t)sig);
    }
}

/* proc_lock held.  Every note of SIG waiting for T, its own and its
 * process's, dropped: the signal is not going to be taken. */
static void notes_forget(struct proc *t, int sig) {
    struct sig_note n;
    while (note_take(t, sig, &n) != 0) {
    }
}

/* proc_lock held.  SIG to the thread T with a note of it: pending as
 * tgkill leaves it, the note kept where there is room, and the thread comes
 * back from its wait to take it.  Says whether the note was kept. */
static bool thread_signal_note_locked(struct proc *t, int sig, const struct sig_note *n, bool *woke) {
    if (t->sighand && t->sighand->sig_handlers[sig] != (uint64_t)(uintptr_t)SIG_IGN) {
        t->sig_pending |= (1ULL << (uint32_t)sig);
    }
    bool kept = note_add(t, false, n);
    *woke |= proc_wake_for_signal_locked(t, sig);
    return kept;
}

/* proc_lock held.  SIG to the process of the leader LED with a note of it,
 * for any thread of it that does not block it to take */
static bool group_signal_note_locked(struct proc *led, int sig, const struct sig_note *n, bool *woke) {
    struct sighand *sh = group_sighand_locked(led);
    if (!sh || sh->sig_handlers[sig] != (uint64_t)(uintptr_t)SIG_IGN) {
        led->sig_pending_grp |= (1ULL << (uint32_t)sig);
    }
    bool kept = note_add(led, true, n);
    for (struct proc *t = led; t; t = t->gnext) {
        *woke |= proc_wake_for_signal_locked(t, sig);
    }
    return kept;
}

int proc_sigqueueinfo(pid_t tgid, pid_t tid, int sig, const struct sig_note *note) {
    if (sig <= 0 || sig >= NSIG || sig == SIGKILL || sig == SIGSTOP || note->sig != (uint8_t)sig) {
        return -EINVAL;
    }
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    int rc = -ESRCH;
    for (int i = 0; i < NPROC && rc != 0; i++) {
        struct proc *t = &procs[i];
        if (!slot_live(t) || t->state == PSTATE_ZOMBIE || t->tgid != tgid) {
            continue;
        }
        if (tid != -1) {
            if (t->pid != tid || t->state == PSTATE_LIMBO) {
                continue;
            }
            if (!thread_signal_note_locked(t, sig, note, &woke)) {
                rc = -EAGAIN;
            } else {
                rc = 0;
            }
        } else if (t->leader == t) {
            if (!group_signal_note_locked(t, sig, note, &woke)) {
                rc = -EAGAIN;
            } else {
                rc = 0;
            }
        }
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    if (woke) {
        smp_wakeup_others();
    }
    return rc;
}

int proc_sigtimedwait(struct proc *p, uint64_t set, uint64_t ticks, bool timed,
                       int *sig_out, struct sig_note *note_out) {
    struct proc *led = p->leader ? p->leader : p;
    uint64_t deadline = timed ? timer_ticks() + ticks : 0;
    /* proc_lock as the other sleepers hold it across a sleep: by spin_lock,
     * which counts the interrupts it holds, and lets the count go at the
     * unlock.  The scheduler hands a thread it resumes its own take of the
     * lock, made so; given back by a thread that took it with
     * spin_lock_irqsave, that count was never let go, and was one more for
     * the CPU for ever: the witness of the lock order stopped at the first
     * sleep made this way, in this wait of the timers. */
    spin_lock(&proc_lock);
    for (;;) {
        uint64_t pending = (p->sig_pending | led->sig_pending_grp) & set;
        if (pending != 0) {
            int sig = 1;
            while ((pending & (1ULL << (uint32_t)sig)) == 0) {
                sig++;
            }
            uint64_t bit = 1ULL << (uint32_t)sig;
            if (p->sig_pending & bit) {
                p->sig_pending &= ~bit;
            } else {
                led->sig_pending_grp &= ~bit;
            }
            struct sig_note note;
            memset(&note, 0, sizeof(note));
            if (note_take(p, sig, &note) == 0) {
                /* a signal nothing was said of: the kernel's own, from no one */
                note.sig = (uint8_t)sig;
                note.code = SI_KERNEL;
            }
            note_keeps_pending(p, sig);
            p->sig_wait_set = 0;
            spin_unlock(&proc_lock);
            *sig_out = sig;
            *note_out = note;
            return 0;
        }
        if (sig_actionable_mask(p) != 0) {
            /* another signal is to be taken at the return to user: it cuts
             * the wait short, and the call says so */
            p->sig_wait_set = 0;
            spin_unlock(&proc_lock);
            return -EINTR;
        }
        int64_t left = timed ? (int64_t)(deadline - timer_ticks()) : 1;
        if (left <= 0) {
            p->sig_wait_set = 0;
            spin_unlock(&proc_lock);
            return -EAGAIN;
        }
        p->sig_wait_set = set;
        proc_sleep_timeout(&p->sig_wait_set, &proc_lock, timed ? (uint64_t)left : 0);
        /* woken: the lock is ours again, and the question is asked anew */
        p->sig_wait_set = 0;
    }
}

/* The timers of POSIX: one table, an entry for each, found by its id.  The
 * ticks of the timer are the clock of them all, whatever clock was named. */

/* proc_lock held.  The timer ID of the process LED, or NULL where there is none */
static struct ktimer *timer_of(struct proc *led, int id) {
    for (int i = 0; i < NTIMERS; i++) {
        if (ktimers[i].leader == led && ktimers[i].id == (uint32_t)id) {
            return &ktimers[i];
        }
    }
    return NULL;
}

/* proc_lock held.  The tick: every timer set and due goes off, and starts
 * again where it has an interval.  Its signal is queued with a note of it,
 * unless the one before is still out there: then this expiry is counted. */
static void timers_tick_locked(uint64_t now, bool *woke) {
    for (int i = 0; i < NTIMERS; i++) {
        if (ktimers[i].leader == NULL || ktimers[i].at == 0U || now < ktimers[i].at) {
            continue;
        }
        ktimers[i].at = (ktimers[i].iv != 0U) ? now + ktimers[i].iv : 0U;
        if (ktimers[i].signo == 0 || !slot_live(ktimers[i].leader)) {
            continue;
        }
        if (ktimers[i].out) {
            ktimers[i].overrun++;
            continue;
        }
        struct sig_note note;
        memset(&note, 0, sizeof(note));
        note.sig = ktimers[i].signo;
        note.code = SI_TIMER;
        note.timer_id = ktimers[i].id;
        note.overrun = (int32_t)ktimers[i].overrun;
        note.value = ktimers[i].value;
        if (ktimers[i].to_thread && slot_live(ktimers[i].thread) &&
            ktimers[i].thread->state != PSTATE_ZOMBIE && ktimers[i].thread->state != PSTATE_LIMBO) {
            thread_signal_note_locked(ktimers[i].thread, ktimers[i].signo, &note, woke);
        } else if (!ktimers[i].to_thread) {
            group_signal_note_locked(ktimers[i].leader, ktimers[i].signo, &note, woke);
        }
        ktimers[i].out = true;
    }
}

static int timer_clock_ok(int clock) {
    return clock == 0 || clock == 1 || clock == 4 || clock == 7;   /* realtime, monotonic, raw, boot */
}

int proc_timer_create(struct proc *p, int clock, int signo, int notify, uint64_t value,
                       pid_t tid, int *id_out) {
    struct proc *led = p->leader ? p->leader : p;
    if (!timer_clock_ok(clock) || notify == 2 || notify == 3 || notify < 0 || notify > 4) {
        return -EINVAL;
    }
    if ((notify == SIGEV_SIGNAL || notify == SIGEV_THREAD_ID) &&
        (signo <= 0 || signo >= NSIG || signo == SIGKILL || signo == SIGSTOP)) {
        return -EINVAL;
    }
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    struct proc *thread = NULL;
    if (notify == SIGEV_THREAD_ID) {
        for (struct proc *t = led; t; t = t->gnext) {
            if (slot_live(t) && t->pid == tid && t->state != PSTATE_ZOMBIE && t->state != PSTATE_LIMBO) {
                thread = t;
            }
        }
        if (!thread) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return -EINVAL;
        }
    }
    struct ktimer *t = NULL;
    for (int i = 0; i < NTIMERS && !t; i++) {
        if (ktimers[i].leader == NULL) {
            t = &ktimers[i];
        }
    }
    if (!t) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -ENOMEM;
    }
    memset(t, 0, sizeof(*t));
    t->leader = led;
    t->thread = thread;
    t->value = value;
    t->id = next_timer_id++;
    t->signo = (notify == SIGEV_NONE) ? 0U : (uint8_t)signo;
    t->to_thread = (notify == SIGEV_THREAD_ID) ? 1U : 0U;
    t->clock = (uint8_t)clock;
    *id_out = (int)t->id;
    spin_unlock_irqrestore(&proc_lock, daif);
    if (woke) {
        smp_wakeup_others();
    }
    return 0;
}

int proc_timer_delete(struct proc *p, int id) {
    struct proc *led = p->leader ? p->leader : p;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    struct ktimer *t = timer_of(led, id);
    if (!t) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -EINVAL;
    }
    t->leader = NULL;
    spin_unlock_irqrestore(&proc_lock, daif);
    return 0;
}

/* The times in nanoseconds, as the calls take them; VALUE_NS is of the clock
 * the timer was made with where ABSOLUTE says so, and of now where it does
 * not.  A time of the past is now.  The ticks of the timer are ten million
 * nanoseconds, and a time rounded up to the next of them. */
int proc_timer_settime(struct proc *p, int id, uint64_t value_ns, uint64_t iv_ns, bool absolute,
                       uint64_t *old_value_ns, uint64_t *old_iv_ns) {
    struct proc *led = p->leader ? p->leader : p;
    uint64_t now = timer_ticks();
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    struct ktimer *t = timer_of(led, id);
    if (!t) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -EINVAL;
    }
    uint64_t now_ns = (t->clock == 0U) ? timer_walltime_ns() : timer_mono_ns();
    bool gone_by = absolute && value_ns <= now_ns;
    uint64_t value = absolute ? (gone_by ? 0U : value_ns - now_ns) : value_ns;
    *old_value_ns = (t->at > now) ? ticks_to_ns(t->at - now) : 0U;
    *old_iv_ns = ticks_to_ns(t->iv);
    /* an absolute time that has gone by is now: at the next tick's scan */
    t->at = (gone_by || value != 0U) ? now + ns_to_ticks(value) : 0U;
    t->iv = ns_to_ticks(iv_ns);
    t->overrun = 0U;
    t->out = false;
    spin_unlock_irqrestore(&proc_lock, daif);
    return 0;
}

int proc_timer_gettime(struct proc *p, int id, uint64_t *value_ns, uint64_t *iv_ns) {
    struct proc *led = p->leader ? p->leader : p;
    uint64_t now = timer_ticks();
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    struct ktimer *t = timer_of(led, id);
    if (!t) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -EINVAL;
    }
    *value_ns = (t->at > now) ? ticks_to_ns(t->at - now) : 0U;
    *iv_ns = ticks_to_ns(t->iv);
    spin_unlock_irqrestore(&proc_lock, daif);
    return 0;
}

int proc_timer_getoverrun(struct proc *p, int id, int *overrun) {
    struct proc *led = p->leader ? p->leader : p;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    struct ktimer *t = timer_of(led, id);
    if (!t) {
        spin_unlock_irqrestore(&proc_lock, daif);
        return -EINVAL;
    }
    *overrun = (int)t->overrun;
    spin_unlock_irqrestore(&proc_lock, daif);
    return 0;
}

/* Every timer of the process LED is gone: it has no thread left.  A signal
 * of one that is out there stays, as Linux keeps it. */
void proc_timers_release(struct proc *leader) {
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NTIMERS; i++) {
        if (ktimers[i].leader == leader) {
            ktimers[i].leader = NULL;
        }
    }
    spin_unlock_irqrestore(&proc_lock, daif);
}

/* Resume every thread of a group that SIGCONT reaches */
static void group_continue_locked(struct proc *leader, bool *woke_out) {
    bool was_stopped = leader->group_stop_sig != 0;
    for (struct proc *t = leader; t; t = t->gnext) {
        if (t->state == PSTATE_STOPPED) {
            make_runnable_locked(t);
            was_stopped = true;
            *woke_out = true;
        }
        /* Stop signals are superseded by the continue */
        t->sig_pending &= ~((1ULL << SIGTSTP) | (1ULL << SIGTTIN) | (1ULL << SIGTTOU) |
                            (1ULL << SIGSTOP));
    }
    /* Only a group that was stopped reports a continue; the parent's
     * waitpid(WCONTINUED) sleepers are woken like for a stop. */
    leader->continued = was_stopped;
    leader->sig_pending_grp &= ~((1ULL << SIGTSTP) | (1ULL << SIGTTIN) | (1ULL << SIGTTOU) |
                                 (1ULL << SIGSTOP));
    leader->group_stop_sig = 0; /* whole-group stop superseded */
    if (was_stopped) {
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = &procs[i];
            if (slot_live(q) && q->leader == q && q->tgid == leader->ppid) {
                for (struct proc *t = q; t; t = t->gnext) {
                    *woke_out |= proc_wakeup_locked(t);
                }
                break;
            }
        }
    }
    struct sighand *sh = group_sighand_locked(leader);
    if (sh && sh->sig_handlers[SIGCONT] != (uint64_t)(uintptr_t)SIG_DFL &&
        sh->sig_handlers[SIGCONT] != (uint64_t)(uintptr_t)SIG_IGN) {
        leader->sig_pending_grp |= (1ULL << SIGCONT);
    }
}

/* Mark every live thread of the group for death (SIGKILL semantics) */
static void group_kill_locked(struct proc *leader, bool *woke_out) {
    for (struct proc *t = leader; t; t = t->gnext) {
        if (!slot_live(t) || t->state == PSTATE_ZOMBIE) {
            continue;
        }
        t->dying = true;
        t->sig_pending |= (1ULL << SIGKILL);
        if (t->state == PSTATE_SLEEPING || t->state == PSTATE_STOPPED) {
            t->sleep_chan = NULL;
            t->wake_tick = 0;
            make_runnable_locked(t);
            *woke_out = true;
        }
    }
}

/* Deliver a signal to every member of a process group (kill(-pgrp)/killpg).
 * Must be called with proc_lock held. */
static int kill_pgrp_locked(pid_t pgrp, int sig, bool *woke_out) {
    int delivered = 0;
    for (int i = 0; i < NPROC; i++) {
        struct proc *leader = &procs[i];
        if (!slot_live(leader) || leader->leader != leader ||
            leader->pgrp != pgrp) {
            continue;
        }
        if (leader->tgid == 1 && sig == SIGKILL) {
            continue;
        }
        if (leader->state == PSTATE_ZOMBIE) {
            continue;
        }
        delivered++;
        if (sig == 0) {
            continue; /* nothing to send: the group is there to send to */
        }
        if (sig == SIGCONT) {
            group_continue_locked(leader, woke_out);
        } else if (sig == SIGKILL) {
            group_kill_locked(leader, woke_out);
        } else {
            group_signal_locked(leader, sig, woke_out);
        }
    }
    return delivered > 0 ? 0 : -ESRCH;
}

int proc_kill_pgrp(pid_t pgrp, int sig) {
    if (sig < 0 || sig >= NSIG) {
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

/* A controlling terminal hung up: its controlling process (the session
 * leader) gets SIGHUP + SIGCONT; its jobs hear it from the leader. */
void proc_hangup_session(pid_t sid) {
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NPROC; i++) {
        struct proc *leader = &procs[i];
        if (leader->leader != leader || leader->tgid != sid || leader->sid != sid ||
            !slot_live(leader) || leader->state == PSTATE_ZOMBIE) {
            continue;
        }
        group_signal_locked(leader, SIGHUP, &woke);
        bool w2 = false;
        group_continue_locked(leader, &w2);
        woke |= w2;
        break;
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    if (woke) {
        smp_wakeup_others();
    }
}

int proc_kill(pid_t pid, int sig) {
    /* Signal 0 sends nothing: it says whether there is a process to send to,
     * which a shell asks of its own with kill -0 */
    if (sig < 0 || sig >= NSIG) {
        return -EINVAL;
    }
    if (pid == 0) {
        /* The group of the caller, the caller among them: vim stops itself
         * with kill(0, SIGTSTP) and takes the signal in its own handler */
        struct proc *me = proc_current();
        return proc_kill_pgrp(me ? me->pgrp : 0, sig);
    }
    if (pid == -1) {
        /* Broadcast to every group except init and ourselves */
        bool any = false;
        bool woke = false;
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        struct proc *me = proc_current();
        pid_t me_tgid = me ? me->tgid : 0;
        for (int i = 0; i < NPROC; i++) {
            struct proc *p = &procs[i];
            if (!slot_live(p) || p->leader != p ||
                p->tgid <= 1 || p->tgid == me_tgid) {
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
        if (!slot_live(p) || p->leader != p || p->tgid != pid) {
            continue;
        }
        if (p->tgid == 1 && sig == SIGKILL) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return -EPERM;
        }
        if (p->state == PSTATE_ZOMBIE) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return 0;
        }
        if (sig == 0) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return 0;
        }
        if (sig == SIGCONT) {
            group_continue_locked(p, &woke);
        } else if (sig == SIGKILL) {
            group_kill_locked(p, &woke);
        } else {
            group_signal_locked(p, sig, &woke);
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

/* tgkill(tgid, tid, sig): thread-directed delivery */
int proc_tgkill(pid_t tgid, pid_t tid, int sig) {
    if (sig <= 0 || sig >= NSIG || tgid <= 0 || tid <= 0) {
        return -EINVAL;
    }
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NPROC; i++) {
        struct proc *t = &procs[i];
        if (!slot_live(t) || t->state == PSTATE_ZOMBIE ||
            t->state == PSTATE_LIMBO || t->pid != tid || t->tgid != tgid) {
            continue;
        }
        if (t->tgid == 1 && sig == SIGKILL) {
            spin_unlock_irqrestore(&proc_lock, daif);
            return -EPERM;
        }
        if (t->sighand->sig_handlers[sig] != (uint64_t)(uintptr_t)SIG_IGN) {
            t->sig_pending |= (1ULL << (uint32_t)sig);
        }
        if (sig == SIGCONT) {
            /* A SIGCONT is the group's, however it is sent: every thread
             * stopped is continued, as Linux does for pthread_kill */
            group_continue_locked(t->leader, &woke);
        } else {
            woke |= proc_wake_for_signal_locked(t, sig);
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

/* --- Who a thread is --- */

bool proc_is_root(struct proc *p) {
    return p->euid == 0;
}

void proc_get_ids(struct proc *p, bool user, struct proc_ids *out) {
    if (user) {
        out->real = p->uid;
        out->effective = p->euid;
        out->saved = p->suid;
    } else {
        out->real = p->gid;
        out->effective = p->egid;
        out->saved = p->sgid;
    }
}

/* setresuid and setresgid: each of -1 keeps what was there; root may name
 * anyone, and the effective one, where it moves, takes the one for files
 * with it.  proc_lock is not taken: a thread's identity is its own, and the
 * words are written one after another in the order a reader would want */
static int set_ids(struct proc *p, bool user, uint32_t r, uint32_t e, uint32_t s) {
    /* a disk of ext2 keeps sixteen bits of an id, and no file is to have on
     * it an owner other than the one it was told to have */
    if ((r != (uint32_t)-1 && r > 65535U) || (e != (uint32_t)-1 && e > 65535U) ||
        (s != (uint32_t)-1 && s > 65535U)) {
        return -EINVAL;
    }
    struct proc_ids old;
    proc_get_ids(p, user, &old);
    bool root = proc_is_root(p);
    if (!root) {
        bool ok = (r == (uint32_t)-1 || r == old.real || r == old.effective || r == old.saved) &&
                  (e == (uint32_t)-1 || e == old.effective || e == old.real || e == old.saved) &&
                  (s == (uint32_t)-1 || s == old.saved || s == old.real || s == old.effective);
        if (!ok) {
            return -EPERM;
        }
    }
    struct proc_ids now = old;
    if (r != (uint32_t)-1) {
        now.real = r;
    }
    if (e != (uint32_t)-1) {
        now.effective = e;
    }
    if (s != (uint32_t)-1) {
        now.saved = s;
    }
    if (user) {
        p->uid = now.real;
        p->euid = now.effective;
        p->suid = now.saved;
        p->fsuid = now.effective;
    } else {
        p->gid = now.real;
        p->egid = now.effective;
        p->sgid = now.saved;
        p->fsgid = now.effective;
    }
    return 0;
}

int proc_setresuid(struct proc *p, uint32_t r, uint32_t e, uint32_t s) {
    return set_ids(p, true, r, e, s);
}

int proc_setresgid(struct proc *p, uint32_t r, uint32_t e, uint32_t s) {
    return set_ids(p, false, r, e, s);
}

/* setreuid: the saved one becomes the new effective one where the real one
 * moves or where the effective one is set to what the real one is not */
int proc_setreuid(struct proc *p, uint32_t r, uint32_t e) {
    uint32_t s = (uint32_t)-1;
    if (r != (uint32_t)-1 || (e != (uint32_t)-1 && e != p->uid)) {
        s = (e != (uint32_t)-1) ? e : p->euid;
    }
    return set_ids(p, true, r, e, s);
}

int proc_setregid(struct proc *p, uint32_t r, uint32_t e) {
    uint32_t s = (uint32_t)-1;
    if (r != (uint32_t)-1 || (e != (uint32_t)-1 && e != p->gid)) {
        s = (e != (uint32_t)-1) ? e : p->egid;
    }
    return set_ids(p, false, r, e, s);
}

/* setuid: root becomes UID whole, the three of it; another moves its
 * effective one to its real or its saved one, which stay as they were */
int proc_setuid(struct proc *p, uint32_t id) {
    if (proc_is_root(p)) {
        return set_ids(p, true, id, id, id);
    }
    return set_ids(p, true, (uint32_t)-1, id, (uint32_t)-1);
}

int proc_setgid(struct proc *p, uint32_t id) {
    if (proc_is_root(p)) {
        return set_ids(p, false, id, id, id);
    }
    return set_ids(p, false, (uint32_t)-1, id, (uint32_t)-1);
}

uint32_t proc_setfsuid(struct proc *p, uint32_t id) {
    uint32_t old = p->fsuid;
    if (id <= 65535U && (proc_is_root(p) || id == p->uid || id == p->euid || id == p->suid ||
                         id == p->fsuid)) {
        p->fsuid = id;
    }
    return old;
}

uint32_t proc_setfsgid(struct proc *p, uint32_t id) {
    uint32_t old = p->fsgid;
    if (id <= 65535U && (proc_is_root(p) || id == p->gid || id == p->egid || id == p->sgid ||
                         id == p->fsgid)) {
        p->fsgid = id;
    }
    return old;
}

void proc_exec_identity(struct proc *p, uint32_t mode, uint32_t uid, uint32_t gid) {
    if (mode & S_ISUID) {
        p->euid = uid;
        p->suid = uid;
        p->fsuid = uid;
    }
    if (mode & S_ISGID) {
        p->egid = gid;
        p->sgid = gid;
        p->fsgid = gid;
    }
}

/* Deliver a signal to the console's foreground group */
void tty_signal_fg_pgrp(int sig) {
    struct tty *con = tty_console();
    pid_t fg = tty_tcgetpgrp_tty(con);
    if (fg > 0) {
        proc_kill_pgrp(fg, sig);
    }
}

/* True when a process would read the console from a background group */
bool tty_background_reader(struct proc *p) {
    return tty_background_reader_tty(tty_console(), p);
}

/* True when a session owns the console and has a foreground group */
bool tty_has_foreground(void) {
    struct tty *con = tty_console();
    return tty_session_of(con) != 0 && tty_tcgetpgrp_tty(con) != 0;
}

/* --- Scheduler & process lifecycle --- */

void proc_spawn_init(const char *path) {
    struct proc *p = alloc_proc();
    if (!p) {
        kpanic("proc_spawn_init: no proc slot");
    }
    p->tgid = p->pid;
    p->leader = p;
    p->nthreads = 1;
    p->ppid = 0;
    p->pgrp = p->pid; /* init is its own session/group leader */
    p->sid  = p->pid;
    p->fsx = fsx_create();
    p->sighand = sighand_create();
    p->fdtab = fdtab_create();
    p->mm = mm_create();
    if (!p->fsx || !p->sighand || !p->fdtab || !p->mm) {
        kpanic("proc_spawn_init: out of memory");
    }
    p->fsx->cwd = fs_inode_get(fs_start_root());
    p->fdtab->ofile[0] = fs_open_console(O_RDONLY);
    p->fdtab->ofile[1] = fs_open_console(O_WRONLY);
    p->fdtab->ofile[2] = fs_open_console(O_WRONLY);
    if (!p->fdtab->ofile[0] || !p->fdtab->ofile[1] || !p->fdtab->ofile[2]) {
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
    slot_go_alive(p);
    spin_unlock_irqrestore(&proc_lock, daif);
    smp_wakeup_others();
}

/* Scheduler reaper: free DEAD slots (dead threads whose kernel stack is no
 * longer in play).  Leader slots in limbo (group still has live threads) are
 * kept as the group anchor. */
static void proc_reap_dead_locked(void) {
    if (dead_count == 0) {
        return;
    }
    for (int i = 0; i < NPROC; i++) {
        struct proc *p = &procs[i];
        if (p->state != PSTATE_DEAD) {
            continue;
        }
        if (p->leader == p && p->nthreads > 0) {
            continue; /* leader anchors a live group */
        }
        epoch_changes(i);
        memset(p, 0, sizeof(*p));
        dead_count--;
        epoch_whole_again(i);
    }
}

/* Scheduler: per-CPU TTBR0 tracking skips the write + TLB flush when
 * switching between threads of the same address space */

/* The picks of woken processes one after another, by all the CPUs together.
 * After as many as there are CPUs of, the next pick is the round-robin's, so
 * that a process that never sleeps goes on under any number of wakes.
 * proc_lock held */
static uint32_t woke_picks;

void proc_scheduler(void) {
    struct cpu *c = smp_cpu();
    irq_disable();
    c->cur_pt = mmu_kernel_pt();

    for (;;) {
        struct proc *chosen = NULL;

        spin_lock(&proc_lock);
        /* A process that was woken goes first, and the round-robin stays
         * where it is for the others. */
        if (woke_picks < smp_online_cpus()) {
            for (int i = 0; i < NPROC; i++) {
                if (procs[i].state == PSTATE_RUNNABLE && procs[i].woke) {
                    chosen = &procs[i];
                    woke_picks++;
                    break;
                }
            }
        }
        if (!chosen) {
            for (int i = 0; i < NPROC; i++) {
                int idx = (rr_cursor + i) % NPROC;
                if (procs[idx].state == PSTATE_RUNNABLE) {
                    rr_cursor = (idx + 1) % NPROC;
                    chosen = &procs[idx];
                    woke_picks = 0;
                    break;
                }
            }
        }
        if (chosen) {
            chosen->state = PSTATE_RUNNING;
            chosen->cpu_id = c->id;
            c->current = chosen;
            /* What was woken before this pick has had its turn.  A process
             * that this CPU wakes while the chosen one runs gives way to it
             * before user mode; one woken before does not make it give way */
            c->need_resched = false;
            struct mm *m = chosen->mm;
            uint64_t *pt = m ? m->pagetable : NULL;
            if (pt != c->cur_pt) {
                mmu_switch(pt);
                c->cur_pt = pt;
            }
            fp_restore(&chosen->fp);

            /* Keep proc_lock held across swtch(); resumed process releases it */
            lo_check_swtch(&proc_lock, __FILE__, __LINE__);
            swtch(&c->sched_ctx, &chosen->ctx);

            /* Returned from process with proc_lock held */
            fp_save(&chosen->fp);
            c->current = NULL;
            if (c->cur_pt != mmu_kernel_pt()) {
                mmu_switch(mmu_kernel_pt());
                c->cur_pt = mmu_kernel_pt();
            }
            proc_reap_dead_locked();
            spin_unlock(&proc_lock);
        } else {
            /* No runnable process: nothing is to be given way to, and what
             * set the flag has been served.  Wait for timer, UART, or SGI
             * interrupt */
            c->need_resched = false;
            spin_unlock(&proc_lock);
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
    p->woke = false; /* it had its slice: it takes its turn with the rest */
    lo_check_swtch(&proc_lock, __FILE__, __LINE__);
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
            /* lk may be held under either IRQ discipline (spin_lock or
             * spin_lock_irqsave); release it raw so the push_off/pop_off
             * accounting stays balanced and IRQ state is untouched. */
            spin_unlock_raw(lk);
        }
    }

    p->sleep_chan = chan;
    p->state = PSTATE_SLEEPING;
    lo_check_swtch(&proc_lock, __FILE__, __LINE__);
    swtch(&p->ctx, &smp_cpu()->sched_ctx);
    p->sleep_chan = NULL;

    bool woke = false;
    join_group_stop_locked(p, &woke);
    if (lk != &proc_lock) {
        spin_unlock(&proc_lock);
        if (lk) {
            spin_lock_raw(lk);
        }
    }
    if (woke) {
        smp_wakeup_others();
    }
}

void proc_sleep(void *chan) {
    proc_sleep_unlock(chan, NULL);
}

/* Sleep on chan with an optional timeout; caller holds `lk` (the same lock
 * the waker holds while changing the awaited condition) or NULL.  Lock
 * discipline: proc_lock is taken first, then lk is released, so a waker
 * holding lk cannot complete its wakeup until we are registered as sleeping. */
void proc_sleep_timeout(void *chan, struct spinlock *lk, uint64_t ticks) {
    struct proc *p = proc_current();
    if (!p) {
        return;
    }
    if (lk != &proc_lock) {
        spin_lock(&proc_lock);
        /* A signal actionable now must not be lost inside the sleep */
        if (lk) {
            spin_unlock_raw(lk);
        }
    }

    p->sleep_chan = chan;
    if (ticks > 0) {
        p->wake_tick = timer_ticks() + ticks;
    }
    p->state = PSTATE_SLEEPING;
    lo_check_swtch(&proc_lock, __FILE__, __LINE__);
    swtch(&p->ctx, &smp_cpu()->sched_ctx);
    p->sleep_chan = NULL;
    p->wake_tick = 0;

    bool woke = false;
    join_group_stop_locked(p, &woke);
    if (lk != &proc_lock) {
        spin_unlock(&proc_lock);
        if (lk) {
            spin_lock_raw(lk);
        }
    }
    if (woke) {
        smp_wakeup_others();
    }
}

void proc_lock_take(void) {
    spin_lock(&proc_lock);
}

void proc_lock_give(void) {
    spin_unlock(&proc_lock);
}

void proc_sleep_registered(void *chan, uint64_t deadline_tick) {
    struct proc *p = proc_current();
    p->sleep_chan = chan;
    if (deadline_tick > 0) {
        p->wake_tick = deadline_tick;
    }
    p->state = PSTATE_SLEEPING;
    lo_check_swtch(&proc_lock, __FILE__, __LINE__);
    swtch(&p->ctx, &smp_cpu()->sched_ctx);
    /* Resumed: proc_lock handed to us per the scheduler convention */
    p->sleep_chan = NULL;
    p->wake_tick = 0;
    bool woke = false;
    join_group_stop_locked(p, &woke);
    if (woke) {
        smp_wakeup_others();
    }
}

void proc_sleep_ticks(uint64_t ticks) {
    struct proc *p = proc_current();
    if (!p || ticks == 0) {
        return;
    }
    spin_lock(&proc_lock);
    if (sig_actionable_mask(p) != 0 || p->dying) {
        spin_unlock(&proc_lock);
        return;
    }
    proc_sleep_timeout(NULL, &proc_lock, ticks);
    /* Resumed (timeout or signal): proc_lock is still held by convention */
    spin_unlock(&proc_lock);
}

/* Sleep the whole of TICKS: the sleep of the Malix ABI.  Woken before the
 * time by a signal that would stop it, the sleeper stops where it is, with
 * the marks the signal check on the way back to user mode gives a stop, and
 * sleeps what is left when it is continued.  Until it did, the wait was
 * given up on any signal and the call answered 0: a `sleep` stopped with
 * Ctrl-Z was over the moment `bg` ran it again, the stop coming on its way
 * out of the call.  Any other signal ends the wait as before, for the way
 * back to user mode to take.  The nanosleeps of the Linux ABI keep theirs:
 * a program there is told the time left and sleeps again itself. */
static void proc_stop_self(int sig);

void proc_sleep_whole(uint64_t ticks) {
    struct proc *p = proc_current();
    if (!p || ticks == 0) {
        return;
    }
    uint64_t deadline = timer_ticks() + ticks;
    for (;;) {
        spin_lock(&proc_lock);
        if (p->dying) {
            spin_unlock(&proc_lock);
            return;
        }
        uint64_t pending = sig_actionable_mask(p);
        if (pending != 0) {
            int sig = 0;
            for (int s = 1; s < NSIG; s++) {
                if (pending & (1ULL << s)) {
                    sig = s;
                    break;
                }
            }
            bool stops = (sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU) &&
                         p->sighand && p->sighand->sig_handlers[sig] == (uint64_t)(uintptr_t)SIG_DFL;
            if (!stops) {
                spin_unlock(&proc_lock);
                return;
            }
            uint64_t bit = 1ULL << (uint32_t)sig;
            bool own = (p->sig_pending & bit) != 0;
            if (own) {
                p->sig_pending &= ~bit;
                p->leader->sig_pending_grp |= bit; /* stays group-wide until SIGCONT */
            }
            p->leader->group_stop_sig = (uint8_t)sig;
            p->leader->stop_reported = false;
            p->leader->continued = false;
            spin_unlock(&proc_lock);
            proc_stop_self(sig);
            continue;
        }
        int64_t left = (int64_t)(deadline - timer_ticks());
        if (left <= 0) {
            spin_unlock(&proc_lock);
            return;
        }
        proc_sleep_registered(NULL, (uint64_t)left);
        /* Resumed (timeout or signal): proc_lock is still held by convention */
        spin_unlock(&proc_lock);
    }
}

static bool proc_wakeup_locked(void *chan) {
    if (!chan) {
        return false;
    }
    bool woke = false;
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].state == PSTATE_SLEEPING && procs[i].sleep_chan == chan) {
            procs[i].sleep_chan = NULL;
            procs[i].wake_tick = 0;
            make_runnable_locked(&procs[i]);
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

/* Wake one specific sleeper (futex): must be called with proc_lock held */
void proc_wake_one_locked(struct proc *w) {
    if (w->state == PSTATE_SLEEPING) {
        w->sleep_chan = NULL;
        w->wake_tick = 0;
        make_runnable_locked(w);
    }
}

static bool scan_timeouts_locked(uint64_t now);

/* The interval timers of the process, on the leader's slot.  The value told
 * back for the real one is the time to it still; for the other two the count
 * as it stands. */
int proc_setitimer(struct proc *p, int which, uint64_t value, uint64_t interval,
                   uint64_t *old_value, uint64_t *old_interval) {
    if (which < ITIMER_REAL || which > ITIMER_PROF) {
        return -EINVAL;
    }
    struct proc *led = p->leader ? p->leader : p;
    uint64_t now = timer_ticks();
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    switch (which) {
    case ITIMER_REAL:
        *old_value = (led->it_real_at > now) ? led->it_real_at - now : 0U;
        *old_interval = led->it_real_iv;
        led->it_real_at = (value != 0U) ? now + value : 0U;
        led->it_real_iv = (uint32_t)interval;
        break;
    case ITIMER_VIRTUAL:
        *old_value = led->it_virt_left;
        *old_interval = led->it_virt_iv;
        led->it_virt_left = (uint32_t)value;
        led->it_virt_iv = (uint32_t)interval;
        break;
    default:
        *old_value = led->it_prof_left;
        *old_interval = led->it_prof_iv;
        led->it_prof_left = (uint32_t)value;
        led->it_prof_iv = (uint32_t)interval;
        break;
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    return 0;
}

int proc_getitimer(struct proc *p, int which, uint64_t *value, uint64_t *interval) {
    if (which < ITIMER_REAL || which > ITIMER_PROF) {
        return -EINVAL;
    }
    struct proc *led = p->leader ? p->leader : p;
    uint64_t now = timer_ticks();
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    switch (which) {
    case ITIMER_REAL:
        *value = (led->it_real_at > now) ? led->it_real_at - now : 0U;
        *interval = led->it_real_iv;
        break;
    case ITIMER_VIRTUAL:
        *value = led->it_virt_left;
        *interval = led->it_virt_iv;
        break;
    default:
        *value = led->it_prof_left;
        *interval = led->it_prof_iv;
        break;
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    return 0;
}

/* The tick the timeouts were last scanned in.  One scan to a tick, by
 * whichever CPU takes its timer interrupt first: it was CPU 0's alone, and a
 * sleep ended late by as long as CPU 0 had its interrupts off for a disk
 * operation under a lock (a tenth of a second and more under a build). */
static uint64_t scan_tick;

/* proc_lock held: a tick run by a thread of the group LED, for its virtual and
 * its profiling timer, each of which goes off when its count comes to zero
 * and starts again where it has an interval.  Whether a thread came back
 * from a wait for the signal. */
static bool itimer_tick_locked(struct proc *led) {
    bool woke = false;
    if (led->it_prof_left != 0U && --led->it_prof_left == 0U) {
        group_signal_locked(led, SIGPROF, &woke);
        led->it_prof_left = led->it_prof_iv;
    }
    if (led->it_virt_left != 0U && --led->it_virt_left == 0U) {
        group_signal_locked(led, SIGVTALRM, &woke);
        led->it_virt_left = led->it_virt_iv;
    }
    return woke;
}

void proc_tick(void) {
    struct proc *cur = proc_current();
    if (cur) {
        cur->ticks++;
    }
    /* The process whose thread was interrupted counts the tick for its
     * virtual and its profiling timer, where it has one: looked at without
     * the lock, for no process has one most of the time, and counted under it */
    struct proc *counting = (cur && cur->leader &&
                             (cur->leader->it_virt_left != 0U || cur->leader->it_prof_left != 0U))
                            ? cur->leader : NULL;

    uint64_t now = timer_ticks();
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    if (counting) {
        woke = itimer_tick_locked(counting);
    }
    if (now != scan_tick) {
        scan_tick = now;
        woke |= scan_timeouts_locked(now);
        timers_tick_locked(now, &woke);
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    if (woke) {
        smp_wakeup_others();
    }
}

/* proc_lock held: wake every sleeper whose tick has come, and raise SIGALRM
 * in every process whose real timer is due, which starts again where it has
 * an interval */
static bool scan_timeouts_locked(uint64_t now) {
    bool woke = false;
    for (int i = 0; i < NPROC; i++) {
        if (procs[i].it_real_at != 0U && now >= procs[i].it_real_at) {
            procs[i].it_real_at = (procs[i].it_real_iv != 0U) ? now + procs[i].it_real_iv : 0U;
            if (slot_live(&procs[i])) {
                group_signal_locked(&procs[i], SIGALRM, &woke);
            }
        }
        if (procs[i].state == PSTATE_SLEEPING &&
            procs[i].wake_tick != 0 &&
            now >= procs[i].wake_tick) {
            procs[i].wake_tick = 0;
            procs[i].sleep_chan = NULL;
            make_runnable_locked(&procs[i]);
            woke = true;
        }
    }
    return woke;
}

/* --- fork / clone --- */

pid_t proc_fork(struct trap_frame *tf) {
    return proc_clone(tf, 0, 0, 0, 0, 0);
}

pid_t proc_clone(struct trap_frame *tf, uint64_t flags, uint64_t newsp,
                 uint64_t parent_tidptr, uint64_t tls, uint64_t child_tidptr) {
    struct proc *parent = proc_current();
    bool thread = (flags & CLONE_THREAD) != 0;
    bool share_vm = (flags & CLONE_VM) != 0;
    struct proc *child = alloc_proc();
    if (!child) {
        return -EAGAIN;
    }

    if (!share_vm) {
        /* fork-style: fresh COW address space.  The copy of the page tables,
         * the cursors and the mappings runs under parent->mm->lock so a
         * sibling thread on another CPU cannot break COW or install PTEs
         * mid-copy and hand the child a stale PTE whose ref was already
         * dropped. */
        /* The child's context of files, its handlers of signals and its
         * table of descriptors are copied first: none of them is the
         * business of the lock of the parent's space, and two of the three
         * take the lock of the files, which every read and write of the disk
         * holds across the operation.  A fork held the lock of its space
         * through all of them, and under a build waited there for the disk
         * as many times: 134 ms at its longest in the desktop load, 0.25 ms
         * of it in the page tables. */
        int rc = fsx_copy_from(child, parent);
        if (rc == 0) {
            rc = sighand_copy_from(child, parent);
        }
        if (rc == 0) {
            rc = fdtab_copy_from(child, parent);
        }
        if (rc != 0) {
            fork_copies_release(child);
            uint64_t daif = spin_lock_irqsave(&proc_lock);
            child->state = PSTATE_UNUSED;
            spin_unlock_irqrestore(&proc_lock, daif);
            return rc;
        }
        uint64_t *pt = mmu_create_user_pt();
        if (!pt) {
            fork_copies_release(child);
            uint64_t daif = spin_lock_irqsave(&proc_lock);
            child->state = PSTATE_UNUSED;
            spin_unlock_irqrestore(&proc_lock, daif);
            return -ENOMEM;
        }
        uint64_t dpt = spin_lock_irqsave(&parent->mm->lock);
        rc = mmu_copy_user_space(pt, parent->mm->pagetable);
        if (rc == 0) {
            child->mm = mm_create();
            if (child->mm) {
                child->mm->pagetable = pt;
                rc = mm_copy_rest(child->mm, parent->mm);
            } else {
                rc = -ENOMEM;
            }
        }
        spin_unlock_irqrestore(&parent->mm->lock, dpt);
        if (rc < 0) {
            if (child->mm) {
                vm_mm_release(child->mm); /* refcnt 1 -> destroyed */
                child->mm = NULL;
            } else {
                mmu_destroy_user_pt(pt); /* ref-aware per-PTE release */
            }
            fork_copies_release(child);
            uint64_t daif = spin_lock_irqsave(&proc_lock);
            child->state = PSTATE_UNUSED;
            spin_unlock_irqrestore(&proc_lock, daif);
            return rc;
        }
    } else {
        /* Share only what the flags say (Linux): CLONE_VM alone (vfork,
         * posix_spawn) COPIES fdtable/sighand/fs ctx so the child's pre-exec
         * close()/dup2() cannot touch the parent's descriptors. */
        proc_share_ref(child, parent, flags);
        int rc = 0;
        if (!child->fdtab) {
            rc = fdtab_copy_from(child, parent);
        }
        if (rc == 0 && !child->sighand) {
            rc = sighand_copy_from(child, parent);
        }
        if (rc == 0 && !child->fsx) {
            /* fs ctx is duplicated unless CLONE_FS (Linux behavior) */
            rc = fsx_copy_from(child, parent);
        }
        if (rc != 0 || !child->mm) {
            /* Release every ref the child holds (shared or copied); the
             * _release helpers decrement and free at zero either way */
            if (child->mm) {
                vm_mm_release(child->mm);
                child->mm = NULL;
            }
            if (child->fdtab) {
                fdtab_release(child->fdtab);
                child->fdtab = NULL;
            }
            if (child->sighand) {
                sighand_release(child->sighand);
                child->sighand = NULL;
            }
            if (child->fsx) {
                fsx_release(child->fsx);
                child->fsx = NULL;
            }
            uint64_t daif = spin_lock_irqsave(&proc_lock);
            child->state = PSTATE_UNUSED;
            spin_unlock_irqrestore(&proc_lock, daif);
            return rc != 0 ? rc : -EINVAL;
        }
    }

    child->tgid = thread ? parent->tgid : child->pid;
    child->leader = thread ? parent->leader : child;
    /* A fork-style child is a one-thread group led by itself (threads join
     * the leader's count below) */
    child->nthreads = thread ? 0 : 1;
    child->ppid = parent->tgid;
    child->pgrp = parent->pgrp; /* fork/clone inherits process group + session */
    child->sid  = parent->sid;
    child->uid = parent->uid;    /* who the child is is who its parent is */
    child->euid = parent->euid;
    child->suid = parent->suid;
    child->fsuid = parent->fsuid;
    child->gid = parent->gid;
    child->egid = parent->egid;
    child->sgid = parent->sgid;
    child->fsgid = parent->fsgid;
    child->abi  = parent->abi;
    strncpy(child->name, parent->name, PROC_NAME_MAX - 1);
    strncpy(child->exec_path, parent->exec_path, PATH_MAX - 1);

    if (thread) {
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        struct proc *leader = parent->leader;
        child->gnext = leader->gnext;
        leader->gnext = child;
        leader->nthreads++;
        spin_unlock_irqrestore(&proc_lock, daif);
    }

    /* Per-thread signal state */
    child->sig_pending = 0;
    child->sig_blocked = parent->sig_blocked; /* blocked mask inherited */
    /* sigaltstack / robust list / clear_child_tid are cleared in the child
     * unless CLONE_CHILD_CLEARTID/SETTID below */

    /* Duplicate trap frame and live FP/SIMD + TLS state */
    fp_save(&parent->fp);
    child->fp = parent->fp;
    *child->tf = *tf;
    child->tf->x[0] = 0;
    if (newsp) {
        child->tf->sp_el0 = newsp;
    }
    if ((flags & CLONE_SETTLS) && tls) {
        child->fp.tpidr_el0 = tls;
    }

    memset(&child->ctx, 0, sizeof(child->ctx));
    child->ctx.sp  = (uint64_t)child->tf;
    child->ctx.x30 = (uint64_t)forkret_tramp;

    /* CLONE_PARENT_SETTID: child tid stored through the parent's mm (same
     * space when VM is shared) before the child runs */
    if (flags & CLONE_PARENT_SETTID) {
        uint32_t tid = (uint32_t)child->pid;
        if (copy_to_user(parent, parent_tidptr, &tid, sizeof(tid)) < 0) {
            /* Mirror Linux: EFAULT surfaces to the parent.  Release every
             * ref the child holds (shared or copied) before freeing the
             * slot: mm/fdtab/sighand/fsx all hold live references here. */
            if (thread) {
                uint64_t daif = spin_lock_irqsave(&proc_lock);
                struct proc *leader = parent->leader;
                /* unlink */
                struct proc **pp = &leader->gnext;
                while (*pp && *pp != child) {
                    pp = &(*pp)->gnext;
                }
                if (*pp) {
                    *pp = child->gnext;
                    leader->nthreads--;
                }
                spin_unlock_irqrestore(&proc_lock, daif);
            }
            if (child->mm) {
                vm_mm_release(child->mm);
                child->mm = NULL;
            }
            if (child->fdtab) {
                fdtab_release(child->fdtab);
                child->fdtab = NULL;
            }
            if (child->sighand) {
                sighand_release(child->sighand);
                child->sighand = NULL;
            }
            if (child->fsx) {
                fsx_release(child->fsx);
                child->fsx = NULL;
            }
            uint64_t daif = spin_lock_irqsave(&proc_lock);
            child->state = PSTATE_UNUSED;
            spin_unlock_irqrestore(&proc_lock, daif);
            return -EFAULT;
        }
    }
    if (flags & CLONE_CHILD_SETTID) {
        /* The tid word is written on the child's first entry (forkret_c):
         * a fork child's COW address space is read-only before it runs */
        child->child_settid_va = child_tidptr;
    }
    if (flags & CLONE_CHILD_CLEARTID) {
        child->clear_child_tid = child_tidptr;
    }

    /* CLONE_VFORK: block the parent until the child execve's or exits */
    if (flags & CLONE_VFORK) {
        child->vfork_parent = parent;
        parent->vfork_child = child;
    }

    pid_t cpid = child->pid;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    slot_go_alive(child);
    spin_unlock_irqrestore(&proc_lock, daif);
    smp_wakeup_others();

    if (flags & CLONE_VFORK) {
        /* Parent suspension (Linux vfork semantics): sleep until the child
         * execs (elf_commit) or dies (thread_exit_impl) clears
         * parent->vfork_child.  Loop on the condition: any wakeup — e.g. a
         * SIGCHLD from a third process or a group signal — re-checks and
         * sleeps again; only our own group death (dying) releases early.
         * The parent keeps its ORIGINAL user stack here (newsp was for the
         * child), so returning from clone after the child is gone is safe. */
        struct proc *p = parent;
        proc_lock_take();
        while (p->vfork_child != NULL && !p->dying) {
            proc_sleep_registered(&p->vfork_child, 0);
        }
        p->vfork_child = NULL;
        proc_lock_give();
    }

    return cpid;
}

/* --- Signal masks & helpers --- */

/* The signals whose default in Linux is to do nothing.  With no handler for
 * one, it wakes nothing and is taken by nothing: a sigsuspend does not
 * return for it, and a blocking call does not either */
static bool sig_default_ignored(int s) {
    return s == SIGCHLD || s == SIGCONT || s == 23 /* SIGURG */ || s == 28 /* SIGWINCH */;
}

uint64_t sig_actionable_mask(struct proc *p) {
    uint64_t mask = p->sig_pending;
    struct proc *leader = p->leader ? p->leader : p;
    mask |= leader->sig_pending_grp;
    mask &= ~p->sig_blocked;
    struct sighand *sh = p->sighand;
    if (sh) {
        for (int s = 1; s < NSIG; s++) {
            if (sh->sig_handlers[s] == (uint64_t)(uintptr_t)SIG_IGN ||
                (sh->sig_handlers[s] == (uint64_t)(uintptr_t)SIG_DFL && sig_default_ignored(s))) {
                mask &= ~(1ULL << s);
            }
        }
    }
    return mask;
}

/* sigsuspend keeps the mask it was given until its signal is taken: by a
 * handler's frame, which carries the mask of before for sigreturn to put
 * back, as in Linux.  When nothing takes it, the mask of before is put back
 * here */
static void sigsuspend_end(struct proc *p) {
    if (p->sig_in_sigsuspend) {
        p->sig_in_sigsuspend = false;
        p->sig_blocked = p->sig_suspend_saved;
    }
}

void sig_wait_end(struct proc *p, uint64_t saved_blocked, bool interrupted) {
    if (interrupted) {
        p->sig_suspend_saved = saved_blocked;
        p->sig_in_sigsuspend = true;
    } else {
        sig_set_blocked(p, saved_blocked, 2);
    }
}

/* True when SIGPIPE (or another signal) still has the default disposition
 * and is not blocked, i.e. an occurrence must kill the process */
bool proc_sigpipe_default(struct proc *p) {
    uint64_t daif = spin_lock_irqsave(&p->sighand->lock);
    bool fatal = p->sighand->sig_handlers[SIGPIPE] == (uint64_t)(uintptr_t)SIG_DFL &&
                 (p->sig_blocked & (1ULL << SIGPIPE)) == 0;
    spin_unlock_irqrestore(&p->sighand->lock, daif);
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

/* A call a signal cuts short returns -EINTR.  Linux takes some calls again
 * then, and so does the kernel: the frame goes back to the svc that made the
 * call, x0 gets its first argument back, and the call runs anew when the
 * thread resumes.  Which calls is Linux's account of it (signal(7)).  A
 * handler sends back only what the caller asked of it with SA_RESTART.  A
 * stop runs no handler and sends back every call that waits but epoll, which
 * fails with EINTR there as well.  The sleeps are sent back by neither:
 * Linux hands the rest of a sleep to restart_syscall, and here the call says
 * -EINTR with the time left, which the callers of nanosleep make do with.
 * The numbers are aarch64's. */
static bool linux_call_taken_again(uint64_t nr, const struct trap_frame *tf, bool stopped) {
    switch (nr) {
    case 63:  /* read */
    case 64:  /* write */
    case 65:  /* readv */
    case 66:  /* writev */
    case 202: /* accept */
    case 203: /* connect */
    case 206: /* sendto */
    case 207: /* recvfrom */
    case 211: /* sendmsg */
    case 212: /* recvmsg */
    case 242: /* accept4 */
    case 260: /* wait4 */
        return true;
    case 98:  /* futex: a wait for ever, or one that ends at a time of its own */
        return (tf->x[1] & 127U) == FUTEX_WAIT ? tf->x[3] == 0
                                              : (tf->x[1] & 127U) == FUTEX_WAIT_BITSET;
    /* A handler has these fail with EINTR, SA_RESTART or not */
    case 72:  /* pselect6 */
    case 73:  /* ppoll */
    case 133: /* rt_sigsuspend */
        return stopped;
    default:
        return false;
    }
}

/* Malix's own ABI has no SA_RESTART: a handler leaves the -EINTR to the
 * caller, as it always has.  A stop takes these again: read, write, waitpid,
 * poll, the socket calls that wait, and ping */
static bool malix_call_taken_again(uint64_t nr) {
    switch (nr) {
    case SYS_READ:
    case SYS_WRITE:
    case SYS_WAITPID:
    case SYS_POLL:
    case SYS_ACCEPT:
    case SYS_CONNECT:
    case SYS_SEND:
    case SYS_RECV:
    case SYS_SENDTO:
    case SYS_RECVFROM:
    case SYS_PING:
        return true;
    default:
        return false;
    }
}

/* Is the call the thread is returning from one that is taken again after
 * what cut it short: a stop, or a handler (Linux ABI only, with SA_RESTART)?
 * No call is being returned from once a handler has returned either: that
 * frame is the code's own, whatever its registers hold */
static bool call_taken_again(const struct proc *p, const struct trap_frame *tf,
                             bool stopped) {
    if (p->syscall_nr == 0) {
        return false;
    }
    if (p->abi == ABI_LINUX) {
        return linux_call_taken_again(p->syscall_nr, tf, stopped);
    }
    return stopped && malix_call_taken_again(p->syscall_nr);
}

/* Stop the thread P for a group stop (SIGTSTP/SIGTTIN/SIGTTOU/SIGSTOP, the
 * default disposition): where it was, in its trap frame or in its wait, is
 * kept, so that a later SIGCONT resumes it exactly there.  The stop is the
 * group's and not the thread's: every other thread of it asleep is brought
 * back from its wait, and stops where it is.  The parent is told, so that
 * waitpid(WUNTRACED) can return once every live thread is stopped.
 * proc_lock held, and held across the swtch; the resumed thread has it. */
static void stop_thread_locked(struct proc *p, int sig, bool *woke_out) {
    p->state = PSTATE_STOPPED;
    p->stop_sig = (uint8_t)sig;
    struct proc *leader = p->leader;
    leader->stop_sig = (uint8_t)sig;
    leader->stop_reported = false;
    leader->continued = false;
    leader->group_stop_sig = (uint8_t)sig; /* stays until SIGCONT */
    /* Notify the parent so waitpid(WUNTRACED) can return promptly (the
     * leader's ppid: threads carry their own tgid in ppid) */
    for (int i = 0; i < NPROC; i++) {
        struct proc *q = &procs[i];
        if (slot_live(q) && q->leader == q && q->tgid == leader->ppid) {
            /* The parent's leader slot may be a LIMBO anchor (NULL sighand):
             * the dispositions live on its live threads */
            struct sighand *psh = group_sighand_locked(q);
            if (psh && psh->sig_handlers[SIGCHLD] != (uint64_t)(uintptr_t)SIG_DFL &&
                psh->sig_handlers[SIGCHLD] != (uint64_t)(uintptr_t)SIG_IGN &&
                !(psh->sig_act_flags[SIGCHLD] & SA_NOCLDSTOP)) {
                q->sig_pending_grp |= (1ULL << SIGCHLD);
            }
            /* Wake any waiting thread of the parent group, and each thread of
             * it that would take SIGCHLD from another wait */
            for (struct proc *t = q; t; t = t->gnext) {
                *woke_out |= proc_wakeup_locked(t);
                *woke_out |= proc_wake_for_signal_locked(t, SIGCHLD);
            }
            break;
        }
    }
    /* The others, asleep, come back from their waits to stop where they are:
     * what they waited for is waited for again once the group is continued */
    for (struct proc *t = leader; t; t = t->gnext) {
        if (t != p && t->state == PSTATE_SLEEPING) {
            t->sleep_chan = NULL;
            t->wake_tick = 0;
            make_runnable_locked(t);
            *woke_out = true;
        }
    }
    /* Keep proc_lock held across swtch(); resumed process releases it */
    lo_check_swtch(&proc_lock, __FILE__, __LINE__);
    swtch(&p->ctx, &smp_cpu()->sched_ctx);
}

/* A stop of the group in effect is every thread's, whatever the mask of a
 * thread says of the signal: on Linux a thread stopped is the group stopped,
 * however the signal to the others is blocked.  vim is two threads, its own
 * and glibc's for its timer, asleep in rt_sigtimedwait with every signal
 * blocked; until they stopped together, the helper ran on, waitpid(WUNTRACED)
 * of the shell was never answered, and the prompt never came back.  Called
 * with proc_lock held by a thread just back from its wait and by one on its
 * way to user mode: the thread stops here, and goes back to where it was
 * when SIGCONT comes. */
static void join_group_stop_locked(struct proc *p, bool *woke_out) {
    while (!p->dying && p->leader->group_stop_sig != 0) {
        stop_thread_locked(p, p->leader->group_stop_sig, woke_out);
    }
}

/* Stop the calling thread for a group stop, from the trap-return signal
 * check or from a sleep of the Malix ABI */
static void proc_stop_self(int sig) {
    struct proc *p = proc_current();
    if (!p) {
        return;
    }
    bool woke = false;
    spin_lock(&proc_lock);
    stop_thread_locked(p, sig, &woke);
    spin_unlock(&proc_lock);
    if (woke) {
        smp_wakeup_others();
    }
}

/* True when every live thread of the group is stopped (for WUNTRACED).
 * The leader slot may be LIMBO (leader thread exited first): only live
 * thread states count. */
static bool group_all_stopped_locked(struct proc *leader) {
    bool any = false;
    struct proc *t = leader;
    for (;;) {
        if ((t == leader && t->state == PSTATE_LIMBO) ||
            t->state == PSTATE_EXITING) {
            /* anchor slot without a live thread / thread on its way out */
        } else if (t->state == PSTATE_STOPPED) {
            any = true;
        } else {
            return false;
        }
        t = t->gnext;
        if (!t) {
            break;
        }
    }
    return any;
}

/* --- Linux AArch64 rt_sigframe (self-consistent layout shared with
 * proc_sigreturn; offsets match the kernel's rt_sigframe so glibc handlers
 * reading ucontext_t/siginfo_t see real data) --- */


struct linux_mcontext_k {
    uint64_t fault_addr;
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    uint8_t  __reserved[2040];
};

struct linux_ucontext_k {
    uint64_t uc_flags;
    uint64_t uc_link;
    uint64_t uc_stack[3]; /* ss_sp, ss_flags+pad, ss_size */
    struct linux_mcontext_k uc_mcontext;
    uint64_t uc_sigmask[2];
};

struct linux_rt_sigframe_k {
    struct linux_siginfo_k   si;
    struct linux_ucontext_k  uc;
    uint64_t                 retcode[2]; /* mov x8,#139; svc #0 */
};

_Static_assert(sizeof(struct linux_siginfo_k) == 128, "siginfo must be 128 bytes");
_Static_assert(sizeof(struct linux_mcontext_k) == 2320, "mcontext must be 2320 bytes");
_Static_assert(sizeof(struct linux_ucontext_k) == 2376, "ucontext must be 2376 bytes");
_Static_assert(sizeof(struct linux_rt_sigframe_k) == 2520, "rt_sigframe must be 2520 bytes");

#define SI_USER        0
#define SI_TKILL       (-6)
#define CLD_EXITED     1
#define CLD_KILLED     2
#define CLD_STOPPED    5
#define CLD_CONTINUED  6

/* Build + deliver a Linux-ABI signal frame; never returns (dies on failure) */
static void deliver_linux_frame(struct proc *p, struct trap_frame *tf, int sig,
                                uint64_t handler, uint64_t flags, int si_code,
                                int si_status, uint64_t si_addr,
                                bool want_siginfo, const struct sig_note *note) {
    /* SA_RESTART has the handler return to the svc of a call the signal cut
     * short, so that the call is taken again.  The saved frame is the only
     * place to say so: the thread resumes at the handler */
    bool again = (flags & SA_RESTART) && tf->x[0] == (uint64_t)-EINTR &&
                 call_taken_again(p, tf, false);
    struct linux_rt_sigframe_k *frame = (struct linux_rt_sigframe_k *)kmalloc(sizeof(*frame));
    if (!frame) {
        proc_exit(DEATH_STATUS(SIGSEGV));
    }
    memset(frame, 0, sizeof(*frame));

    frame->si.si_signo = sig;
    frame->si.si_errno = 0;
    frame->si.si_code  = si_code;
    if (note && note->code == SI_QUEUE) {
        /* sent with a value: by whom, and what it carries */
        frame->si.si_code = SI_QUEUE;
        frame->si._sifields.rt.pid = note->pid;
        frame->si._sifields.rt.uid = (int32_t)note->uid;
        frame->si._sifields.rt.value = note->value;
    } else if (note && note->code == SI_TIMER) {
        /* the signal of a timer: of which, how many went without a signal, and what it carries */
        frame->si.si_code = SI_TIMER;
        frame->si._sifields.timer.id = (int32_t)note->timer_id;
        frame->si._sifields.timer.overrun = note->overrun;
        frame->si._sifields.timer.value = note->value;
    } else if (sig == SIGCHLD) {
        frame->si._sifields.sigchld.pid    = si_status >> 16; /* sender, when known */
        frame->si._sifields.sigchld.uid    = 0;
        frame->si._sifields.sigchld.status = si_status & 0xFFFF;
        frame->si._sifields.sigchld.utime  = 0;
        frame->si._sifields.sigchld.stime  = 0;
    } else if (si_addr != 0) {
        frame->si._sifields.fault.addr = si_addr;
    } else {
        frame->si._sifields.kill.pid = si_status; /* sender pid when known */
        frame->si._sifields.kill.uid = 0;
    }
    (void)want_siginfo;

    frame->uc.uc_flags = 0;
    frame->uc.uc_link  = 0;
    frame->uc.uc_stack[0] = p->sig_alt_sp;
    frame->uc.uc_stack[1] = (uint64_t)(uint32_t)p->sig_alt_flags;
    frame->uc.uc_stack[2] = p->sig_alt_size;

    struct linux_mcontext_k *mc = &frame->uc.uc_mcontext;
    mc->fault_addr = si_addr;
    for (int i = 0; i < 31; i++) {
        mc->regs[i] = tf->x[i];
    }
    if (again) {
        mc->regs[0] = p->syscall_arg0; /* the call's first argument, which its return displaced */
    }
    mc->sp     = tf->sp_el0;
    mc->pc     = tf->elr_el1 - (again ? 4 : 0);
    mc->pstate = tf->spsr_el1 & 0xF0000000UL;

    /* The handler runs with sa_mask and the signal itself blocked (unless
     * SA_NODEFER); the frame keeps the interrupted mask for sigreturn.  A
     * handler that ends a sigsuspend runs with the mask sigsuspend was
     * given, and the frame keeps the mask of before it */
    uint64_t saved_mask = p->sig_in_sigsuspend ? p->sig_suspend_saved : p->sig_blocked;
    p->sig_in_sigsuspend = false;
    uint64_t deliver_mask = p->sig_blocked | p->sighand->sig_sa_mask[sig] |
                            (flags & SA_NODEFER ? 0 : (1ULL << (uint32_t)sig));
    sig_set_blocked(p, deliver_mask, 2);
    frame->uc.uc_sigmask[0] = sig_mask_to_linux(saved_mask);
    frame->uc.uc_sigmask[1] = 0;

    /* retcode: rt_sigreturn trampoline kept inside the frame for layout
     * compatibility (the stack is not executable; returns go through the
     * shared sigtramp page) */
    frame->retcode[0] = 0xD2801168UL; /* movz x8, #139 (rt_sigreturn) */
    frame->retcode[1] = 0xD4000001UL; /* svc #0 */

    uint64_t new_sp = ALIGN_DOWN(tf->sp_el0, 16);
    if ((p->sighand->sig_act_flags[sig] & SA_ONSTACK) && p->sig_alt_sp != 0 &&
        !p->sig_on_alt) {
        new_sp = ALIGN_DOWN(p->sig_alt_sp + p->sig_alt_size, 16);
        p->sig_on_alt = true;
    }
    new_sp -= sizeof(*frame);
    new_sp = ALIGN_DOWN(new_sp, 16);

    if (vm_ensure_mapped(p, new_sp, true) < 0 ||
        copy_to_user(p, new_sp, frame, sizeof(*frame)) < 0) {
        kfree(frame);
        proc_exit(DEATH_STATUS(SIGSEGV));
    }
    kfree(frame);

    tf->sp_el0  = new_sp;
    tf->x[0]    = (uint64_t)sig;
    tf->x[1]    = new_sp + offsetof(struct linux_rt_sigframe_k, si);
    tf->x[2]    = new_sp + offsetof(struct linux_rt_sigframe_k, uc);
    /* Return path: the shared RO+X sigtramp page (svc #27 = SYS_SIGRETURN).
     * The in-frame retcode is written for layout compatibility, but the
     * user stack is not +X. */
    tf->x[30]   = USER_SIGTRAMP_VA;
    tf->elr_el1 = handler;
}

/* Simplified legacy frame (Malix ABI + fast Linux path): saved trap_frame
 * followed by the 8-byte mask to restore at sigreturn */
static void deliver_simple_frame(struct proc *p, struct trap_frame *tf, int sig) {
    uint64_t handler  = p->sighand->sig_handlers[sig];
    uint64_t deliver_mask = p->sig_blocked | p->sighand->sig_sa_mask[sig];
    uint64_t new_sp = ALIGN_DOWN(tf->sp_el0 - sizeof(struct trap_frame), 16);
    if (p->abi == ABI_LINUX) {
        new_sp = ALIGN_DOWN(new_sp - 8, 16);
    }
    if (vm_ensure_mapped(p, new_sp, true) < 0 ||
        copy_to_user(p, new_sp, tf, sizeof(struct trap_frame)) < 0) {
        proc_exit(DEATH_STATUS(SIGSEGV));
    }
    if (p->abi == ABI_LINUX) {
        if (copy_to_user(p, new_sp + sizeof(struct trap_frame),
                         &deliver_mask, sizeof(deliver_mask)) < 0) {
            proc_exit(DEATH_STATUS(SIGSEGV));
        }
    }

    tf->sp_el0  = new_sp;
    tf->x[0]    = (uint64_t)sig;
    tf->x[1]    = 0;
    tf->x[2]    = 0;
    tf->x[30]   = USER_SIGTRAMP_VA;
    tf->elr_el1 = handler;

    /* Handler runs with the signal's own mask additionally blocked */
    sig_set_blocked(p, deliver_mask, 2);
}

void proc_force_sig(struct proc *p, int sig) {
    spin_lock(&proc_lock);
    struct sighand *sh = p->sighand;
    bool takes = (p->sig_blocked & (1ULL << (uint32_t)sig)) == 0 &&
                 sh && sh->sig_handlers[sig] != (uint64_t)(uintptr_t)SIG_IGN;
    if (takes) {
        p->sig_pending |= (1ULL << (uint32_t)sig);
    }
    spin_unlock(&proc_lock);
    if (!takes) {
        proc_exit(DEATH_STATUS(sig));
    }
}

void proc_check_signals(struct trap_frame *tf) {
    struct proc *p = proc_current();
    if (!p) {
        return;
    }

    for (;;) {
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        if (p->dying) {
            spin_unlock_irqrestore(&proc_lock, daif);
            proc_exit(DEATH_STATUS(SIGKILL));
        }
        /* A stop of the group, decided by another thread while this one ran
         * or was made, is joined here: the thread stops on its way to user
         * mode, whatever its mask says of the signal */
        if (p->leader->group_stop_sig != 0) {
            spin_unlock_irqrestore(&proc_lock, daif);
            proc_stop_self(p->leader->group_stop_sig);
            continue;
        }
        /* A signal nothing will do, with no handler and nothing blocking it,
         * is dropped here: nothing would take it later, and sigpending would
         * tell of it for ever */
        if (p->sighand) {
            for (int s = 1; s < NSIG; s++) {
                uint64_t bit = 1ULL << s;
                if (((p->sig_pending | p->leader->sig_pending_grp) & bit) &&
                    !(p->sig_blocked & bit) &&
                    p->sighand->sig_handlers[s] == (uint64_t)(uintptr_t)SIG_DFL &&
                    sig_default_ignored(s)) {
                    p->sig_pending &= ~bit;
                    p->leader->sig_pending_grp &= ~bit;
                    notes_forget(p, s);
                }
            }
        }
        uint64_t pending = sig_actionable_mask(p);
        if (pending == 0) {
            spin_unlock_irqrestore(&proc_lock, daif);
            sigsuspend_end(p);
            return;
        }

        /* Always deliver SIGKILL first if pending */
        if (pending & (1ULL << SIGKILL)) {
            p->sig_pending &= ~(1ULL << SIGKILL);
            p->leader->sig_pending_grp &= ~(1ULL << SIGKILL);
            spin_unlock_irqrestore(&proc_lock, daif);
            proc_exit(DEATH_STATUS(SIGKILL));
        }

        int sig = 0;
        bool from_group = false;
        struct sig_note note;
        bool noted = false;
        /* Whether the signal stops the whole group: a stop signal is one
         * only while nothing in the process takes it with a handler */
        bool stops = false;
        for (int s = 1; s < NSIG; s++) {
            uint64_t bit = 1ULL << s;
            if (pending & bit) {
                stops = (s == SIGSTOP || s == SIGTSTP || s == SIGTTIN || s == SIGTTOU) &&
                        p->sighand->sig_handlers[s] == (uint64_t)(uintptr_t)SIG_DFL;
                if (p->sig_pending & bit) {
                    p->sig_pending &= ~bit;
                } else {
                    from_group = true;
                    /* A stop sent to the group stays pending group-wide
                     * until every thread has run it at its own trap-return
                     * (SIGCONT clears it); any other signal is taken here */
                    if (!stops) {
                        p->leader->sig_pending_grp &= ~bit;
                    }
                }
                sig = s;
                /* what was said of it is taken with it; a signal then not
                 * delivered lets go of it, as it lets go of the signal.  A
                 * note left keeps the signal pending, for the next taking */
                noted = note_take(p, sig, &note) != 0;
                note_keeps_pending(p, sig);
                break;
            }
        }
        /* A stop aimed at ANY thread stops the WHOLE group (Linux): one
         * sent to a thread alone is passed on to the group */
        if (stops) {
            struct proc *leader = p->leader;
            leader->group_stop_sig = (uint8_t)sig;
            leader->stop_reported = false;
            leader->continued = false;
            if (!from_group) {
                leader->sig_pending_grp |= (1ULL << (uint32_t)sig);
            }
        }
        spin_unlock_irqrestore(&proc_lock, daif);

        if (sig == 0) {
            sigsuspend_end(p);
            return;
        }

        uint64_t handler = p->sighand->sig_handlers[sig];
        uint64_t flags   = p->sighand->sig_act_flags[sig];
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
            if (sig == SIGSTOP || sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU) {
                /* A call the signal cut short waits on where it was, and is
                 * taken again once the thread is continued */
                if (tf->x[0] == (uint64_t)-EINTR && call_taken_again(p, tf, true)) {
                    tf->x[0] = p->syscall_arg0;
                    tf->elr_el1 -= 4;
                }
                proc_stop_self(sig);
                continue;
            }
            proc_exit(DEATH_STATUS(sig));
        }

        /* Deliver to a user handler.  Linux ABI: full rt_sigframe with real
         * siginfo/ucontext; Malix ABI keeps the compact legacy frame. */
        if (p->abi == ABI_LINUX) {
            bool want_si = (flags & SA_SIGINFO) != 0;
            int si_code = SI_KERNEL;
            int si_status = 0;
            uint64_t si_addr = 0;
            if (sig == SIGCHLD) {
                si_code = CLD_EXITED;
            }
            deliver_linux_frame(p, tf, sig, handler, flags, si_code, si_status,
                                si_addr, want_si, noted ? &note : NULL);
        } else {
            deliver_simple_frame(p, tf, sig);
        }
        return;
    }
}

int proc_sigreturn(struct trap_frame *tf) {
    struct proc *p = proc_current();

    /* The frame about to be restored is the interrupted code's own, not the
     * return of a call, whatever its x0 and x8 hold */
    p->syscall_nr = 0;

    if (p->abi == ABI_LINUX) {
        /* Linux rt_sigframe: restore the full context + mask from the frame
         * at sp (see deliver_linux_frame for the layout) */
        struct linux_rt_sigframe_k frame;
        if (copy_from_user(p, &frame, tf->sp_el0, sizeof(frame)) < 0) {
            proc_exit(DEATH_STATUS(SIGSEGV));
        }
        struct trap_frame saved;
        memset(&saved, 0, sizeof(saved));
        for (int i = 0; i < 31; i++) {
            saved.x[i] = frame.uc.uc_mcontext.regs[i];
        }
        saved.sp_el0  = frame.uc.uc_mcontext.sp;
        saved.elr_el1 = frame.uc.uc_mcontext.pc;
        saved.spsr_el1 = frame.uc.uc_mcontext.pstate;
        sig_set_blocked(p, sig_mask_from_linux(frame.uc.uc_sigmask[0]), 2);
        /* Preserve safe EL0t mode bits (clear privileged/DAIF bits) */
        saved.spsr_el1 &= 0xF0000000UL;
        *tf = saved;
        p->sig_on_alt = false;
        return 0;
    }

    struct trap_frame saved;
    if (copy_from_user(p, &saved, tf->sp_el0, sizeof(saved)) < 0) {
        proc_exit(DEATH_STATUS(SIGSEGV));
    }
    /* Restore the blocked mask saved below the frame at delivery (Linux ABI);
     * Malix-ABI frames carry no mask and never block signals. */
    if (p->abi == ABI_LINUX) {
        uint64_t restore_mask = 0;
        if (copy_from_user(p, &restore_mask,
                           tf->sp_el0 + sizeof(struct trap_frame),
                           sizeof(restore_mask)) < 0) {
            proc_exit(DEATH_STATUS(SIGSEGV));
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
            if (!slot_live(par) || par->leader != par ||
                par->tgid != q->ppid) {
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

/* vfork protocol: the blocked parent resumes when the child execs or dies.
 * Clears the parent's condition flag under proc_lock (serialized with the
 * parent's re-check loop), then wakes the parent's condition channel. */
void vfork_wake_parent(struct proc *child) {
    struct proc *parent = child->vfork_parent;
    child->vfork_parent = NULL;
    if (parent) {
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        parent->vfork_child = NULL;
        spin_unlock_irqrestore(&proc_lock, daif);
        proc_wakeup(&parent->vfork_child);
    }
}

/* Thread exit: release per-thread state; the last live thread of the group
 * finalizes it (parent notification, tty hangup, slot state). */
static void thread_exit_impl(int code) __attribute__((noreturn));

static void thread_exit_impl(int code) {
    struct proc *p = proc_current();
    if (!p) {
        kpanic("thread_exit: no current");
    }
    if (p->tgid == 1 || p->pid == 1) {
        kpanic("init process exited (code=%d)", code);
    }

    /* clear_child_tid: clear the child tid word and futex-wake one waiter
     * while our mm is still alive */
    if (p->clear_child_tid) {
        uint32_t zero = 0;
        copy_to_user(p, p->clear_child_tid, &zero, sizeof(zero));
        futex_wake_addr(p, p->clear_child_tid, 1, FUTEX_BITSET_MATCH_ANY);
    }
    vfork_wake_parent(p);
    /* Mark the thread as gone from the table's point of view BEFORE dropping
     * its shared sub-objects: lookups treat PSTATE_EXITING like DEAD, so a
     * concurrent scanner (another thread's exit looking up the parent's
     * SIGCHLD disposition, group signal delivery, ...) can never dereference
     * a sub-object this thread is releasing.  The slot stays in use until
     * the final swtch below. */
    {
        uint64_t daif = spin_lock_irqsave(&proc_lock);
        p->state = PSTATE_EXITING;
        spin_unlock_irqrestore(&proc_lock, daif);
    }

    /* Drop this thread's references to the shared sub-objects.  TTBR0 is
     * parked on the kernel tables first: the teardown may free this CPU's
     * live user root table while the scheduler still has us as current. */
    proc_sync_cpu_pt(p, mmu_kernel_pt());
    mm_drop(p->mm);
    p->mm = NULL;
    /* The last of the process's threads to let go of its table of
     * descriptors: the record locks of the process go with it */
    if (p->fdtab) {
        uint64_t d = spin_lock_irqsave(&p->fdtab->lock);
        bool last = (p->fdtab->refcnt == 1);
        spin_unlock_irqrestore(&p->fdtab->lock, d);
        if (last) {
            filelock_owner_gone(p->leader);
            proc_timers_release(p->leader);
        }
    }
    fdtab_release(p->fdtab);
    p->fdtab = NULL;
    sighand_release(p->sighand);
    p->sighand = NULL;
    fsx_release(p->fsx);
    p->fsx = NULL;

    bool woke = false;
    spin_lock(&proc_lock);

    /* execve from a sibling detached us from the live group (the exec'ing
     * thread became the new leader carrying our tgid): release only — no
     * group finalization, no zombie, no parent notification. */
    if (p->exec_orphan) {
        p->state = PSTATE_DEAD;
        dead_count++;
        /* Keep proc_lock held across swtch(); scheduler reaps the slot */
        lo_check_swtch(&proc_lock, __FILE__, __LINE__);
        swtch(&p->ctx, &smp_cpu()->sched_ctx);
        kpanic("proc_exit: dead orphan resumed");
    }

    struct proc *leader = p->leader;
    /* Unlink from the group list */
    struct proc **pp = &leader->gnext;
    bool was_leader = (leader == p);
    if (!was_leader) {
        while (*pp && *pp != p) {
            pp = &(*pp)->gnext;
        }
        if (*pp) {
            *pp = p->gnext;
        }
    }
    leader->nthreads--;

    /* Console foreground group bookkeeping */
    if (leader->nthreads == 0) {
        struct tty *con = tty_console();
        if (tty_tcgetpgrp_tty(con) == p->tgid) {
            tty_set_fg_pgrp(con, 0);
        }
    }

    if (leader->nthreads > 0) {
        /* Other threads still alive: the leader slot lingers as the group
         * anchor.  PSTATE_LIMBO (not DEAD): kill()/waitpid()/ps/setpgid
         * must still see the process until its last thread exits. */
        p->state = (leader == p) ? PSTATE_LIMBO : PSTATE_DEAD;
        if (p->state == PSTATE_DEAD) {
            dead_count++;
        }
    } else {
        /* Last thread out: finalize the group */
        if (!leader->group_exiting) {
            leader->exit_code = code;
        }
        /* Drop group-level resources: any remaining refs belong to the leader
         * slot bookkeeping only (thread refs already released above) */

        /* Reparent any children to PID 1 (init).  A child that is dying is
         * one of them: its end is not done with, and looks for its parent
         * when it is.  (Only the children not dying were handed over, and one
         * that was, a compiler's stage with its pages going while its driver
         * was killed, became a zombie whose parent was no more: nothing
         * reaped it.  One being forked is handed over too, by the number it
         * was given.) */
        struct proc *initp = NULL;
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = &procs[i];
            if (slot_live(q) && q->leader == q && q->tgid == 1) {
                initp = q;
                break;
            }
        }
        bool notify_init = false;
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = &procs[i];
            if (q->state != PSTATE_UNUSED && q->state != PSTATE_DEAD &&
                q->leader == q && q->ppid == p->tgid) {
                q->ppid = 1;
                if (q->state == PSTATE_ZOMBIE) {
                    notify_init = true;
                }
            }
        }
        if (notify_init && initp) {
            /* Wake any waiting thread of the init group */
            for (struct proc *t = initp; t; t = t->gnext) {
                woke |= proc_wakeup_locked(t);
            }
        }

        /* Orphaned process group rule: resume + hang up stopped group members */
        notify_orphaned_pgrp_locked(leader, &woke);

        /* SA_NOCLDWAIT / SIGCHLD-ignored: children auto-reap (no zombie, no
         * SIGCHLD) — Linux releases the slot here instead of at waitpid */
        bool auto_reap = false;
        for (int i = 0; i < NPROC; i++) {
            struct proc *q = &procs[i];
            /* Threads carry the creating thread's tgid in ppid: the real
             * parent is the leader's, whoever exits last */
            if (slot_live(q) && q->leader == q && q->tgid == leader->ppid) {
                struct sighand *psh = group_sighand_locked(q);
                auto_reap = !psh ||
                            psh->sig_handlers[SIGCHLD] == (uint64_t)(uintptr_t)SIG_IGN ||
                            (psh->sig_act_flags[SIGCHLD] & SA_NOCLDWAIT) != 0;
                if (!auto_reap &&
                    psh->sig_handlers[SIGCHLD] != (uint64_t)(uintptr_t)SIG_DFL) {
                    q->sig_pending_grp |= (1ULL << SIGCHLD);
                }
                if (!auto_reap) {
                    /* Wake any waiting thread of the parent group, and each
                     * thread of it that would take SIGCHLD from another wait,
                     * as make's job server takes it from pselect */
                    for (struct proc *t = q; t; t = t->gnext) {
                        woke |= proc_wakeup_locked(t);
                        woke |= proc_wake_for_signal_locked(t, SIGCHLD);
                    }
                }
                break;
            }
        }

        leader->exit_code = leader->group_exiting ? leader->exit_code : code;
        leader->state = auto_reap ? PSTATE_UNUSED : PSTATE_ZOMBIE;
        /* The leader slot is done with its shared pointers */
        leader->mm = NULL;
        leader->fdtab = NULL;
        leader->sighand = NULL;
        leader->fsx = NULL;
        if (was_leader) {
            /* The exiting thread IS the leader slot: it becomes the zombie */
            p->state = leader->state;
        } else {
            p->state = PSTATE_DEAD;
            dead_count++;
        }
    }

    if (woke) {
        smp_wakeup_others();
    }

    /* Keep proc_lock held across swtch(); scheduler switches TTBR0 and unlocks */
    lo_check_swtch(&proc_lock, __FILE__, __LINE__);
    swtch(&p->ctx, &smp_cpu()->sched_ctx);

    kpanic("proc_exit: zombie resumed");
}

/* exit(2) syscall: terminate just the calling thread */
void proc_thread_exit(int code) {
    thread_exit_impl(code);
}

/* exit_group(2) + all kernel-internal fatal paths: kill the whole group */
void proc_exit(int code) {
    struct proc *p = proc_current();
    if (!p) {
        kpanic("proc_exit: no current");
    }
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    struct proc *leader = p->leader;
    if (!leader->group_exiting) {
        leader->group_exiting = true;
        leader->exit_code = code;
    }
    /* Mark every other live thread for death; they die at their next
     * trap-return signal check */
    for (struct proc *t = leader; t; t = t->gnext) {
        if (t == p) {
            continue;
        }
        if (!slot_live(t) || t->state == PSTATE_ZOMBIE) {
            continue;
        }
        t->dying = true;
        t->sig_pending |= (1ULL << SIGKILL);
        if (t->state == PSTATE_SLEEPING || t->state == PSTATE_STOPPED) {
            t->sleep_chan = NULL;
            t->wake_tick = 0;
            make_runnable_locked(t);
            woke = true;
        }
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    if (woke) {
        smp_wakeup_others();
    }
    thread_exit_impl(code);
}

/* execve from a sub-thread: kill the other threads; this thread becomes the
 * group leader (its tid adopts the tgid). */
void proc_exec_becomes_leader(void) {
    struct proc *p = proc_current();
    if (!p) {
        return; /* exec before any thread exists (kernel init spawn) */
    }
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    struct proc *leader = p->leader;
    if (leader != p) {
        /* Unlink p from the old group; the remaining threads (including the
         * old leader) are marked exec_orphan: they keep draining off the OLD
         * leader anchor and die silently.  p becomes a fresh single-thread
         * group leader adopting the tgid. */
        struct proc **pp = &leader->gnext;
        while (*pp && *pp != p) {
            pp = &(*pp)->gnext;
        }
        if (*pp) {
            *pp = p->gnext;
        }
        leader->nthreads--;
        for (struct proc *t = leader; t; t = t->gnext) {
            t->exec_orphan = true;
            t->dying = true;
            t->sig_pending |= (1ULL << SIGKILL);
            if (t->state == PSTATE_SLEEPING || t->state == PSTATE_STOPPED) {
                t->sleep_chan = NULL;
                t->wake_tick = 0;
                make_runnable_locked(t);
                woke = true;
            }
        }
        p->leader = p;
        p->pid = p->tgid;
        p->nthreads = 1;
        p->gnext = NULL;
        p->sig_pending_grp = 0;
        p->group_exiting = false;
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    if (leader != p) {
        filelock_owner_moved(leader, p); /* the record locks stay its process's */
    }
    if (woke) {
        smp_wakeup_others();
    }
}

pid_t proc_waitpid(pid_t pid, int *status_out, int options) {
    struct proc *cur = proc_current();
    spin_lock(&proc_lock);
    /* Like Linux, a parent that ignores SIGCHLD or sets SA_NOCLDWAIT never
     * gets zombies (thread_exit_impl reaps such children on the spot), so
     * wait reports ECHILD even while they are alive */
    struct sighand *csh = group_sighand_locked(cur);
    if (!csh || csh->sig_handlers[SIGCHLD] == (uint64_t)(uintptr_t)SIG_IGN ||
        (csh->sig_act_flags[SIGCHLD] & SA_NOCLDWAIT) != 0) {
        spin_unlock(&proc_lock);
        return -ECHILD;
    }
    for (;;) {
        bool has_child = false;
        for (int i = 0; i < NPROC; i++) {
            struct proc *c = &procs[i];
            /* A child caught mid-exit (sub-objects already being released)
             * is still a child: it has no status yet, but reporting ECHILD
             * here would tell the parent its child never existed */
            if ((!slot_live(c) && c->state != PSTATE_EXITING) ||
                c->leader != c || c->ppid != cur->tgid) {
                continue;
            }
            if (pid > 0 && c->tgid != pid) {
                continue;
            }
            if (pid < -1 && c->pgrp != -pid) {
                continue;
            }
            if (pid == 0 && c->pgrp != cur->pgrp) {
                continue;
            }
            has_child = true;
            if (c->state == PSTATE_ZOMBIE) {
                pid_t cpid = c->tgid;
                int code = c->exit_code;
                spin_unlock(&proc_lock);
                /* The exiting thread already dropped all shared resources */
                if (status_out) {
                    *status_out = code;
                }
                uint64_t daif = spin_lock_irqsave(&proc_lock);
                memset(c, 0, sizeof(*c));
                spin_unlock_irqrestore(&proc_lock, daif);
                return cpid;
            }
            if (c->state == PSTATE_STOPPED && group_all_stopped_locked(c) &&
                (options & WUNTRACED) && !c->stop_reported) {
                pid_t cpid = c->tgid;
                int st = (0x7F << 8) | c->stop_sig;
                c->stop_reported = true;
                spin_unlock(&proc_lock);
                if (status_out) {
                    *status_out = st;
                }
                return cpid;
            }
            if (c->state != PSTATE_STOPPED && c->continued && (options & WCONTINUED)) {
                pid_t cpid = c->tgid;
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

/* Fill the listing record of one thread-group leader.  proc_lock held, or
 * the slot read without it with its count read before and after, as below.
 * The slot is read through eyes that do not look away because the compiler
 * kept what it saw. */
static void proc_fill_info(const volatile struct proc *p, struct malix_procinfo *out) {
    out->pid    = p->tgid;
    out->ppid   = p->ppid;
    out->pgrp   = p->pgrp;
    out->sid    = p->sid;
    /* LIMBO anchors are alive-but-unscheduled: show them as sleeping */
    out->state  = (p->state == PSTATE_LIMBO) ? PSTATE_SLEEPING : p->state;
    out->cpu_id = p->cpu_id;
    out->ticks  = p->ticks;
    int k = 0;
    for (; k < PROC_NAME_MAX - 1; k++) {
        char c = p->name[k];
        out->name[k] = c;
        if (c == '\0') {
            break;
        }
    }
    for (; k < PROC_NAME_MAX; k++) {
        out->name[k] = '\0'; /* the rest of the name is nothing, as strncpy wrote it */
    }
}

int proc_list(struct malix_procinfo *out, int max_count) {
    int count = 0;
    uint64_t daif = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < NPROC && count < max_count; i++) {
        struct proc *p = &procs[i];
        if (!slot_live(p) || p->leader != p) {
            continue; /* thread-group leaders only */
        }
        proc_fill_info(p, &out[count]);
        count++;
    }
    spin_unlock_irqrestore(&proc_lock, daif);
    return count;
}

/* Record of one listed process (the same set proc_list reports), so callers
 * never need an NPROC-entry copy of the whole table. */
/* For the files of /proc, which call them with the lock of the files held:
 * the table is read without its lock, and a reading that found its slot
 * being let go of says the process is gone.  See the count of a slot. */
int proc_get_info(pid_t pid, struct malix_procinfo *out) {
    for (int i = 0; i < NPROC; i++) {
        uint32_t was = epoch_of(i);
        const volatile struct proc *p = &procs[i];
        if (!slot_alive_reading(p) || p->leader != p || p->tgid != pid) {
            continue;
        }
        if (out) {
            proc_fill_info(p, out);
        }
        return epoch_steady(i, was) ? 0 : -ESRCH;
    }
    return -ESRCH;
}

/* pid of the index-th process in proc_list order, 0 when the listing is
 * shorter than that.  A slot being let go of as it was read is passed
 * over: it is not alive now. */
pid_t proc_listed_pid(int index) {
    for (int i = 0; i < NPROC && index >= 0; i++) {
        uint32_t was = epoch_of(i);
        const volatile struct proc *p = &procs[i];
        if (!slot_alive_reading(p) || p->leader != p) {
            continue;
        }
        pid_t here = p->tgid;
        if (epoch_steady(i, was) && index-- == 0) {
            return here;
        }
    }
    return 0;
}
