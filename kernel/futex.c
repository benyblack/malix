#include "futex.h"
#include "arch.h"
#include "kstring.h"
#include "mmu.h"
#include "proc.h"
#include "smp.h"
#include "spinlock.h"
#include "syscall.h"
#include "timer.h"
#include "vm.h"

#ifndef ETIMEDOUT
#define ETIMEDOUT 110
#endif
#ifndef EFAULT
#define EFAULT 14
#endif

/* Real futex(2): waiters are keyed by the PHYSICAL address of the uaddr word
 * (shared mappers agree), queued in a spinlock-protected hash table.  The
 * value is re-checked under the futex lock after enqueueing and immediately
 * before sleeping, so a concurrent FUTEX_WAKE (which takes the same lock
 * after changing userspace memory) can never be lost. */

#define FUTEX_HASH_SIZE 64U
#define FUTEX_HASH_MASK (FUTEX_HASH_SIZE - 1U)

struct linux_timespec_f {
    int64_t tv_sec;
    int64_t tv_nsec;
};

static struct spinlock futex_lk = SPINLOCK_INIT;
static struct proc    *futex_hash[FUTEX_HASH_SIZE]; /* chains via futex_next */

void futex_init(void) {
    spin_init(&futex_lk);
    memset(futex_hash, 0, sizeof(futex_hash));
}

static uint32_t futex_hash_of(uint64_t key) {
    uint64_t h = key >> 4;
    h ^= h >> 17;
    h *= 0x9E3779B97F4A7C15UL;
    return (uint32_t)(h >> 32) & FUTEX_HASH_MASK;
}

/* Translate uaddr through p's page tables (faulting it in) and return the
 * physical address of the 4-byte word, or 0 on failure.  write=true also
 * requires a writable mapping (FUTEX_WAKE_OP mutates the word). */
static uint64_t futex_key_for(struct proc *p, uint64_t uaddr, bool write) {
    if ((uaddr & 3UL) != 0) {
        return 0;
    }
    if (vm_ensure_mapped(p, uaddr, write) < 0) {
        return 0;
    }
    uint64_t pa = write ? mmu_lookup_pa_write(p->mm->pagetable, uaddr)
                        : mmu_lookup_pa(p->mm->pagetable, uaddr);
    if (!pa) {
        return 0;
    }
    return (pa & ~PAGE_MASK) | (uaddr & (PAGE_SIZE - 1UL));
}

static uint32_t futex_read_key(uint64_t key) {
    return *(volatile uint32_t *)PHYS_TO_VIRT(key & ~PAGE_MASK);
}

static void futex_write_key(uint64_t key, uint32_t val) {
    *(volatile uint32_t *)PHYS_TO_VIRT(key & ~PAGE_MASK) = val;
}

/* Remove p from its hash chain (futex_lk held) */
static void futex_unlink_locked(struct proc *p) {
    struct proc **pp = &futex_hash[futex_hash_of(p->futex_key)];
    while (*pp && *pp != p) {
        pp = &(*pp)->futex_next;
    }
    if (*pp) {
        *pp = p->futex_next;
    }
    p->futex_on_list = false;
    p->futex_next = NULL;
}

/* Wake up to nr waiters matching (key, bits); returns number woken.
 * futex_lk held on entry and kept held; the caller raises an IPI after
 * unlocking when *woke_out was set. */
static int futex_wake_locked(uint64_t key, int nr, uint32_t bits, bool *woke_out) {
    int woken = 0;
    struct proc **pp = &futex_hash[futex_hash_of(key)];
    while (*pp && woken < nr) {
        struct proc *w = *pp;
        if (w->futex_key == key && (w->futex_bits & bits) != 0) {
            *pp = w->futex_next;
            w->futex_on_list = false;
            w->futex_next = NULL;
            proc_wake_one_locked(w);
            *woke_out = true;
            woken++;
        } else {
            pp = &w->futex_next;
        }
    }
    return woken;
}

int futex_wake_key(uint64_t key, int nr, uint32_t bits) {
    if (nr <= 0) {
        return 0;
    }
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&futex_lk);
    int n = futex_wake_locked(key, nr, bits, &woke);
    spin_unlock_irqrestore(&futex_lk, daif);
    if (woke) {
        smp_wakeup_others();
    }
    return n;
}

/* futex_wake on a user address: translate through the given thread's page
 * tables (used on thread exit for clear_child_tid) */
int64_t futex_wake_addr(struct proc *p, uint64_t uaddr, int nr, uint32_t bits) {
    if (!p || !p->mm) {
        return -EINVAL;
    }
    uint64_t key = futex_key_for(p, uaddr, false);
    if (!key) {
        return -EFAULT;
    }
    futex_wake_key(key, nr, bits);
    return 0;
}

/* timespec (user VA) -> relative ticks; absolute when is_abs */
static uint64_t futex_deadline_ticks(struct proc *p, uint64_t ts_va,
                                     bool is_abs, bool realtime,
                                     int *err_out) {
    struct linux_timespec_f ts;
    if (copy_from_user(p, &ts, ts_va, sizeof(ts)) < 0) {
        *err_out = -EFAULT;
        return 0;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) {
        *err_out = -EINVAL;
        return 0;
    }
    uint64_t ns = (uint64_t)ts.tv_sec * 1000000000UL + (uint64_t)ts.tv_nsec;
    if (is_abs) {
        uint64_t now_ns;
        if (realtime) {
            uint64_t ms = timer_uptime_ms();
            now_ns = (uint64_t)timer_walltime_s() * 1000000000UL +
                     (ms % 1000UL) * 1000000UL;
        } else {
            now_ns = timer_mono_ns();
        }
        ns = (ns > now_ns) ? ns - now_ns : 0;
    }
    uint64_t tick_ns = 1000000000UL / TIMER_HZ;
    if (ns == 0) {
        return 0;
    }
    return (ns + tick_ns - 1UL) / tick_ns;
}

/* FUTEX_WAIT / FUTEX_WAIT_BITSET core.  ts_va is the raw x4 argument: for
 * WAIT it is the relative-timeout timespec pointer, for WAIT_BITSET the
 * absolute one; 0 means wait forever. */
static int64_t futex_do_wait(struct proc *p, uint64_t uaddr, uint32_t val,
                             uint64_t ts_va, bool is_abs, bool realtime,
                             uint32_t bits) {
    uint64_t deadline_ticks = 0;
    if (ts_va != 0) {
        int err = 0;
        deadline_ticks = futex_deadline_ticks(p, ts_va, is_abs, realtime, &err);
        if (err < 0) {
            return err;
        }
    }
    uint64_t key = futex_key_for(p, uaddr, false);
    if (!key) {
        return -EFAULT;
    }
    uint64_t start = timer_ticks();
    uint64_t daif = spin_lock_irqsave(&futex_lk);
    if (futex_read_key(key) != val) {
        spin_unlock_irqrestore(&futex_lk, daif);
        return -EAGAIN;
    }
    /* Enqueue under the futex lock */
    uint32_t b = futex_hash_of(key);
    p->futex_key = key;
    p->futex_bits = bits;
    p->futex_on_list = true;
    p->futex_next = futex_hash[b];
    futex_hash[b] = p;
    spin_unlock_irqrestore(&futex_lk, daif);

    /* Register as sleeping under proc_lock (taken with IRQs enabled: the
     * swtch handoff needs intena).  A FUTEX_WAKE that raced ahead of our
     * registration already removed us from the list (futex_lk) and its
     * proc_wake_one blocked on proc_lock until we got here, so checking
     * on_list under proc_lock closes the race. */
    proc_lock_take();
    if (!p->futex_on_list) {
        proc_lock_give();
        return 0; /* woken before we slept */
    }
    uint64_t deadline_abs = 0;
    if (deadline_ticks > 0) {
        deadline_abs = timer_ticks() + deadline_ticks;
    }
    proc_sleep_registered((void *)(uintptr_t)key, deadline_abs);
    proc_lock_give();

    if (p->futex_on_list) {
        /* Not woken by a futex op: timeout or signal */
        uint64_t d2 = spin_lock_irqsave(&futex_lk);
        futex_unlink_locked(p);
        spin_unlock_irqrestore(&futex_lk, d2);
        if (deadline_ticks > 0 && timer_ticks() - start >= deadline_ticks) {
            return -ETIMEDOUT;
        }
        return -EINTR;
    }
    return 0;
}

/* Move waiters from key1 to key2: wake up to nr_wake, requeue up to
 * nr_requeue of the rest.  futex_lk held only inside. */
static int64_t futex_requeue_keys(uint64_t key1, uint64_t key2,
                                  int nr_wake, int nr_requeue) {
    bool woke = false;
    uint64_t daif = spin_lock_irqsave(&futex_lk);
    int n = futex_wake_locked(key1, nr_wake, FUTEX_BITSET_MATCH_ANY, &woke);
    int moved = 0;
    struct proc **pp = &futex_hash[futex_hash_of(key1)];
    while (*pp && moved < nr_requeue) {
        struct proc *w = *pp;
        if (w->futex_key == key1) {
            *pp = w->futex_next;
            w->futex_key = key2;
            w->futex_bits = FUTEX_BITSET_MATCH_ANY;
            uint32_t b2 = futex_hash_of(key2);
            w->futex_next = futex_hash[b2];
            futex_hash[b2] = w;
            moved++;
        } else {
            pp = &w->futex_next;
        }
    }
    spin_unlock_irqrestore(&futex_lk, daif);
    if (woke) {
        smp_wakeup_others();
    }
    return (int64_t)n;
}

/* aarch64 kernel futex signature: futex(uaddr, op, val, timeout|val2,
 * uaddr2, val3) */
int64_t futex_syscall(struct proc *p, uint64_t uaddr, uint32_t op_full,
                      uint32_t val, uint64_t ts_or_val2, uint64_t uaddr2,
                      uint32_t val3) {
    uint32_t op = op_full & 0x7FU;
    bool realtime = (op_full & FUTEX_CLOCK_REALTIME) != 0;
    /* FUTEX_PRIVATE_FLAG only affects key sharing scope; our physical keying
     * behaves correctly for both private and shared futexes */

    if ((uaddr & 3UL) != 0) {
        return -EINVAL;
    }
    switch (op) {
    case FUTEX_WAIT:
        return futex_do_wait(p, uaddr, val, ts_or_val2, false, realtime,
                             FUTEX_BITSET_MATCH_ANY);

    case FUTEX_WAIT_BITSET:
        if (val3 == 0) {
            return -EINVAL;
        }
        return futex_do_wait(p, uaddr, val, ts_or_val2, true, realtime, val3);

    case FUTEX_WAKE:
    case FUTEX_WAKE_BITSET: {
        if ((uaddr & 3UL) != 0) {
            return -EINVAL;
        }
        uint64_t key = futex_key_for(p, uaddr, false);
        if (!key) {
            return -EFAULT;
        }
        return (int64_t)futex_wake_key(key, (int)val,
                                       op == FUTEX_WAKE ? FUTEX_BITSET_MATCH_ANY
                                                        : val3);
    }

    case FUTEX_REQUEUE:
    case FUTEX_CMP_REQUEUE: {
        int nr_wake = (int)val;
        int nr_requeue = (int)(int32_t)ts_or_val2;
        if (nr_wake < 0 || nr_requeue < 0 || (uaddr2 & 3UL) != 0) {
            return -EINVAL;
        }
        uint64_t key1 = futex_key_for(p, uaddr, false);
        uint64_t key2 = futex_key_for(p, uaddr2, false);
        if (!key1 || !key2) {
            return -EFAULT;
        }
        if (op == FUTEX_CMP_REQUEUE) {
            uint64_t daif = spin_lock_irqsave(&futex_lk);
            uint32_t cur = futex_read_key(key1);
            spin_unlock_irqrestore(&futex_lk, daif);
            if (cur != val3) {
                return -EAGAIN;
            }
        }
        return futex_requeue_keys(key1, key2, nr_wake, nr_requeue);
    }

    case FUTEX_WAKE_OP: {
        /* oldval = *uaddr2; *uaddr2 OP= oparg; always wake nr_wake on uaddr1;
         * also wake nr_wake2 on uaddr2 when (oldval cmpop cmparg). */
        int nr_wake = (int)val;
        int nr_wake2 = (int)(int32_t)ts_or_val2;
        uint32_t encoded = val3;
        uint32_t cmparg = (encoded >> 24) & 0xFFFU;
        uint32_t oparg = (encoded >> 12) & 0xFFFU;
        uint32_t cmp_op = encoded >> 28;
        uint32_t aop = encoded & 0xFU;
        if (cmp_op > 5 || aop > 4 || nr_wake < 0 || nr_wake2 < 0 ||
            (uaddr2 & 3UL) != 0) {
            return -EINVAL;
        }
        uint64_t key1 = futex_key_for(p, uaddr, false);
        uint64_t key2 = futex_key_for(p, uaddr2, true);
        if (!key1 || !key2) {
            return -EFAULT;
        }
        int64_t op_ext = (oparg & 0x800U) ? (int64_t)(int32_t)(oparg | 0xFFFFF000UL)
                                          : (int64_t)oparg;
        int64_t cmp_ext = (cmparg & 0x800U) ? (int64_t)(int32_t)(cmparg | 0xFFFFF000UL)
                                            : (int64_t)cmparg;
        uint64_t daif = spin_lock_irqsave(&futex_lk);
        uint32_t oldval = futex_read_key(key2);
        uint32_t newval = oldval;
        switch (aop) {
        case 0: newval = (uint32_t)op_ext; break;                        /* SET */
        case 1: newval = (uint32_t)((int32_t)oldval + (int32_t)op_ext); break; /* ADD */
        case 2: newval = oldval | (uint32_t)op_ext; break;               /* OR */
        case 3: newval = oldval & ~(uint32_t)op_ext; break;              /* ANDN */
        case 4: newval = oldval ^ (uint32_t)op_ext; break;               /* XOR */
        }
        futex_write_key(key2, newval);
        bool woke = false;
        int n1 = futex_wake_locked(key1, nr_wake, FUTEX_BITSET_MATCH_ANY, &woke);
        int n2 = 0;
        int64_t o = (int32_t)oldval;
        bool cond = false;
        switch (cmp_op) {
        case 0: cond = o == cmp_ext; break;
        case 1: cond = o != cmp_ext; break;
        case 2: cond = o < cmp_ext; break;
        case 3: cond = o <= cmp_ext; break;
        case 4: cond = o > cmp_ext; break;
        case 5: cond = o >= cmp_ext; break;
        }
        if (cond) {
            n2 = futex_wake_locked(key2, nr_wake2, FUTEX_BITSET_MATCH_ANY, &woke);
        }
        spin_unlock_irqrestore(&futex_lk, daif);
        if (woke) {
            smp_wakeup_others();
        }
        return (int64_t)(n1 + n2);
    }

    case FUTEX_LOCK_PI:
    case FUTEX_UNLOCK_PI:
    case FUTEX_TRYLOCK_PI:
    case FUTEX_WAIT_REQUEUE_PI:
    case FUTEX_CMP_REQUEUE_PI:
        return -ENOSYS; /* PI futexes are not provided */

    default:
        return -EINVAL;
    }
}
