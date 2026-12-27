#ifndef MALIX_SLEEPLOCK_H
#define MALIX_SLEEPLOCK_H

#include "spinlock.h"

struct proc;

/* A lock to hold across an operation on the disk.
 *
 * A spinlock keeps the interrupts off of every CPU that holds it and of
 * every one that waits for it, which is what it is for, and is wrong for as
 * long as a disk takes to answer.  The lock of the files was held across
 * each read and write of the disk, and under a build every CPU came to wait
 * for it: on a host whose disk answered one read in 250 ms, the four of the
 * guest stood still for it, and no timer was taken in that time.
 *
 * This one is waited for sleeping.  The thread that would take it and cannot
 * gives up its CPU until the one holding it lets go; the first to have asked
 * is the first to have it.  A wait for the disk is waited by the one thread
 * that asked the disk; the others that come to it give up their CPUs, and a
 * timer is taken meanwhile.
 *
 * A lock that sleeps is taken with no spinlock held, for it may give up the
 * CPU there, and what the CPU holds would be held through the switch: the
 * witness of the locks (make build-lockorder) stops the kernel where one is
 * taken with a spinlock held.  Spinlocks are taken under it as under any
 * lock, in the orders the witness knows. */
#define SLEEPQUEUE 16

struct sleeplock {
    struct spinlock lk;       /* what is below, and the handoff to sleep */
    uint32_t         locked;  /* one thread holds it */
    uint32_t         next;    /* the ticket the next to ask is given */
    uint32_t         serving; /* the ticket that may hold it now */
    const char      *name;
    int              owner_cpu; /* the CPU that took it, -1 where none holds it */
    struct proc     *owner;   /* the thread that took it, NULL before there are threads */
    uint8_t        slot[SLEEPQUEUE]; /* a waiter sleeps on its ticket's */
#ifdef LOCK_ORDER
    int16_t      lo_class;      /* the witness's class of the lock */
    const char * lo_acq_file;   /* where the thread that holds it took it, */
    int          lo_acq_line;   /* and when: */
    uint64_t     lo_acq_ns;
#endif
};

void sleeplock_init(struct sleeplock *sl, const char *name);
/* The take and the give themselves.  A file of the kernel takes one with
 * acquire_sleep and gives it with release_sleep: the witness has its say
 * around these. */
void sleeplock_take(struct sleeplock *sl);
void sleeplock_give(struct sleeplock *sl);

#ifdef LOCK_ORDER
#define acquire_sleep(sl) lo_acquire_sleep((sl), #sl, __FILE__, __LINE__)
#define release_sleep(sl) lo_release_sleep((sl), __FILE__, __LINE__)
void lo_acquire_sleep(struct sleeplock *sl, const char *name, const char *file, int line);
void lo_release_sleep(struct sleeplock *sl, const char *file, int line);
#else
#define acquire_sleep(sl) sleeplock_take(sl)
#define release_sleep(sl) sleeplock_give(sl)
#endif

#endif /* MALIX_SLEEPLOCK_H */
