#include "trap.h"
#include "arch.h"
#include "gic.h"
#include "kprintf.h"
#include "proc.h"
#include "syscall.h"
#include "timer.h"
#include "uart.h"

#define ESR_EC_SHIFT  26U
#define ESR_EC_MASK   0x3FU
#define ESR_EC_SVC64  0x15U

static void dump_trap(struct trap_frame *tf, uint64_t esr, uint64_t far) {
    uint32_t ec = (uint32_t)((esr >> ESR_EC_SHIFT) & ESR_EC_MASK);
    kprintf("  EC=0x%02x ESR=0x%016lx FAR=0x%016lx\n", ec, esr, far);
    kprintf("  ELR=0x%016lx SPSR=0x%016lx SP_EL0=0x%016lx\n",
            tf->elr_el1, tf->spsr_el1, tf->sp_el0);
    for (int i = 0; i < 30; i += 2) {
        kprintf("  x%02d=0x%016lx  x%02d=0x%016lx\n",
                i, tf->x[i], i + 1, tf->x[i + 1]);
    }
    kprintf("  x30=0x%016lx\n", tf->x[30]);
}

void trap_sync_handler(struct trap_frame *tf, uint64_t esr, uint64_t far, uint64_t from_el0) {
    uint32_t ec = (uint32_t)((esr >> ESR_EC_SHIFT) & ESR_EC_MASK);

    if (from_el0 && ec == ESR_EC_SVC64) {
        struct proc *p = proc_current();
        if (p) {
            p->tf = tf;
        }
        syscall_dispatch(tf);
        return;
    }

    if (from_el0) {
        struct proc *p = proc_current();
        kprintf("\n[fault] killing pid %d (%s): EC=0x%02x ELR=0x%lx FAR=0x%lx\n",
                p ? p->pid : -1, p ? p->name : "?", ec, tf->elr_el1, far);
        proc_exit(128 + (int)ec);
    }

    kprintf("\n[EL1 synchronous exception]\n");
    dump_trap(tf, esr, far);
    kpanic("unhandled EL1 synchronous exception");
}

void trap_irq_handler(struct trap_frame *tf, uint64_t from_el0) {
    (void)tf;
    uint32_t iar = gic_ack_irq();
    uint32_t irq = iar & 0x3FFU;

    if (irq >= 1020U) {
        return;
    }

    bool do_yield = false;
    if (irq == IRQ_TIMER_PHYS) {
        timer_handle_irq();
        if (from_el0 && proc_current() != NULL) {
            do_yield = true;
        }
    } else if (irq == IRQ_UART0) {
        uart_handle_irq();
    }

    /* Acknowledge completion before potentially switching tasks */
    gic_eoi_irq(iar);

    if (do_yield) {
        proc_yield();
    }
}

void trap_unhandled(struct trap_frame *tf, uint64_t kind, uint64_t esr, uint64_t far) {
    kprintf("\n[unhandled exception vector %lu]\n", kind);
    dump_trap(tf, esr, far);
    kpanic("unhandled vector");
}
