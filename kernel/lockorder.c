#define LOCKORDER_IMPL
#include "spinlock.h"
#include "arch.h"
#include "board.h"
#include "kstring.h"
#include "smp.h"
#include "timer.h"
#include "uart.h"

#ifdef LOCK_ORDER

#define LO_MAX_CLASSES        64
#define LO_MAX_HELD           16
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
};

struct lo_stat {
    uint64_t    acq_count;
    uint64_t    max_hold_ns;
    const char *max_file;
    int         max_line;
};

static volatile uint32_t   lo_meta_lk;
static volatile uint32_t   lo_print_lk;
static struct lo_class     lo_classes[LO_MAX_CLASSES];
static int                 lo_num_classes;
static struct lo_edge      lo_edges[LO_MAX_CLASSES][LO_MAX_CLASSES];
static uint64_t            lo_reach[LO_MAX_CLASSES];
static uint64_t            lo_total_edges;
static uint64_t            lo_inversions;
static struct lo_cpu_state lo_cpus[MAX_CPUS];
static struct lo_stat      lo_stats[MAX_CPUS][LO_MAX_CLASSES];

/* --- Lockless UART output (safe even while holding uart_tx_lock) --- */

static void lo_puts(const char *s) {
    if (!s) {
        s = "(null)";
    }
    uart_puts_raw(s);
}

static void lo_putc(char c) {
    uart_putc_raw(c);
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

/* Raw spinlock primitives for witness internals (never call hooked spin_*) */

static inline uint32_t raw_trylock(volatile uint32_t *locked) {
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
    return st; /* 0 = acquired, nonzero = contended */
}

static inline void raw_lock(volatile uint32_t *locked) {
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

static inline void raw_unlock(volatile uint32_t *locked) {
    __asm__ volatile(
        "stlr wzr, [%0]\n\t"
        "sev\n\t"
        :: "r"(locked)
        : "memory"
    );
}

static bool lo_print_acquire(void) {
    for (uint32_t i = 0; i < 2000000U; i++) {
        if (raw_trylock(&lo_print_lk) == 0U) {
            return true;
        }
    }
    return false;
}

static void lo_print_release(bool held) {
    uart_flush();
    if (held) {
        raw_unlock(&lo_print_lk);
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

static const char *lo_clean_name(const char *name) {
    if (!name) {
        return "?";
    }
    while (*name == ' ' || *name == '&') {
        name++;
    }
    return *name ? name : "?";
}

static void lo_halt(const char *reason) {
    irq_disable();
    lo_puts("\n[KERNEL PANIC] lockorder: ");
    lo_puts(reason);
    lo_puts("\nSystem halted.\n");
    uart_flush();
    for (;;) {
        cpu_wfi();
    }
}

/* --- Class registration --- */

static int lo_register_class(struct spinlock *lk, const char *name,
                             const char *file, int line, bool from_init) {
    if (!from_init && lk->lo_class > 0) {
        return (int)lk->lo_class;
    }

    uint64_t daif = irq_save();
    raw_lock(&lo_meta_lk);

    int cid = 0;
    const char *cname = lo_clean_name(name);

    if (from_init) {
        for (int i = 1; i <= lo_num_classes; i++) {
            if (lo_classes[i].static_addr == 0 &&
                lo_classes[i].init_line == line &&
                lo_classes[i].init_file && file &&
                strcmp(lo_classes[i].init_file, file) == 0) {
                cid = i;
                break;
            }
        }
        if (cid == 0 && lo_num_classes < LO_MAX_CLASSES - 1) {
            cid = ++lo_num_classes;
            lo_classes[cid].name = cname;
            lo_classes[cid].init_file = file;
            lo_classes[cid].init_line = line;
            lo_classes[cid].static_addr = 0;
        }
        lk->lo_class = (int16_t)cid;
        lk->lo_name = cid > 0 ? lo_classes[cid].name : cname;
        lk->lo_init_file = file;
        lk->lo_init_line = line;
    } else {
        if (lk->lo_class > 0) {
            cid = (int)lk->lo_class;
        } else {
            uintptr_t addr = (uintptr_t)lk;
            for (int i = 1; i <= lo_num_classes; i++) {
                if (lo_classes[i].static_addr == addr) {
                    cid = i;
                    break;
                }
            }
            if (cid == 0 && lo_num_classes < LO_MAX_CLASSES - 1) {
                cid = ++lo_num_classes;
                lo_classes[cid].name = cname;
                lo_classes[cid].init_file = file;
                lo_classes[cid].init_line = line;
                lo_classes[cid].static_addr = addr;
            }
            lk->lo_class = (int16_t)cid;
            lk->lo_name = cid > 0 ? lo_classes[cid].name : cname;
            lk->lo_init_file = file;
            lk->lo_init_line = line;
        }
    }

    raw_unlock(&lo_meta_lk);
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

/* --- Directed lock-order graph & cycle witness --- */

struct lo_hop {
    int         u;
    int         v;
    const char *outer_file;
    int         outer_line;
    const char *inner_file;
    int         inner_line;
};

static int lo_find_path_locked(int src, int dst, struct lo_hop *hops, int max_hops) {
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
    int cur = dst;
    while (cur != src && n < LO_MAX_CLASSES) {
        nodes[n++] = cur;
        cur = parent[cur];
    }
    if (n < LO_MAX_CLASSES) {
        nodes[n++] = src;
    }

    int nhops = 0;
    for (int i = n - 1; i > 0 && nhops < max_hops; i--) {
        int u = nodes[i];
        int v = nodes[i - 1];
        hops[nhops].u = u;
        hops[nhops].v = v;
        hops[nhops].outer_file = lo_edges[u][v].outer_file;
        hops[nhops].outer_line = lo_edges[u][v].outer_line;
        hops[nhops].inner_file = lo_edges[u][v].inner_file;
        hops[nhops].inner_line = lo_edges[u][v].inner_line;
        nhops++;
    }
    return nhops;
}

static void lo_check_edge(int a, int b, uint32_t cpu_id,
                          const char *outer_file, int outer_line,
                          const char *inner_file, int inner_line) {
    if (a <= 0 || b <= 0 || a == b || a >= LO_MAX_CLASSES || b >= LO_MAX_CLASSES) {
        return;
    }
    /* Fast lockless check: once an edge is in the DAG it never leaves. */
    if (lo_edges[a][b].seen) {
        return;
    }

    uint64_t daif = irq_save();
    raw_lock(&lo_meta_lk);

    if (lo_edges[a][b].seen) {
        raw_unlock(&lo_meta_lk);
        irq_restore(daif);
        return;
    }

    if ((lo_reach[b] & (1ULL << (unsigned)a)) != 0ULL) {
        if (lo_edges[a][b].reported) {
            raw_unlock(&lo_meta_lk);
            irq_restore(daif);
            return;
        }
        lo_edges[a][b].reported = 1U;
        lo_inversions++;
        uint64_t inv_no = lo_inversions;
        struct lo_hop hops[LO_MAX_CLASSES];
        int nhops = lo_find_path_locked(b, a, hops, LO_MAX_CLASSES);
        raw_unlock(&lo_meta_lk);

        bool pheld = lo_print_acquire();
        lo_puts("\n[lockorder] INVERSION #");
        lo_putu(inv_no);
        lo_puts(" on cpu ");
        lo_putu((uint64_t)cpu_id);
        lo_puts(":\n  new order:      ");
        lo_put_class(a);
        lo_puts(" [");
        lo_put_site(outer_file, outer_line);
        lo_puts("]\n               -> ");
        lo_put_class(b);
        lo_puts(" [");
        lo_put_site(inner_file, inner_line);
        lo_puts("]\n  previous order:\n");
        for (int i = 0; i < nhops; i++) {
            lo_puts("    ");
            lo_put_class(hops[i].u);
            lo_puts(" [");
            lo_put_site(hops[i].outer_file, hops[i].outer_line);
            lo_puts("] -> ");
            lo_put_class(hops[i].v);
            lo_puts(" [");
            lo_put_site(hops[i].inner_file, hops[i].inner_line);
            lo_puts("]\n");
        }
        lo_print_release(pheld);

        if (!lo_report_mode()) {
            lo_halt("lock order inversion");
        }
        irq_restore(daif);
        return;
    }

    /* Record edge a -> b and maintain transitive closure reach[]. */
    lo_edges[a][b].outer_file = outer_file;
    lo_edges[a][b].outer_line = outer_line;
    lo_edges[a][b].inner_file = inner_file;
    lo_edges[a][b].inner_line = inner_line;

    uint64_t dst = lo_reach[b] | (1ULL << (unsigned)b);
    lo_reach[a] |= dst;
    for (int u = 1; u <= lo_num_classes; u++) {
        if ((lo_reach[u] & (1ULL << (unsigned)a)) != 0ULL) {
            lo_reach[u] |= dst;
        }
    }
    __asm__ volatile("dmb ish" ::: "memory");
    lo_edges[a][b].seen = 1U;
    lo_total_edges++;

    raw_unlock(&lo_meta_lk);
    irq_restore(daif);
}

/* --- Live wait-for deadlock cycle detector --- */

static void lo_check_live_deadlock(uint32_t me, struct spinlock *lk,
                                   const char *file, int line) {
    uint32_t chain_cpu[MAX_CPUS];
    struct spinlock *chain_lk[MAX_CPUS];
    uint32_t visited = 1U << me;
    int len = 0;

    chain_cpu[len] = me;
    chain_lk[len] = lk;
    len++;

    struct spinlock *cur_lk = lk;
    for (uint32_t step = 0; step < MAX_CPUS; step++) {
        int owner = *(volatile int *)&cur_lk->owner_cpu;
        if (owner < 0 || (uint32_t)owner >= MAX_CPUS) {
            return;
        }
        if ((uint32_t)owner == me) {
            /* Live wait-for cycle back to me! */
            bool pheld = lo_print_acquire();
            lo_puts("\n[lockorder] LIVE DEADLOCK CYCLE detected on cpu ");
            lo_putu((uint64_t)me);
            lo_puts(":\n");
            for (int i = 0; i < len; i++) {
                uint32_t cid = chain_cpu[i];
                struct spinlock *wlk = chain_lk[i];
                const char *wf = (cid == me) ? file : lo_cpus[cid].wait_file;
                int wl = (cid == me) ? line : lo_cpus[cid].wait_line;
                lo_puts("  cpu ");
                lo_putu((uint64_t)cid);
                lo_puts(" waits for ");
                lo_put_class((int)wlk->lo_class);
                lo_puts(" [");
                lo_put_site(wf, wl);
                lo_puts("], held by cpu ");
                lo_putu((uint64_t)(wlk->owner_cpu >= 0 ? wlk->owner_cpu : 0));
                lo_puts(" [");
                lo_put_site(wlk->lo_acq_file, wlk->lo_acq_line);
                lo_puts("]\n");
            }
            lo_print_release(pheld);
            lo_halt("live deadlock cycle");
        }
        if ((visited & (1U << (unsigned)owner)) != 0U) {
            return;
        }
        visited |= (1U << (unsigned)owner);
        struct spinlock *next_lk = lo_cpus[owner].waiting_for;
        if (!next_lk) {
            return;
        }
        if (len < (int)MAX_CPUS) {
            chain_cpu[len] = (uint32_t)owner;
            chain_lk[len] = next_lk;
            len++;
        }
        cur_lk = next_lk;
    }
}

static void lo_hw_acquire(struct spinlock *lk, uint32_t me,
                          const char *file, int line) {
    if (raw_trylock(&lk->locked) == 0U) {
        return;
    }

    struct lo_cpu_state *cs = &lo_cpus[me];
    cs->wait_file = file;
    cs->wait_line = line;
    __asm__ volatile("dmb ish" ::: "memory");
    cs->waiting_for = lk;
    __asm__ volatile("dmb ish" ::: "memory");

    uint32_t spins = 0;
    for (;;) {
        if (*(volatile uint32_t *)&lk->locked == 0U && raw_trylock(&lk->locked) == 0U) {
            break;
        }
        spins++;
        if ((spins & (LO_DEADLOCK_INTERVAL - 1U)) == 0U) {
            lo_check_live_deadlock(me, lk, file, line);
        }
        __asm__ volatile("yield" ::: "memory");
    }

    cs->waiting_for = NULL;
    __asm__ volatile("dmb ish" ::: "memory");
}

/* --- Common pre-acquire / post-acquire / pre-release hooks --- */

static void lo_before_acquire(struct spinlock *lk, const char *name,
                              const char *file, int line, uint32_t me) {
    int cls = lo_register_class(lk, name, file, line, false);
    struct lo_cpu_state *cs = &lo_cpus[me];

    /* 1. Self-recursion check: same lock already held on this CPU. */
    for (int i = 0; i < cs->held_count; i++) {
        if (cs->held[i].lk == lk) {
            bool pheld = lo_print_acquire();
            lo_puts("\n[lockorder] RECURSIVE LOCK on cpu ");
            lo_putu((uint64_t)me);
            lo_puts(": ");
            lo_put_class(cls);
            lo_puts("\n  first acquired at ");
            lo_put_site(cs->held[i].file, cs->held[i].line);
            lo_puts("\n  re-acquired   at ");
            lo_put_site(file, line);
            lo_puts("\n");
            lo_print_release(pheld);
            lo_halt("recursive spinlock acquire");
        }
    }

    /* 2. Order check against every currently held lock on this CPU. */
    for (int i = 0; i < cs->held_count; i++) {
        lo_check_edge(cs->held[i].cls, cls, me,
                      cs->held[i].file, cs->held[i].line, file, line);
    }
}

static void lo_after_acquire(struct spinlock *lk, const char *file, int line, uint32_t me) {
    lk->owner_cpu = (int)me;
    lk->lo_acq_file = file;
    lk->lo_acq_line = line;
    lk->lo_acq_ns = timer_mono_ns();

    struct lo_cpu_state *cs = &lo_cpus[me];
    if (cs->held_count < LO_MAX_HELD) {
        cs->held[cs->held_count].lk = lk;
        cs->held[cs->held_count].cls = (int)lk->lo_class;
        cs->held[cs->held_count].file = file;
        cs->held[cs->held_count].line = line;
        cs->held_count++;
    } else {
        bool pheld = lo_print_acquire();
        lo_puts("\n[lockorder] HELD STACK OVERFLOW on cpu ");
        lo_putu((uint64_t)me);
        lo_puts(" at ");
        lo_put_site(file, line);
        lo_puts("\n");
        lo_print_release(pheld);
        if (!lo_report_mode()) {
            lo_halt("held lock stack overflow");
        }
    }
}

static void lo_before_release(struct spinlock *lk, const char *file, int line, uint32_t me) {
    uint64_t now = timer_mono_ns();
    uint64_t held_ns = (now >= lk->lo_acq_ns) ? (now - lk->lo_acq_ns) : 0ULL;
    int cls = (int)lk->lo_class;

    if (cls > 0 && cls < LO_MAX_CLASSES) {
        struct lo_stat *st = &lo_stats[me][cls];
        st->acq_count++;
        if (held_ns > st->max_hold_ns) {
            st->max_hold_ns = held_ns;
            st->max_file = lk->lo_acq_file;
            st->max_line = lk->lo_acq_line;
        }
    }

    struct lo_cpu_state *cs = &lo_cpus[me];
    int found = -1;
    for (int i = cs->held_count - 1; i >= 0; i--) {
        if (cs->held[i].lk == lk) {
            found = i;
            break;
        }
    }
    if (found >= 0) {
        for (int i = found; i + 1 < cs->held_count; i++) {
            cs->held[i] = cs->held[i + 1];
        }
        cs->held_count--;
    } else {
        bool pheld = lo_print_acquire();
        lo_puts("\n[lockorder] UNLOCK NOT HELD on cpu ");
        lo_putu((uint64_t)me);
        lo_puts(": ");
        lo_put_class(cls);
        lo_puts(" at ");
        lo_put_site(file, line);
        lo_puts("\n");
        lo_print_release(pheld);
        if (!lo_report_mode()) {
            lo_halt("unlock of lock not held by cpu");
        }
    }

    lk->owner_cpu = -1;
}

/* --- Public hooked spinlock API --- */

void lo_spin_init(struct spinlock *lk, const char *name, const char *file, int line) {
    lk->locked = 0U;
    lk->owner_cpu = -1;
    lk->lo_class = 0;
    lk->lo_name = NULL;
    lk->lo_init_file = NULL;
    lk->lo_init_line = 0;
    lk->lo_acq_file = NULL;
    lk->lo_acq_line = 0;
    lk->lo_acq_ns = 0ULL;
    lo_register_class(lk, name, file, line, true);
}

uint64_t lo_spin_lock_irqsave(struct spinlock *lk, const char *name,
                              const char *file, int line) {
    uint64_t daif = irq_save();
    uint32_t me = smp_cpu_id();
    lo_before_acquire(lk, name, file, line, me);
    lo_hw_acquire(lk, me, file, line);
    lo_after_acquire(lk, file, line, me);
    return daif;
}

void lo_spin_unlock_irqrestore(struct spinlock *lk, uint64_t daif,
                               const char *file, int line) {
    uint32_t me = smp_cpu_id();
    lo_before_release(lk, file, line, me);
    raw_unlock(&lk->locked);
    irq_restore(daif);
}

void lo_spin_lock(struct spinlock *lk, const char *name, const char *file, int line) {
    spin_push_off();
    uint32_t me = smp_cpu_id();
    lo_before_acquire(lk, name, file, line, me);
    lo_hw_acquire(lk, me, file, line);
    lo_after_acquire(lk, file, line, me);
}

void lo_spin_unlock(struct spinlock *lk, const char *file, int line) {
    uint32_t me = smp_cpu_id();
    lo_before_release(lk, file, line, me);
    raw_unlock(&lk->locked);
    spin_pop_off();
}

void lo_spin_lock_raw(struct spinlock *lk, const char *name, const char *file, int line) {
    uint32_t me = smp_cpu_id();
    lo_before_acquire(lk, name, file, line, me);
    lo_hw_acquire(lk, me, file, line);
    lo_after_acquire(lk, file, line, me);
}

void lo_spin_unlock_raw(struct spinlock *lk, const char *file, int line) {
    uint32_t me = smp_cpu_id();
    lo_before_release(lk, file, line, me);
    raw_unlock(&lk->locked);
}

/* --- Context-switch lock check --- */

void lo_check_swtch(struct spinlock *allowed, const char *file, int line) {
    struct cpu *c = smp_cpu();
    uint32_t me = c->id;
    struct lo_cpu_state *cs = &lo_cpus[me];
    /* proc_lock alone, and the one interrupt count of it: a sleeper that
     * hands another lock over raw keeps that lock's count on the CPU */
    if (cs->held_count == 1 && cs->held[0].lk == allowed && c->noff == 1) {
        return;
    }

    bool pheld = lo_print_acquire();
    lo_puts("\n[lockorder] BAD CONTEXT SWITCH on cpu ");
    lo_putu((uint64_t)me);
    lo_puts(" at ");
    lo_put_site(file, line);
    lo_puts(" (held=");
    lo_putu((uint64_t)cs->held_count);
    lo_puts(", interrupts held for ");
    lo_putu((uint64_t)(c->noff > 0 ? c->noff : 0));
    lo_puts(" locks, expected held=1 and 1 with only ");
    lo_put_class((int)allowed->lo_class);
    lo_puts("):\n");
    for (int i = 0; i < cs->held_count; i++) {
        lo_puts("  held[");
        lo_putu((uint64_t)i);
        lo_puts("]: ");
        lo_put_class(cs->held[i].cls);
        lo_puts(" [");
        lo_put_site(cs->held[i].file, cs->held[i].line);
        lo_puts("]\n");
    }
    lo_print_release(pheld);

    if (!lo_report_mode()) {
        lo_halt("context switch with disallowed lock held");
    }
}

/* --- Hold-time summary at poweroff --- */

void lo_dump_hold_times(void) {
    struct lo_stat agg[LO_MAX_CLASSES];
    int order[LO_MAX_CLASSES];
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
            agg[c].acq_count += lo_stats[cpu][c].acq_count;
            if (lo_stats[cpu][c].max_hold_ns > agg[c].max_hold_ns) {
                agg[c].max_hold_ns = lo_stats[cpu][c].max_hold_ns;
                agg[c].max_file = lo_stats[cpu][c].max_file;
                agg[c].max_line = lo_stats[cpu][c].max_line;
            }
        }
        if (agg[c].acq_count > 0ULL) {
            order[count++] = c;
        }
    }

    /* Sort descending by max_hold_ns */
    for (int i = 1; i < count; i++) {
        int key = order[i];
        int j = i - 1;
        while (j >= 0 && agg[order[j]].max_hold_ns < agg[key].max_hold_ns) {
            order[j + 1] = order[j];
            j--;
        }
        order[j + 1] = key;
    }

    bool pheld = lo_print_acquire();
    lo_puts("[lockorder] summary: ");
    lo_putu((uint64_t)ncls);
    lo_puts(" classes, ");
    lo_putu(lo_total_edges);
    lo_puts(" edges, ");
    lo_putu(lo_inversions);
    lo_puts(" inversions (mode=");
    lo_puts(lo_report_mode() ? "report" : "halt");
    lo_puts(")\n");
    lo_puts("[lockorder] max hold times:\n");
    for (int i = 0; i < count; i++) {
        int c = order[i];
        lo_puts("  ");
        lo_put_class(c);
        lo_puts(" max=");
        lo_putu(agg[c].max_hold_ns / 1000ULL);
        lo_puts(" us acqs=");
        lo_putu(agg[c].acq_count);
        if (agg[c].max_file) {
            lo_puts(" at ");
            lo_put_site(agg[c].max_file, agg[c].max_line);
        }
        lo_putc('\n');
    }
    lo_print_release(pheld);
}

#endif /* LOCK_ORDER */
