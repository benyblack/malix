#ifndef MALIX_SPINLOCK_H
#define MALIX_SPINLOCK_H

#include <malix/types.h>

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

#endif /* MALIX_SPINLOCK_H */
