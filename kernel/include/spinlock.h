#ifndef MALIX_SPINLOCK_H
#define MALIX_SPINLOCK_H

#include <malix/types.h>

#ifdef LOCK_ORDER

/* The lock-order witness (make build-lockorder): the kernel compiled by gcc
 * with every lock taken and given through kernel/lockorder.c, which watches
 * the order they are taken in, a lock taken twice, a deadlock as it happens,
 * a context switch with another lock held, and how long each is held.  The
 * names a call site uses stay the same: they are macros here, and each
 * passes the lock's name in the source, the file and the line.  A file of
 * the witness itself defines LOCKORDER_IMPL first. */

struct spinlock {
    volatile uint32_t locked;
    int               owner_cpu;
    int16_t           lo_class;    /* the witness's class of the lock */
    uint16_t          lo_pad;
    const char       *lo_acq_file; /* where the CPU that holds it took it, */
    int               lo_acq_line; /* and when: */
    uint64_t          lo_acq_ns;
};

#define SPINLOCK_INIT { 0U, -1, 0, 0, NULL, 0, 0ULL }

void     lo_spin_init(struct spinlock *lk, const char *name, const char *file, int line);
uint64_t lo_spin_lock_irqsave(struct spinlock *lk, const char *name, const char *file, int line);
void     lo_spin_unlock_irqrestore(struct spinlock *lk, uint64_t daif, const char *file, int line);
void     lo_spin_lock(struct spinlock *lk, const char *name, const char *file, int line);
void     lo_spin_unlock(struct spinlock *lk, const char *file, int line);
/* Raw acquire/release without push_off/pop_off IRQ accounting: used where
 * the CALLER owns the lock's interrupt discipline (sleep handoff). */
void     lo_spin_lock_raw(struct spinlock *lk, const char *name, const char *file, int line);
void     lo_spin_unlock_raw(struct spinlock *lk, const char *file, int line);

/* Just before every swtch: proc_lock alone may be held across it. */
void     lo_check_swtch(struct spinlock *allowed, const char *file, int line);
void     lo_dump_hold_times(void);
void     lo_announce(void);

/* Of spinlock.c, for the witness: the interrupt count a spin_lock keeps */
void     spin_push_off(void);
void     spin_pop_off(void);

#ifndef LOCKORDER_IMPL
#define spin_init(lk)                 lo_spin_init((lk), #lk, __FILE__, __LINE__)
#define spin_lock_irqsave(lk)         lo_spin_lock_irqsave((lk), #lk, __FILE__, __LINE__)
#define spin_unlock_irqrestore(lk, d) lo_spin_unlock_irqrestore((lk), (d), __FILE__, __LINE__)
#define spin_lock(lk)                 lo_spin_lock((lk), #lk, __FILE__, __LINE__)
#define spin_unlock(lk)               lo_spin_unlock((lk), __FILE__, __LINE__)
#define spin_lock_raw(lk)             lo_spin_lock_raw((lk), #lk, __FILE__, __LINE__)
#define spin_unlock_raw(lk)           lo_spin_unlock_raw((lk), __FILE__, __LINE__)
#endif

#else /* !LOCK_ORDER */

struct spinlock {
    volatile uint32_t locked;
    int               owner_cpu;
};

#define SPINLOCK_INIT { 0U, -1 }

void     spin_init(struct spinlock *lk);
uint64_t spin_lock_irqsave(struct spinlock *lk);
void     spin_unlock_irqrestore(struct spinlock *lk, uint64_t daif);
void     spin_lock(struct spinlock *lk);
void     spin_unlock(struct spinlock *lk);
/* Raw acquire/release without push_off/pop_off IRQ accounting: used where
 * the CALLER owns the lock's interrupt discipline (sleep handoff). */
void     spin_lock_raw(struct spinlock *lk);
void     spin_unlock_raw(struct spinlock *lk);

/* Nothing to check or to say in the image itself */
#define lo_check_swtch(allowed, file, line) ((void)0)
#define lo_dump_hold_times()                ((void)0)
#define lo_announce()                       ((void)0)

#endif /* LOCK_ORDER */

#endif /* MALIX_SPINLOCK_H */
