#include "timer.h"
#include "arch.h"
#include "board.h"
#include "gic.h"
#include "proc.h"
#include "smp.h"
#include "uart.h"

static uint64_t tick_interval;
static volatile uint64_t g_ticks;

static inline uint64_t read_cntfrq(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static inline void write_cntp_tval(uint64_t v) {
    __asm__ volatile("msr cntp_tval_el0, %0" :: "r"(v));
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
    g_ticks = 0;

    timer_init_cpu();
}

void timer_handle_irq(void) {
    struct cpu *c = smp_cpu();
    c->ticks++;
    if (c->id == 0) {
        g_ticks++;
        uart_poll_rx();
    }
    write_cntp_tval(tick_interval);
    proc_tick();
}

uint64_t timer_ticks(void) {
    return g_ticks;
}

uint64_t timer_uptime_ms(void) {
    return (g_ticks * 1000UL) / TIMER_HZ;
}
