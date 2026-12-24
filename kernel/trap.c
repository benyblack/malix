#include "trap.h"
#include "arch.h"
#include "board.h"
#include "gic.h"
#include "kprintf.h"
#include "linux_abi.h"
#include "mmu.h"
#include "proc.h"
#include "psci.h"
#include "syscall.h"
#include "smp.h"
#include "timer.h"
#include "uart.h"
#include "virtio.h"
#include "vm.h"

#define ESR_EC_SHIFT      26U
#define ESR_EC_MASK       0x3FU
#define ESR_EC_SVC64      0x15U
#define ESR_EC_IABT_LOWER 0x20U
#define ESR_EC_DABT_LOWER 0x24U
#define ESR_WNR_BIT       (1UL << 6)
#define ESR_DFSC_MASK     0x3FU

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
            /* for a call a signal cuts short to be taken again */
            p->syscall_nr = tf->x[8];
            p->syscall_arg0 = tf->x[0];
        }
        if (p && p->abi == ABI_LINUX) {
            linux_syscall_dispatch(tf);
        } else {
            syscall_dispatch(tf);
        }
        proc_check_signals(tf);
        proc_check_kstack(p);
        /* a process was woken while this one was in the kernel: it runs now */
        if (smp_cpu()->need_resched) {
            proc_yield();
        }
        if (p) {
            /* back to the user: the frame is no longer a call's return */
            p->syscall_nr = 0;
        }
        return;
    }

    if (from_el0 && ec == ESR_EC_DABT_LOWER) {
        uint32_t dfsc = (uint32_t)(esr & ESR_DFSC_MASK);
        bool is_write = (esr & ESR_WNR_BIT) != 0;
        /* Translation faults 0x04..0x07 (lazy VMA populations) and permission
         * faults 0x0C..0x0F (COW breaks / zero-page upgrades) are demand-paged */
        bool translation = (dfsc >= 0x04U && dfsc <= 0x07U);
        bool permission = (dfsc >= 0x0CU && dfsc <= 0x0FU);
        if (translation || permission) {
            struct proc *p = proc_current();
            if (p) {
                int rc = vm_handle_fault(p, far, is_write, false);
                if (rc == 0) {
                    return;
                }
                if (rc == VM_FAULT_SIGBUS) {
                    /* a page of a file that the file no longer has: the
                     * thread's own fault, and SIGBUS */
                    proc_force_sig(p, SIGBUS);
                    proc_check_signals(tf);
                    return;
                }
            }
        }
    } else if (from_el0 && ec == ESR_EC_IABT_LOWER) {
        /* Instruction abort from EL0: demand-page executable segments */
        uint32_t dfsc = (uint32_t)(esr & ESR_DFSC_MASK);
        bool fault_page = (dfsc >= 0x04U && dfsc <= 0x07U) ||
                          (dfsc >= 0x0CU && dfsc <= 0x0FU);
        if (fault_page) {
            struct proc *p = proc_current();
            if (p && vm_handle_fault(p, far, false, true) == 0) {
                return;
            }
        }
    }

    if (from_el0) {
        struct proc *p = proc_current();
        if (ec == ESR_EC_DABT_LOWER && far >= USER_STACK_GUARD && far < USER_STACK_BASE) {
            kprintf("\n[fault] stack overflow (guard page) in pid %d (%s): ELR=0x%lx FAR=0x%lx\n",
                    p ? p->pid : -1, p ? p->name : "?", tf->elr_el1, far);
        } else {
            kprintf("\n[fault] killing pid %d (%s): EC=0x%02x ESR=0x%lx ELR=0x%lx FAR=0x%lx\n",
                    p ? p->pid : -1, p ? p->name : "?", ec, esr, tf->elr_el1, far);
            kprintf("[fault]   x20=0x%lx x4=0x%lx x19=0x%lx sp=0x%lx\n",
                    tf->x[20], tf->x[4], tf->x[19], tf->sp_el0);
            if (p && p->mm) {
                uint64_t daif2 = spin_lock_irqsave(&p->mm->lock);
                kprintf("[fault]   VMA table (%u):\n", p->mm->vma_cap);
                for (uint32_t vi = 0; vi < p->mm->vma_cap; vi++) {
                    struct vma *vv = &p->mm->vmas[vi];
                    if (vv->len > 0) {
                        kprintf("[fault]     vma %lx-%lx prot=%x back=%u file=%s\n",
                                vv->start, vv->start + vv->len, vv->prot,
                                vv->backing, vv->file ? "y" : "n");
                    }
                }
                spin_unlock_irqrestore(&p->mm->lock, daif2);
            }
        }
        proc_exit(DEATH_STATUS(SIGSEGV));
    }

    if (psci_is_halting()) {
        for (;;) {
            cpu_wfi();
        }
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
    if (irq == g_board.timer_irq) {
        timer_handle_irq();
        if (from_el0 && proc_current() != NULL) {
            do_yield = true;
        }
    } else if (g_board.uart_irq != 0 && irq == g_board.uart_irq) {
        uart_handle_irq();
    } else if (irq == IRQ_SGI_WAKEUP) {
        /* Inter-processor wakeup interrupt */
    } else {
        virtio_handle_irq(irq);
    }

    /* Acknowledge completion before potentially switching tasks */
    gic_eoi_irq(iar);

    if (do_yield) {
        proc_yield();
    } else if (from_el0 && smp_cpu()->need_resched) {
        /* an interrupt woke a process: the one running gives way to it now */
        proc_yield();
    }
    if (from_el0) {
        proc_check_signals(tf);
    }
}

void trap_unhandled(struct trap_frame *tf, uint64_t kind, uint64_t esr, uint64_t far) {
    kprintf("\n[unhandled exception vector %lu]\n", kind);
    dump_trap(tf, esr, far);
    kpanic("unhandled vector");
}
