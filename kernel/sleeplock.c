#include "sleeplock.h"
#include "kstring.h"
#include "proc.h"
#include "smp.h"

/* The take and the give of a lock that sleeps, the same in the image and in
 * the build of the witness; the witness (kernel/lockorder.c) has its word
 * around them, through acquire_sleep and release_sleep.  The take is in
 * order: each to ask is given a ticket, and the ticket after the one that
 * holds the lock is served next, so none is passed over.  A waiter sleeps on
 * the place of its ticket among sixteen, and the one giving the lock wakes
 * the place of the ticket to be served.  Two whose tickets are sixteen apart
 * share a place: woken with the other, the one whose ticket is not to be
 * served asks again, and sleeps on.
 *
 * A waiter sleeps as every waiter of the kernel sleeps: with the interrupts
 * as the caller had them, which in a call of a system is off, from its entry
 * to its return.  The CPU given up takes them in the scheduler, for the
 * thread it switches in or for its wait for one. */

void sleeplock_init(struct sleeplock *sl, const char *name) {
    spin_init(&sl->lk);
    sl->locked    = 0;
    sl->next      = 0;
    sl->serving   = 0;
    sl->name      = name;
    sl->owner_cpu = -1;
    sl->owner     = NULL;
    memset(sl->slot, 0, sizeof(sl->slot));
}

void sleeplock_take(struct sleeplock *sl) {
    uint64_t daif = spin_lock_irqsave(&sl->lk);
    uint32_t ticket = sl->next++;
    while (sl->locked || ticket != sl->serving) {
        /* Sleeps with lk handed over raw, and has it back on its return */
        proc_sleep_unlock(&sl->slot[ticket % SLEEPQUEUE], &sl->lk);
    }
    sl->locked    = 1;
    sl->owner     = proc_current();
    sl->owner_cpu = (int)smp_cpu_id();
    spin_unlock_irqrestore(&sl->lk, daif);
}

void sleeplock_give(struct sleeplock *sl) {
    uint64_t daif = spin_lock_irqsave(&sl->lk);
    sl->locked    = 0;
    sl->owner     = NULL;
    sl->owner_cpu = -1;
    sl->serving++;
    bool asked = sl->next != sl->serving; /* a ticket out that is not served yet */
    spin_unlock_irqrestore(&sl->lk, daif);
    if (asked) {
        proc_wakeup(&sl->slot[sl->serving % SLEEPQUEUE]);
    }
}
