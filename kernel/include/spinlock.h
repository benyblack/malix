#ifndef MALIX_SPINLOCK_H
#define MALIX_SPINLOCK_H

#include <malix/types.h>

#ifdef LOCK_ORDER

struct spinlock {
    volatile uint32_t locked;
    int               owner_cpu;
    int16_t           lo_class;
    uint8_t           lo_pad[2];
    const char       *lo_name;
    const char       *lo_init_file;
    int               lo_init_line;
    const char       *lo_acq_file;
    int               lo_acq_line;
    uint64_t          lo_acq_ns;
};

#define SPINLOCK_INIT { 0U, -1, 0, { 0, 0 }, NULL, NULL, 0, NULL, 0, 0ULL }

void     lo_spin_init(struct spinlock *lk, const char *name, const char *file, int line);
uint64_t lo_spin_lock_irqsave(struct spinlock *lk, const char *name, const char *file, int line);
void     lo_spin_unlock_irqrestore(struct spinlock *lk, uint64_t daif, const char *file, int line);
void     lo_spin_lock(struct spinlock *lk, const char *name, const char *file, int line);
void     lo_spin_unlock(struct spinlock *lk, const char *file, int line);
void     lo_spin_lock_raw(struct spinlock *lk, const char *name, const char *file, int line);
void     lo_spin_unlock_raw(struct spinlock *lk, const char *file, int line);
void     lo_check_swtch(struct spinlock *allowed, const char *file, int line);
void     lo_dump_hold_times(void);

/* Helpers exported by spinlock.c for lockorder.c */
void     spin_push_off(void);
void     spin_pop_off(void);

#ifndef LOCKORDER_IMPL
#define spin_init(lk)                   lo_spin_init((lk), #lk, __FILE__, __LINE__)
#define spin_lock_irqsave(lk)           lo_spin_lock_irqsave((lk), #lk, __FILE__, __LINE__)
#define spin_unlock_irqrestore(lk, d)   lo_spin_unlock_irqrestore((lk), (d), __FILE__, __LINE__)
#define spin_lock(lk)                   lo_spin_lock((lk), #lk, __FILE__, __LINE__)
#define spin_unlock(lk)                 lo_spin_unlock((lk), __FILE__, __LINE__)
#define spin_lock_raw(lk)               lo_spin_lock_raw((lk), #lk, __FILE__, __LINE__)
#define spin_unlock_raw(lk)             lo_spin_unlock_raw((lk), __FILE__, __LINE__)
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

#define lo_check_swtch(allowed, file, line) ((void)0)
#define lo_dump_hold_times()                ((void)0)

#endif /* LOCK_ORDER */

#endif /* MALIX_SPINLOCK_H */
