#define LOCKORDER_IMPL
#include "spinlock.h"
#include "arch.h"
#include "smp.h"

/* AArch64 DAIF.I bit (bit 7 in PSTATE/DAIF) */
#define DAIF_IRQ_BIT (1UL << 7)

#ifndef LOCK_ORDER
static inline void spin_acquire_raw(volatile uint32_t *locked) {
    uint32_t tmp;
    uint32_t status;
    __asm__ volatile(
        "sevl\n\t"
        "1:\n\t"
        "wfe\n\t"
        "2:\n\t"
        "ldaxr %w0, [%2]\n\t"
        "cbnz  %w0, 1b\n\t"
        "stlxr %w1, %w3, [%2]\n\t"
        "cbnz  %w1, 2b\n\t"
        : "=&r"(tmp), "=&r"(status)
        : "r"(locked), "r"(1U)
        : "memory"
    );
}

static inline void spin_release_raw(volatile uint32_t *locked) {
    __asm__ volatile(
        "stlr wzr, [%0]\n\t"
        "sev\n\t"
        :: "r"(locked)
        : "memory"
    );
}
#endif

static void push_off(void) {
    /* Reads the previous IRQ state and MASKS interrupts: a plain spin_lock
     * must behave like spin_lock_irqsave with respect to interrupt context
     * lock users (timer tick, console signal delivery, network rx). */
    uint64_t daif = irq_save();
    irq_disable();
    struct cpu *c = smp_cpu();
    if (c->noff == 0) {
        c->intena = (daif & DAIF_IRQ_BIT) == 0;
    }
    c->noff++;
}

static void pop_off(void) {
    struct cpu *c = smp_cpu();
    if (c->noff > 0) {
        c->noff--;
    }
    if (c->noff == 0 && c->intena) {
        irq_enable();
    }
}

#ifdef LOCK_ORDER
void spin_push_off(void) {
    push_off();
}

void spin_pop_off(void) {
    pop_off();
}
#else
void spin_init(struct spinlock *lk) {
    lk->locked = 0U;
    lk->owner_cpu = -1;
}

uint64_t spin_lock_irqsave(struct spinlock *lk) {
    uint64_t daif = irq_save();
    spin_acquire_raw(&lk->locked);
    lk->owner_cpu = (int)smp_cpu_id();
    return daif;
}

void spin_unlock_irqrestore(struct spinlock *lk, uint64_t daif) {
    lk->owner_cpu = -1;
    spin_release_raw(&lk->locked);
    irq_restore(daif);
}

void spin_lock(struct spinlock *lk) {
    push_off();
    spin_acquire_raw(&lk->locked);
    lk->owner_cpu = (int)smp_cpu_id();
}

void spin_unlock(struct spinlock *lk) {
    lk->owner_cpu = -1;
    spin_release_raw(&lk->locked);
    pop_off();
}

void spin_lock_raw(struct spinlock *lk) {
    spin_acquire_raw(&lk->locked);
    lk->owner_cpu = (int)smp_cpu_id();
}

void spin_unlock_raw(struct spinlock *lk) {
    lk->owner_cpu = -1;
    spin_release_raw(&lk->locked);
}
#endif
