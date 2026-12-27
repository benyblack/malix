#define LOCKORDER_IMPL
#include "spinlock.h"
#include "arch.h"
#include "board.h"
#include "kstring.h"
#include "proc.h"
#include "sleeplock.h"
#include "smp.h"
#include "timer.h"
#include "uart.h"

#ifdef LOCK_ORDER

/* The lock-order witness, built only with -DLOCK_ORDER (make
 * build-lockorder): every spinlock of the kernel is taken and given
 * through here, by the macros of spinlock.h, and no call site changes.
 *
 * What it sees of each acquire and release:
 *
 *   order      every lock the CPU holds when it takes another makes an edge
 *              from the class of the first to the class of the second.  A
 *              class is a lock by where it is initialised, so the locks of
 *              one kind, as the ttys, are one class.  The edges seen make a
 *              graph, and an edge that would close a cycle in it is an
 *              inversion: the two orders can be taken at once on two CPUs,
 *              and each then waits for the other for good.
 *   recursion  a lock the CPU already holds, taken again
 *   deadlock   a CPU that has waited long for a lock is followed through
 *              the CPU that holds it to what that one waits for; a road
 *              that comes back is a cycle that is live now
 *   swtch      a context switch with anything held but proc_lock, or with
 *              the interrupt count of a lock that is not proc_lock's still
 *              on the CPU
 *   sleep      a lock that sleeps (kernel/sleeplock.c), which may give up
 *              the CPU to wait: taken with a spinlock held, taken again by
 *              the one holding it, or given by one not holding it.  The
 *              orders among the locks that sleep are watched as the others
 *              are (each is held by a thread, and not by a CPU), and how
 *              long each was held
 *   hold time  how long each lock was held at its longest, and where
 *
 * A violation halts the kernel as kpanic does, both ends of it named by
 * lock and source line.  With lockorder=report on the command line an
 * inversion is reported once and the kernel goes on, to find them all in
 * one run.  The hold times are printed where the machine is switched off.
 *
 * Nothing here takes a spinlock of the kernel's, and a report goes to the
 * UART without uart_tx_lock: a violation is found while the CPU holds
 * locks, and one of them may be uart_tx_lock. */

#define LO_MAX_CLASSES        64
#define LO_MAX_HELD           16
/* every so many tries of a waiting CPU, the road it is on is followed */
#define LO_DEADLOCK_INTERVAL  65536U

struct lo_class {
    const char *name;
    const char *init_file;
    int         init_line;
    uintptr_t   static_addr;
};

struct lo_edge {
    volatile uint8_t seen;
    uint8_t          reported;
    const char      *outer_file;
    int              outer_line;
    const char      *inner_file;
    int              inner_line;
};

struct lo_held_entry {
    struct spinlock *lk;
    int              cls;
    const char      *file;
    int              line;
};

struct lo_cpu_state {
    struct lo_held_entry   held[LO_MAX_HELD];
    int                    held_count;
    struct spinlock *volatile waiting_for;
    const char *volatile   wait_file;
    volatile int           wait_line;
    volatile uint8_t       saying;     /* this CPU's report is being written */
    volatile uint8_t       print_held; /* and the console is this CPU's */
};

struct lo_stat {
    uint64_t    acq_count;
    uint64_t    max_hold_ns;
    const char *max_file;
    int         max_line;
};

struct lo_hop {
    int         from;
    int         to;
    const char *outer_file;
    int         outer_line;
    const char *inner_file;
    int         inner_line;
};

static volatile uint32_t   lo_meta_lk;  /* the classes and the edges */
static volatile uint32_t   lo_print_lk; /* the console, while a report is written */
static volatile uint32_t   lo_halted;
static struct lo_class     lo_classes[LO_MAX_CLASSES];
static int                 lo_num_classes;
static struct lo_edge      lo_edges[LO_MAX_CLASSES][LO_MAX_CLASSES];
/* the classes an edge leads on to from each class, through other edges */
static uint64_t            lo_reach[LO_MAX_CLASSES];
static struct lo_hop       lo_path[LO_MAX_CLASSES]; /* under lo_print_lk */
static uint64_t            lo_total_edges;
static uint64_t            lo_inversions;
static struct lo_cpu_state lo_cpus[MAX_CPUS];
static struct lo_stat      lo_stats[MAX_CPUS][LO_MAX_CLASSES];

static struct lo_cpu_state *lo_cs(void) {
    return &lo_cpus[smp_cpu_id()];
}

/* --- The console --- */

static void lo_putc(char c) {
    if (lo_cs()->saying) {
        uart_putc_raw(c);
    }
}

static void lo_puts(const char *s) {
    if (!s) {
        s = "(null)";
    }
    while (*s) {
        lo_putc(*s++);
    }
}

static void lo_putu(uint64_t v) {
    char buf[24];
    int i = 0;
    if (v == 0) {
        lo_putc('0');
        return;
    }
    while (v > 0) {
        buf[i++] = (char)('0' + (v % 10ULL));
        v /= 10ULL;
    }
    while (i > 0) {
        lo_putc(buf[--i]);
    }
}

static void lo_put_site(const char *file, int line) {
    lo_puts(file ? file : "?");
    lo_putc(':');
    lo_putu(line > 0 ? (uint64_t)line : 0ULL);
}

/* Raw acquire and release for the two locks of the witness, which none of
 * the macros see. */
static inline uint32_t lo_trylock(volatile uint32_t *locked) {
    uint32_t cur;
    uint32_t st;
    __asm__ volatile(
        "ldaxr %w0, [%2]\n\t"
        "cbnz  %w0, 1f\n\t"
        "stlxr %w1, %w3, [%2]\n\t"
        "b     2f\n\t"
        "1:\n\t"
        "mov   %w1, #1\n\t"
        "2:\n\t"
        : "=&r"(cur), "=&r"(st)
        : "r"(locked), "r"(1U)
        : "memory"
    );
    return st; /* 0 when the lock is this CPU's */
}

static inline void lo_lock(volatile uint32_t *locked) {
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

static inline void lo_unlock(volatile uint32_t *locked) {
    __asm__ volatile(
        "stlr wzr, [%0]\n\t"
        "sev\n\t"
        :: "r"(locked)
        : "memory"
    );
}

/* The console for a report, and back.  A CPU that finds another has halted
 * the kernel says nothing: that one's report is the one to read.  One that
 * cannot get the console at all, its holder being stuck, writes all the
 * same: a report that interleaves with another beats none. */
static void lo_report_begin(void) {
    struct lo_cpu_state *cs = lo_cs();
    cs->saying = 1U;
    if (cs->print_held) {
        return;
    }
    for (uint32_t i = 0; i < 2000000U; i++) {
        if (lo_trylock(&lo_print_lk) == 0U) {
            if (lo_halted) {
                lo_unlock(&lo_print_lk);
                break;
            }
            cs->print_held = 1U;
            return;
        }
        if (lo_halted) {
            break;
        }
    }
    if (lo_halted) {
        cs->saying = 0U;
    }
}

static void lo_report_end(void) {
    struct lo_cpu_state *cs = lo_cs();
    if (cs->saying) {
        uart_flush();
    }
    cs->saying = 0U;
    if (cs->print_held) {
        cs->print_held = 0U;
        lo_unlock(&lo_print_lk);
    }
}

/* The console is kept for good: after the halt nothing more is said, by
 * anyone. */
static void lo_halt(const char *reason) {
    irq_disable();
    lo_report_begin();
    lo_halted = 1U;
    lo_puts("\n[KERNEL PANIC] lockorder: ");
    lo_puts(reason);
    lo_puts("\nSystem halted.\n");
    uart_flush();
    for (;;) {
        cpu_wfi();
    }
}

static bool lo_report_mode(void) {
    const char *s = g_board.cmdline;
    const char *tok = "lockorder=report";
    size_t n = strlen(tok);
    while (*s == ' ') {
        s++;
    }
    while (*s != '\0') {
        const char *word = s;
        while (*s != '\0' && *s != ' ') {
            s++;
        }
        if ((size_t)(s - word) == n && strncmp(word, tok, n) == 0) {
            return true;
        }
        while (*s == ' ') {
            s++;
        }
    }
    return false;
}

/* --- Classes --- */

static const char *lo_clean_name(const char *name) {
    if (!name) {
        return "?";
    }
    while (*name == ' ' || *name == '&' || *name == '(') {
        name++;
    }
    return *name ? name : "?";
}

/* The class of LK: the one its spin_init gave it, or for a lock never
 * initialised, the one of its address (a static lock).  0 when the table
 * is full, and such locks are not watched. */
static int lo_class_of(struct spinlock *lk, const char *name,
                       const char *file, int line) {
    if (lk->lo_class > 0) {
        return (int)lk->lo_class;
    }

    uint64_t daif = irq_save();
    lo_lock(&lo_meta_lk);

    int cid = 0;
    uintptr_t addr = (uintptr_t)lk;
    for (int i = 1; i <= lo_num_classes; i++) {
        if (lo_classes[i].static_addr == addr) {
            cid = i;
            break;
        }
    }
    if (cid == 0 && lo_num_classes < LO_MAX_CLASSES - 1) {
        cid = ++lo_num_classes;
        lo_classes[cid].name = lo_clean_name(name);
        lo_classes[cid].init_file = file;
        lo_classes[cid].init_line = line;
        lo_classes[cid].static_addr = addr;
    }
    if (cid > 0) {
        lk->lo_class = (int16_t)cid;
    }

    lo_unlock(&lo_meta_lk);
    irq_restore(daif);
    return cid;
}

static void lo_put_class(int cid) {
    if (cid > 0 && cid <= lo_num_classes) {
        lo_puts(lo_classes[cid].name);
        lo_puts(" (");
        lo_put_site(lo_classes[cid].init_file, lo_classes[cid].init_line);
        lo_putc(')');
    } else {
        lo_puts("class#");
        lo_putu((uint64_t)(cid > 0 ? cid : 0));
    }
}

/* --- Order --- */

/* The edges from SRC to DST, the shortest way, in lo_path; how many there
 * are.  The meta lock and the console are held. */
static int lo_find_path(int src, int dst) {
    int parent[LO_MAX_CLASSES];
    int queue[LO_MAX_CLASSES];
    for (int i = 0; i < LO_MAX_CLASSES; i++) {
        parent[i] = -1;
    }
    int head = 0;
    int tail = 0;
    parent[src] = src;
    queue[tail++] = src;
    bool found = false;
    while (head < tail) {
        int u = queue[head++];
        if (u == dst) {
            found = true;
            break;
        }
        for (int v = 1; v <= lo_num_classes; v++) {
            if (lo_edges[u][v].seen && parent[v] == -1) {
                parent[v] = u;
                queue[tail++] = v;
            }
        }
    }
    if (!found) {
        return 0;
    }

    int nodes[LO_MAX_CLASSES];
    int n = 0;
    for (int cur = dst; cur != src && n < LO_MAX_CLASSES; cur = parent[cur]) {
        nodes[n++] = cur;
    }
    if (n >= LO_MAX_CLASSES) {
        return 0;
    }
    nodes[n++] = src;

    int hops = 0;
    for (int i = n - 1; i > 0 && hops < LO_MAX_CLASSES; i--) {
        int u = nodes[i];
        int v = nodes[i - 1];
        lo_path[hops].from = u;
        lo_path[hops].to = v;
        lo_path[hops].outer_file = lo_edges[u][v].outer_file;
        lo_path[hops].outer_line = lo_edges[u][v].outer_line;
        lo_path[hops].inner_file = lo_edges[u][v].inner_file;
        lo_path[hops].inner_line = lo_edges[u][v].inner_line;
        hops++;
    }
    return hops;
}

/* The CPU, holding a lock of class OUTER, taken at OUTER_FILE, now takes
 * one of class INNER. */
static void lo_check_edge(int outer, int inner,
                          const char *outer_file, int outer_line,
                          const char *inner_file, int inner_line) {
    if (outer <= 0 || inner <= 0 || outer == inner) {
        return;
    }
    /* Once in, an edge stays: read without the lock, where most acquires end. */
    if (lo_edges[outer][inner].seen) {
        return;
    }

    bool inversion = false;
    uint64_t inv_no = 0;
    uint64_t daif = irq_save();
    lo_lock(&lo_meta_lk);
    if (!lo_edges[outer][inner].seen) {
        if ((lo_reach[inner] & (1ULL << (unsigned)outer)) != 0ULL) {
            /* inner is already taken before outer: the other way round */
            if (!lo_edges[outer][inner].reported) {
                lo_edges[outer][inner].reported = 1U;
                inv_no = ++lo_inversions;
                inversion = true;
            }
        } else {
            lo_edges[outer][inner].outer_file = outer_file;
            lo_edges[outer][inner].outer_line = outer_line;
            lo_edges[outer][inner].inner_file = inner_file;
            lo_edges[outer][inner].inner_line = inner_line;
            /* what inner leads on to, and inner itself, is now reached from
             * outer, and so from every class outer is reached from */
            uint64_t beyond = lo_reach[inner] | (1ULL << (unsigned)inner);
            lo_reach[outer] |= beyond;
            for (int u = 1; u <= lo_num_classes; u++) {
                if ((lo_reach[u] & (1ULL << (unsigned)outer)) != 0ULL) {
                    lo_reach[u] |= beyond;
                }
            }
            __asm__ volatile("dmb ish" ::: "memory");
            lo_edges[outer][inner].seen = 1U;
            lo_total_edges++;
        }
    }
    lo_unlock(&lo_meta_lk);
    irq_restore(daif);
    if (!inversion) {
        return;
    }

    lo_report_begin();
    struct lo_cpu_state *cs = lo_cs();
    if (cs->saying) {
        daif = irq_save();
        lo_lock(&lo_meta_lk);
        int nhops = lo_find_path(inner, outer);
        lo_unlock(&lo_meta_lk);
        irq_restore(daif);

        lo_puts("\n[lockorder] INVERSION #");
        lo_putu(inv_no);
        lo_puts(" on cpu ");
        lo_putu((uint64_t)smp_cpu_id());
        lo_puts(": a lock taken before one it was taken after\n  now:\n    ");
        lo_put_class(outer);
        lo_puts(" [");
        lo_put_site(outer_file, outer_line);
        lo_puts("]\n      -> ");
        lo_put_class(inner);
        lo_puts(" [");
        lo_put_site(inner_file, inner_line);
        lo_puts("]\n  seen before:");
        for (int i = 0; i < nhops; i++) {
            lo_puts("\n    ");
            lo_put_class(lo_path[i].from);
            lo_puts(" [");
            lo_put_site(lo_path[i].outer_file, lo_path[i].outer_line);
            lo_puts("]\n      -> ");
            lo_put_class(lo_path[i].to);
            lo_puts(" [");
            lo_put_site(lo_path[i].inner_file, lo_path[i].inner_line);
            lo_puts("]");
        }
        lo_putc('\n');
    }
    if (lo_report_mode()) {
        lo_report_end();
    } else {
        lo_halt("lock order inversion");
    }
}

/* --- Live deadlock --- */

/* ME has waited long for LK.  The CPU that holds LK is followed to the
 * lock it waits for, and so on: a CPU of the road waiting for a lock ME
 * holds closes a cycle that nothing will open.  A CPU that holds a lock
 * and waits for another has set waiting_for first and clears it only once
 * it has that lock, so the road is one that is taken now.
 *
 * Who holds a lock and what that CPU waits for are read one after the
 * other, and between the two readings the owner may let its lock go and go
 * on to wait for another: a close of a file of the disk writes it back
 * under the lock of the disk and, a moment after, waits for the lock of the
 * files.  Read so, that CPU holds the one and waits for the other, and
 * with a CPU waiting the other way round it makes a cycle that is not: the
 * race suite stopped at one, in one run of nine.  So the owner is read again
 * once its wait is, and where it is another, the road is walked again from
 * the start.  What is said of the road is what was read of it, and not
 * what is read again as it is printed. */
static void lo_check_live_deadlock(struct spinlock *lk,
                                   const char *file, int line) {
    uint32_t me = smp_cpu_id();
    for (int times = 0; times < 4; times++) {
        uint32_t visited = 1U << me;
        /* each CPU of the road, the lock it waits for, and who held that
         * lock as it was read */
        uint32_t road_cpu[MAX_CPUS];
        const struct spinlock *road_lk[MAX_CPUS];
        int road_owner[MAX_CPUS];
        int len = 1;
        road_cpu[0] = me;
        road_lk[0] = lk;

        const struct spinlock *cur = lk;
        bool again = false;
        for (uint32_t step = 0; step < MAX_CPUS; step++) {
            int owner = *(volatile int *)&cur->owner_cpu;
            if (owner < 0 || owner >= (int)MAX_CPUS) {
                return;
            }
            road_owner[step] = owner;
            if ((uint32_t)owner == me) {
                lo_report_begin();
                if (lo_cs()->saying) {
                    lo_puts("\n[lockorder] LIVE DEADLOCK, a cycle the CPUs are in now:\n");
                    for (int i = 0; i < len; i++) {
                        uint32_t w = road_cpu[i];
                        const struct lo_cpu_state *wcs = &lo_cpus[w];
                        const struct spinlock *wlk = road_lk[i];
                        lo_puts("  cpu ");
                        lo_putu((uint64_t)w);
                        lo_puts(" waits for ");
                        lo_put_class((int)wlk->lo_class);
                        lo_puts(" [");
                        lo_put_site(w == me ? file : wcs->wait_file,
                                    w == me ? line : wcs->wait_line);
                        lo_puts("], held by cpu ");
                        lo_putu((uint64_t)road_owner[i]);
                        lo_puts(" [");
                        lo_put_site(wlk->lo_acq_file, wlk->lo_acq_line);
                        lo_puts("]\n");
                    }
                }
                lo_halt("live deadlock cycle");
            }
            if ((visited & (1U << (unsigned)owner)) != 0U) {
                return;
            }
            visited |= 1U << (unsigned)owner;
            __asm__ volatile("dmb ish" ::: "memory");
            const struct spinlock *next = lo_cpus[owner].waiting_for;
            __asm__ volatile("dmb ish" ::: "memory");
            if (!next) {
                return;
            }
            if (*(volatile int *)&cur->owner_cpu != owner) {
                again = true;
                break;
            }
            if (len < (int)MAX_CPUS) {
                road_cpu[len] = (uint32_t)owner;
                road_lk[len] = next;
                len++;
            }
            cur = next;
        }
        if (!again) {
            return;
        }
    }
}

/* --- Acquire and release --- */

static void lo_hw_acquire(struct spinlock *lk, const char *file, int line) {
    if (lo_trylock(&lk->locked) == 0U) {
        return;
    }
    struct lo_cpu_state *cs = lo_cs();
    cs->wait_file = file;
    cs->wait_line = line;
    __asm__ volatile("dmb ish" ::: "memory");
    cs->waiting_for = lk;
    __asm__ volatile("dmb ish" ::: "memory");

    uint32_t spins = 0;
    for (;;) {
        if (*(volatile uint32_t *)&lk->locked == 0U && lo_trylock(&lk->locked) == 0U) {
            break;
        }
        spins++;
        if ((spins & (LO_DEADLOCK_INTERVAL - 1U)) == 0U) {
            lo_check_live_deadlock(lk, file, line);
        }
        __asm__ volatile("yield" ::: "memory");
    }
    __asm__ volatile("dmb ish" ::: "memory");
    cs->waiting_for = NULL;
}

static void lo_before_acquire(struct spinlock *lk, const char *name,
                              const char *file, int line) {
    int cls = lo_class_of(lk, name, file, line);
    struct lo_cpu_state *cs = lo_cs();

    /* the lock is already this CPU's */
    for (int i = 0; i < cs->held_count; i++) {
        if (cs->held[i].lk == lk) {
            lo_report_begin();
            if (cs->saying) {
                lo_puts("\n[lockorder] RECURSIVE LOCK on cpu ");
                lo_putu((uint64_t)smp_cpu_id());
                lo_puts(": ");
                lo_put_class(cls);
                lo_puts("\n  taken at ");
                lo_put_site(cs->held[i].file, cs->held[i].line);
                lo_puts(", taken again at ");
                lo_put_site(file, line);
                lo_puts("\n");
            }
            lo_halt("recursive spinlock acquire");
        }
    }

    /* every lock the CPU holds is taken before this one */
    for (int i = 0; i < cs->held_count; i++) {
        lo_check_edge(cs->held[i].cls, cls,
                      cs->held[i].file, cs->held[i].line, file, line);
    }
}

static void lo_after_acquire(struct spinlock *lk, const char *file, int line) {
    lk->owner_cpu = (int)smp_cpu_id();
    lk->lo_acq_file = file;
    lk->lo_acq_line = line;
    lk->lo_acq_ns = timer_mono_ns();

    struct lo_cpu_state *cs = lo_cs();
    if (cs->held_count >= LO_MAX_HELD) {
        lo_report_begin();
        if (cs->saying) {
            lo_puts("\n[lockorder] MORE THAN ");
            lo_putu((uint64_t)LO_MAX_HELD);
            lo_puts(" LOCKS HELD on cpu ");
            lo_putu((uint64_t)smp_cpu_id());
            lo_puts(" at ");
            lo_put_site(file, line);
            lo_puts(": ");
            lo_put_class((int)lk->lo_class);
            lo_puts(" is not watched\n");
        }
        if (lo_report_mode()) {
            lo_report_end();
        } else {
            lo_halt("held lock stack overflow");
        }
        return;
    }
    cs->held[cs->held_count].lk = lk;
    cs->held[cs->held_count].cls = (int)lk->lo_class;
    cs->held[cs->held_count].file = file;
    cs->held[cs->held_count].line = line;
    cs->held_count++;
}

static void lo_before_release(struct spinlock *lk, const char *file, int line) {
    struct lo_cpu_state *cs = lo_cs();
    int found = -1;
    for (int i = cs->held_count - 1; i >= 0; i--) {
        if (cs->held[i].lk == lk) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        /* a lock given that this CPU never took, or gave already */
        lo_report_begin();
        if (cs->saying) {
            lo_puts("\n[lockorder] UNLOCK OF A LOCK NOT HELD on cpu ");
            lo_putu((uint64_t)smp_cpu_id());
            lo_puts(": ");
            lo_put_class((int)lk->lo_class);
            lo_puts(" at ");
            lo_put_site(file, line);
            lo_puts("\n");
        }
        if (lo_report_mode()) {
            lo_report_end();
        } else {
            lo_halt("unlock of lock not held by cpu");
        }
    } else {
        for (int i = found; i + 1 < cs->held_count; i++) {
            cs->held[i] = cs->held[i + 1];
        }
        cs->held_count--;
    }

    int cls = (int)lk->lo_class;
    uint64_t held_ns = timer_mono_ns() - lk->lo_acq_ns;
    if (cls > 0 && cls < LO_MAX_CLASSES) {
        struct lo_stat *st = &lo_stats[smp_cpu_id()][cls];
        st->acq_count++;
        if (held_ns > st->max_hold_ns) {
            st->max_hold_ns = held_ns;
            st->max_file = lk->lo_acq_file;
            st->max_line = lk->lo_acq_line;
        }
    }
    lk->owner_cpu = -1;
}

/* --- What the macros of spinlock.h come to --- */

void lo_spin_init(struct spinlock *lk, const char *name, const char *file, int line) {
    lk->locked = 0U;
    lk->owner_cpu = -1;
    lk->lo_class = 0;
    lk->lo_acq_file = NULL;
    lk->lo_acq_line = 0;
    lk->lo_acq_ns = 0ULL;

    uint64_t daif = irq_save();
    lo_lock(&lo_meta_lk);
    /* the class is where the lock is initialised: all the locks a line
     * initialises are one class, whatever their addresses */
    int cid = 0;
    for (int i = 1; i <= lo_num_classes; i++) {
        if (lo_classes[i].static_addr == 0 && lo_classes[i].init_line == line &&
            strcmp(lo_classes[i].init_file, file) == 0) {
            cid = i;
            break;
        }
    }
    if (cid == 0 && lo_num_classes < LO_MAX_CLASSES - 1) {
        cid = ++lo_num_classes;
        lo_classes[cid].name = lo_clean_name(name);
        lo_classes[cid].init_file = file;
        lo_classes[cid].init_line = line;
        lo_classes[cid].static_addr = 0;
    }
    if (cid > 0) {
        lk->lo_class = (int16_t)cid;
    }
    lo_unlock(&lo_meta_lk);
    irq_restore(daif);
}

uint64_t lo_spin_lock_irqsave(struct spinlock *lk, const char *name,
                              const char *file, int line) {
    uint64_t daif = irq_save();
    lo_before_acquire(lk, name, file, line);
    lo_hw_acquire(lk, file, line);
    lo_after_acquire(lk, file, line);
    return daif;
}

void lo_spin_unlock_irqrestore(struct spinlock *lk, uint64_t daif,
                               const char *file, int line) {
    lo_before_release(lk, file, line);
    lo_unlock(&lk->locked);
    irq_restore(daif);
}

void lo_spin_lock(struct spinlock *lk, const char *name, const char *file, int line) {
    spin_push_off();
    lo_before_acquire(lk, name, file, line);
    lo_hw_acquire(lk, file, line);
    lo_after_acquire(lk, file, line);
}

void lo_spin_unlock(struct spinlock *lk, const char *file, int line) {
    lo_before_release(lk, file, line);
    lo_unlock(&lk->locked);
    spin_pop_off();
}

void lo_spin_lock_raw(struct spinlock *lk, const char *name, const char *file, int line) {
    lo_before_acquire(lk, name, file, line);
    lo_hw_acquire(lk, file, line);
    lo_after_acquire(lk, file, line);
}

void lo_spin_unlock_raw(struct spinlock *lk, const char *file, int line) {
    lo_before_release(lk, file, line);
    lo_unlock(&lk->locked);
}

/* --- Locks that sleep --- */

/* Every lock that sleeps the kernel has, each a class of its own: the order
 * of two of them is asked of all of them, for a thread holds them, and what
 * a thread holds is not kept with the CPU. */
#define LO_MAX_SLEEPLOCKS 16
static struct sleeplock *lo_sleeplocks[LO_MAX_SLEEPLOCKS];
static int               lo_num_sleeplocks;

static bool lo_sleep_held_by(const struct sleeplock *sl, struct proc *me, uint32_t cpu) {
    if (!sl->locked) {
        return false;
    }
    if (me) {
        return sl->owner == me;
    }
    return sl->owner == NULL && sl->owner_cpu == (int)cpu;
}

/* The class of SL, made where it is initialised: one lock, one class */
static int lo_sleep_class(struct sleeplock *sl, const char *name,
                          const char *file, int line) {
    if (sl->lo_class > 0) {
        return (int)sl->lo_class;
    }
    uint64_t daif = irq_save();
    lo_lock(&lo_meta_lk);
    int cid = 0;
    uintptr_t addr = (uintptr_t)sl;
    for (int i = 1; i <= lo_num_classes; i++) {
        if (lo_classes[i].static_addr == addr) {
            cid = i;
            break;
        }
    }
    if (cid == 0 && lo_num_classes < LO_MAX_CLASSES - 1) {
        cid = ++lo_num_classes;
        lo_classes[cid].name = lo_clean_name(name);
        lo_classes[cid].init_file = file;
        lo_classes[cid].init_line = line;
        lo_classes[cid].static_addr = addr;
    }
    if (cid > 0) {
        sl->lo_class = (int16_t)cid;
        bool known = false;
        for (int i = 0; i < lo_num_sleeplocks; i++) {
            known = known || lo_sleeplocks[i] == sl;
        }
        if (!known && lo_num_sleeplocks < LO_MAX_SLEEPLOCKS) {
            lo_sleeplocks[lo_num_sleeplocks++] = sl;
        }
    }
    lo_unlock(&lo_meta_lk);
    irq_restore(daif);
    return cid;
}

void lo_acquire_sleep(struct sleeplock *sl, const char *name,
                      const char *file, int line) {
    struct lo_cpu_state *cs = lo_cs();
    struct cpu *c = smp_cpu();
    struct proc *me = proc_current();

    /* It may give up the CPU: nothing that a CPU holds may be held, for what
     * it holds would be held through the switch. */
    bool held = cs->held_count != 0 || c->noff != 0;
    if (held) {
        lo_report_begin();
        if (cs->saying) {
            lo_puts("\n[lockorder] A LOCK THAT SLEEPS TAKEN WHERE IT MAY NOT at ");
            lo_put_site(file, line);
            lo_puts(" on cpu ");
            lo_putu((uint64_t)c->id);
            lo_puts(": a spinlock is held, and what it holds would be held through a switch:\n");
            for (int i = 0; i < cs->held_count; i++) {
                lo_puts("  held[");
                lo_putu((uint64_t)i);
                lo_puts("]: ");
                lo_put_class(cs->held[i].cls);
                lo_puts(" [");
                lo_put_site(cs->held[i].file, cs->held[i].line);
                lo_puts("]\n");
            }
        }
        if (lo_report_mode()) {
            lo_report_end();
        } else {
            lo_halt("a lock that sleeps taken with a spinlock held");
        }
    }

    int cls = lo_sleep_class(sl, name, file, line);
    uint32_t cpu = (uint32_t)c->id;
    for (int i = 0; i < lo_num_sleeplocks; i++) {
        /* every other lock that sleeps this thread holds is taken before it */
        struct sleeplock *o = lo_sleeplocks[i];
        if (o != sl && o->lo_class > 0 && lo_sleep_held_by(o, me, cpu)) {
            lo_check_edge((int)o->lo_class, cls, o->lo_acq_file, o->lo_acq_line, file, line);
        }
    }
    if (lo_sleep_held_by(sl, me, cpu)) {
        lo_report_begin();
        if (cs->saying) {
            lo_puts("\n[lockorder] A LOCK THAT SLEEPS TAKEN AGAIN by the one holding it, at ");
            lo_put_site(file, line);
            lo_puts(": ");
            lo_put_class(cls);
            lo_puts(", taken at ");
            lo_put_site(sl->lo_acq_file, sl->lo_acq_line);
            lo_puts("\n");
        }
        if (lo_report_mode()) {
            lo_report_end();
        } else {
            lo_halt("a lock that sleeps taken again");
        }
    }

    sleeplock_take(sl);
    sl->lo_acq_file = file;
    sl->lo_acq_line = line;
    sl->lo_acq_ns   = timer_mono_ns();
}

void lo_release_sleep(struct sleeplock *sl, const char *file, int line) {
    struct lo_cpu_state *cs = lo_cs();
    struct proc *me = proc_current();
    if (!lo_sleep_held_by(sl, me, (uint32_t)smp_cpu_id())) {
        lo_report_begin();
        if (cs->saying) {
            lo_puts("\n[lockorder] A LOCK THAT SLEEPS GIVEN BY ONE NOT HOLDING IT at ");
            lo_put_site(file, line);
            lo_puts(" on cpu ");
            lo_putu((uint64_t)smp_cpu_id());
            lo_puts(": ");
            lo_put_class((int)sl->lo_class);
            lo_puts("\n");
        }
        if (lo_report_mode()) {
            lo_report_end();
        } else {
            lo_halt("a lock that sleeps given by one not holding it");
        }
        return;
    }

    int cls = (int)sl->lo_class;
    uint64_t held_ns = timer_mono_ns() - sl->lo_acq_ns;
    if (cls > 0 && cls < LO_MAX_CLASSES) {
        struct lo_stat *st = &lo_stats[smp_cpu_id()][cls];
        st->acq_count++;
        if (held_ns > st->max_hold_ns) {
            st->max_hold_ns = held_ns;
            st->max_file    = sl->lo_acq_file;
            st->max_line    = sl->lo_acq_line;
        }
    }
    sleeplock_give(sl);
}

/* --- Context switches --- */

/* At every swtch of the kernel, just before it.  A thread that switches
 * out holds proc_lock and nothing else, and the scheduler gives it back to
 * the one it switches in, which lets it go: proc_lock crosses the switch.
 * No other lock does, and the interrupt count on the CPU is proc_lock's
 * own, one: a sleeper that hands another lock over raw keeps the count of
 * that lock on the CPU, and the scheduler, letting one count go for
 * proc_lock, leaves it there for good. */
void lo_check_swtch(struct spinlock *allowed, const char *file, int line) {
    struct cpu *c = smp_cpu();
    struct lo_cpu_state *cs = &lo_cpus[c->id];
    if (cs->held_count == 1 && cs->held[0].lk == allowed && c->noff == 1) {
        return;
    }

    lo_report_begin();
    if (cs->saying) {
        lo_puts("\n[lockorder] CONTEXT SWITCH at ");
        lo_put_site(file, line);
        lo_puts(" on cpu ");
        lo_putu((uint64_t)c->id);
        lo_puts(": held=");
        lo_putu((uint64_t)cs->held_count);
        lo_puts(" (it is ");
        lo_put_class((int)allowed->lo_class);
        lo_puts(" alone that may be), interrupts held for ");
        lo_putu((uint64_t)(c->noff > 0 ? c->noff : 0));
        lo_puts(" locks\n");
        for (int i = 0; i < cs->held_count; i++) {
            lo_puts("  held[");
            lo_putu((uint64_t)i);
            lo_puts("]: ");
            lo_put_class(cs->held[i].cls);
            lo_puts(" [");
            lo_put_site(cs->held[i].file, cs->held[i].line);
            lo_puts("]\n");
        }
    }
    if (lo_report_mode()) {
        lo_report_end();
    } else {
        lo_halt("context switch with another lock held");
    }
}

/* --- What the kernel says of it --- */

void lo_announce(void) {
    lo_report_begin();
    if (lo_cs()->saying) {
        lo_puts("[lockorder] witness build: every lock is watched, and ");
        if (lo_report_mode()) {
            lo_puts("an inversion is reported while the kernel goes on (lockorder=report)\n");
        } else {
            lo_puts("the first inversion halts it (lockorder=report to survey)\n");
        }
    }
    lo_report_end();
}

/* The longest each lock was held, the longest first: for a lock held a
 * long time is one a CPU is kept from, and an interrupt with it. */
void lo_dump_hold_times(void) {
    static struct lo_stat agg[LO_MAX_CLASSES];
    static int order[LO_MAX_CLASSES];
    int count = 0;

    int ncls = lo_num_classes;
    if (ncls >= LO_MAX_CLASSES) {
        ncls = LO_MAX_CLASSES - 1;
    }
    for (int c = 1; c <= ncls; c++) {
        agg[c].acq_count = 0;
        agg[c].max_hold_ns = 0;
        agg[c].max_file = NULL;
        agg[c].max_line = 0;
        for (uint32_t cpu = 0; cpu < MAX_CPUS; cpu++) {
            const struct lo_stat *st = &lo_stats[cpu][c];
            agg[c].acq_count += st->acq_count;
            if (st->max_hold_ns > agg[c].max_hold_ns) {
                agg[c].max_hold_ns = st->max_hold_ns;
                agg[c].max_file = st->max_file;
                agg[c].max_line = st->max_line;
            }
        }
        if (agg[c].acq_count > 0ULL) {
            order[count] = c;
            /* the longest first, as they come */
            int j = count;
            while (j > 0 && agg[order[j - 1]].max_hold_ns < agg[c].max_hold_ns) {
                order[j] = order[j - 1];
                j--;
            }
            order[j] = c;
            count++;
        }
    }

    lo_report_begin();
    if (lo_cs()->saying) {
        lo_puts("[lockorder] summary: ");
        lo_putu((uint64_t)ncls);
        lo_puts(" classes, ");
        lo_putu(lo_total_edges);
        lo_puts(" edges, ");
        lo_putu(lo_inversions);
        lo_puts(" inversions (");
        lo_puts(lo_report_mode() ? "lockorder=report" : "the first would halt");
        lo_puts("); the longest each lock was held:\n");
        for (int i = 0; i < count; i++) {
            int c = order[i];
            lo_puts("  ");
            lo_put_class(c);
            lo_puts(": ");
            lo_putu(agg[c].max_hold_ns / 1000ULL);
            lo_puts(" us, ");
            lo_putu(agg[c].acq_count);
            lo_puts(" times, the longest at ");
            if (agg[c].max_file) {
                lo_put_site(agg[c].max_file, agg[c].max_line);
            } else {
                lo_putc('?');
            }
            lo_putc('\n');
        }
    }
    lo_report_end();
}

#endif /* LOCK_ORDER */
