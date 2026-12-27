#include "timer.h"
#include "arch.h"
#include "board.h"
#include "gic.h"
#include "input.h"
#include "net.h"
#include "proc.h"
#include "rtc.h"
#include "kprintf.h"
#include "kstring.h"
#include "smp.h"
#include "spinlock.h"
#include "uart.h"

static uint64_t tick_interval;
/* The counter where the ticks count from.  The ticks are read off the
 * counter and not counted in the timer interrupt of CPU 0: that CPU may have
 * its interrupts off for as long as a disk operation holds a lock, and every
 * timeout of the machine was late by as long. */
static uint64_t g_cntpct0;
/* the monotonic counter where it stood when the timer started: the wall
 * clock's zero, see timer_walltime_ns */
static uint64_t g_mono0;

#ifndef BUILD_EPOCH
#define BUILD_EPOCH 1700000000UL
#endif

/* Where the wall clock counts from, in nanoseconds at the moment the timer
 * started (g_mono0, above): one word, which every CPU reads whole.  Three
 * things say where, the first that can: the seconds the loader names on the
 * command line, epoch=<seconds>, a word of its own, since the loader knows
 * the time of the day and make run and the window of a Mac give it; the
 * clock of the machine, where it has one (kernel/drivers/rtc.c); and the
 * build's epoch.  An image has no time of its own in it, so that two builds
 * of one tree are the same file.  The build by Malix's own compiler sets no
 * epoch: booted without a clock and without one on the command line, its
 * clock counts from 1970.  From then on the time can be set from inside
 * (timer_set_walltime_ns), and where the machine has a clock it is written
 * to it, so that the next boot finds it. */
static uint64_t wall_epoch = BUILD_EPOCH;
static uint64_t wall_base_ns = (uint64_t)BUILD_EPOCH * 1000000000UL;
static bool     epoch_from_cmdline;

/* What the wall clock may be set to: from the first second of 2000, since
 * a clock before it was never told, to the last second a clock of a machine
 * can keep in its count of thirty-two bits */
#define WALL_LEAST_S 946684800UL
#define WALL_MOST_S  0xFFFFFFFFUL

static inline uint64_t wall_base_load(void) {
    uint64_t v;
    __asm__ volatile("ldar %0, [%1]" : "=r"(v) : "r"(&wall_base_ns) : "memory");
    return v;
}

static inline void wall_base_store(uint64_t v) {
    __asm__ volatile("stlr %0, [%1]" :: "r"(v), "r"(&wall_base_ns) : "memory");
}

static void read_epoch(void) {
    const char *s = g_board.cmdline;
    while (*s != '\0') {
        while (*s == ' ') {
            s++;
        }
        if (strncmp(s, "epoch=", 6) == 0) {
            const char *p = s + 6;
            uint64_t v = 0;
            bool any = false;
            while (*p >= '0' && *p <= '9' && v <= (~0UL - 9U) / 10U) {
                v = v * 10U + (uint64_t)(*p - '0');
                any = true;
                p++;
            }
            if (any && (*p == ' ' || *p == '\0')) {
                wall_epoch = v;
                epoch_from_cmdline = true;
            }
            return;
        }
        while (*s != ' ' && *s != '\0') {
            s++;
        }
    }
}

static inline uint64_t read_cntfrq(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static inline uint64_t read_cntpct(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static inline void write_cntp_tval(uint64_t v) {
    __asm__ volatile("msr cntp_tval_el0, %0" :: "r"(v));
}

static inline uint64_t read_cntp_cval(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntp_cval_el0" : "=r"(v));
    return v;
}

static inline void write_cntp_cval(uint64_t v) {
    __asm__ volatile("msr cntp_cval_el0, %0" :: "r"(v));
}

static inline void write_cntp_ctl(uint64_t v) {
    __asm__ volatile("msr cntp_ctl_el0, %0" :: "r"(v));
}

void timer_init_cpu(void) {
    write_cntp_tval(tick_interval);
    /* Enable EL1 physical timer, unmasked */
    write_cntp_ctl(1UL);
    gic_enable_irq(g_board.timer_irq);
}

void timer_init(void) {
    uint64_t freq = read_cntfrq();
    if (freq == 0) {
        freq = 62500000UL;
    }
    tick_interval = freq / TIMER_HZ;
    read_epoch();
    uint32_t from_rtc = 0;
    if (epoch_from_cmdline) {
        kprintf("[time] wall clock from the command line: epoch=%lu\n", (unsigned long)wall_epoch);
    } else if (rtc_read(&from_rtc)) {
        wall_epoch = from_rtc;
        kprintf("[time] wall clock from the clock of the machine: %lu\n", (unsigned long)wall_epoch);
    } else if (BUILD_EPOCH == 0) {
        kprintf("[time] wall clock from 1970: the build set no epoch, the command line names none "
                "and the machine has no clock\n");
    } else {
        kprintf("[time] wall clock from the build's epoch: %lu\n", (unsigned long)BUILD_EPOCH);
    }
    wall_base_store(wall_epoch * 1000000000UL);
    g_cntpct0 = read_cntpct();
    g_mono0 = timer_mono_ns();

    timer_init_cpu();
}

void timer_handle_irq(void) {
    struct cpu *c = smp_cpu();

    /* The next deadline counts from the one that just passed, not from now.
     * A hypervisor wakes a CPU out of wfi a few milliseconds after its timer
     * expires (seen under Virtualization.framework and under QEMU), and the
     * interrupts a CPU takes with the interrupts masked add to that.  Arming
     * one tick from "now" added every such delay to the period, and guest
     * time ran about a fifth slow: ten sleeps of one second took 12.3.  A
     * deadline that is already past means whole ticks were missed; they are
     * counted, and the next free one is aimed at. */
    uint64_t now = read_cntpct();
    uint64_t next = read_cntp_cval() + tick_interval;
    uint64_t missed = 0;
    if (next <= now) {
        missed = (now - next) / tick_interval + 1;
        next += missed * tick_interval;
    }

    c->ticks += 1 + missed;
    if (c->id == 0) {
        uart_poll_rx();
        input_tick(); /* poll-driven input devices (USB) */
        net_tick();   /* what a socket sent and has not heard of goes again */
    }
    write_cntp_cval(next);
    proc_tick();
}

uint64_t timer_ticks(void) {
    if (tick_interval == 0) {
        return 0; /* asked before the timer was set up */
    }
    return (read_cntpct() - g_cntpct0) / tick_interval;
}

uint64_t timer_uptime_ms(void) {
    return (timer_ticks() * 1000UL) / TIMER_HZ;
}

/* --- Nanosecond clocks & fast PRNG --- */

uint64_t timer_mono_ns(void) {
    uint64_t pct = read_cntpct();
    uint64_t frq = read_cntfrq();
    /* split to avoid u64 overflow: pct * 1e9 would wrap after minutes */
    return (pct / frq) * 1000000000UL + (pct % frq) * 1000000000UL / frq;
}

/* The wall clock counts the monotonic counter from where it stood when the
 * timer started (g_mono0, above).  A file's time is taken to the
 * nanosecond from it: make on Malix tells a source changed from the file
 * made from it a moment before, where a time to the second could not. */
uint64_t timer_walltime_ns(void) {
    uint64_t since = g_mono0 ? timer_mono_ns() - g_mono0 : 0;
    return wall_base_load() + since;
}

uint64_t timer_walltime_s(void) {
    return timer_walltime_ns() / 1000000000UL;
}

/* The wall clock says NS from now, nanoseconds since the epoch, and goes on
 * from there.  Where the machine has a clock it is written to it, to the
 * second, and says so again at the next boot.  A time before 2000 or after
 * the last a clock of a machine can keep is not set: false. */
bool timer_set_walltime_ns(uint64_t ns) {
    uint64_t s = ns / 1000000000UL;
    if (s < WALL_LEAST_S || s > WALL_MOST_S) {
        return false;
    }
    uint64_t since = g_mono0 ? timer_mono_ns() - g_mono0 : 0;
    wall_base_store(ns - since);
    bool kept = rtc_write((uint32_t)s);
    kprintf("[time] the clock set to %lu%s\n", (unsigned long)s, kept ? ", and to the clock of the machine" : "");
    return true;
}

static struct spinlock rand_lock = SPINLOCK_INIT;
static uint64_t rand_state;
static bool rand_seeded;

uint64_t rand64(void) {
    uint64_t daif = spin_lock_irqsave(&rand_lock);
    if (!rand_seeded) {
        rand_state = read_cntpct() ^ 0x9E3779B97F4A7C15UL;
        rand_state ^= (uint64_t)(uintptr_t)&rand_state;
        if (!rand_state) {
            rand_state = 0xD1B54A32D192ED03UL;
        }
        rand_seeded = true;
    }
    uint64_t x = rand_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    rand_state = x;
    spin_unlock_irqrestore(&rand_lock, daif);
    return x;
}

void rand_bytes(void *buf, size_t n) {
    uint8_t *d = (uint8_t *)buf;
    size_t done = 0;
    while (done < n) {
        uint64_t v = rand64();
        size_t c = (n - done < 8) ? (n - done) : 8;
        memcpy(d + done, &v, c);
        done += c;
    }
}
