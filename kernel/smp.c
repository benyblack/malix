#include "smp.h"
#include "arch.h"
#include "board.h"
#include "gic.h"
#include "kprintf.h"
#include "kstring.h"
#include "mmu.h"
#include "proc.h"
#include "psci.h"
#include "timer.h"

extern char _secondary_entry[];

static struct cpu cpus[MAX_CPUS];

void smp_init_boot_cpu(void) {
    memset(cpus, 0, sizeof(cpus));
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        cpus[i].id = i;
    }
    cpus[0].online = true;
    write_tpidr_el1((uint64_t)(uintptr_t)&cpus[0]);
}

struct cpu *smp_cpu(void) {
    uint64_t v = read_tpidr_el1();
    if (v == 0) {
        return &cpus[0];
    }
    return (struct cpu *)(uintptr_t)v;
}

uint32_t smp_cpu_id(void) {
    return smp_cpu()->id;
}

uint32_t smp_online_cpus(void) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        if (cpus[i].online) {
            count++;
        }
    }
    return count > 0 ? count : 1U;
}

struct cpu *smp_cpu_by_id(uint32_t id) {
    if (id >= MAX_CPUS) {
        return NULL;
    }
    return &cpus[id];
}

void smp_wakeup_others(void) {
    if (smp_online_cpus() > 1U) {
        gic_send_sgi_others(IRQ_SGI_WAKEUP);
    }
}

void smp_secondary_main(uint32_t cpu_id) {
    if (cpu_id == 0 || cpu_id >= MAX_CPUS) {
        for (;;) {
            cpu_wfi();
        }
    }

    mmu_switch(mmu_kernel_pt());
    write_tpidr_el1((uint64_t)(uintptr_t)&cpus[cpu_id]);

    gic_init_cpu();
    timer_init_cpu();

    kprintf("[smp]  CPU %u online\n", cpu_id);

    __asm__ volatile("dsb sy" ::: "memory");
    cpus[cpu_id].online = true;
    __asm__ volatile("dsb sy" ::: "memory");

    proc_scheduler();
}

void smp_init(uint32_t num_cpus) {
    if (num_cpus < 1U) {
        num_cpus = 1U;
    }
    if (num_cpus > MAX_CPUS) {
        num_cpus = MAX_CPUS;
    }

    uint64_t entry_pa = VIRT_TO_PHYS((uintptr_t)_secondary_entry);

    for (uint32_t id = 1U; id < num_cpus; id++) {
        __asm__ volatile("dsb sy" ::: "memory");
        if (g_board.smp_method == SMP_METHOD_PSCI) {
            int rc = psci_cpu_on((uint64_t)id, entry_pa, (uint64_t)id);
            if (rc != 0) {
                kprintf("[smp]  CPU %u PSCI_CPU_ON failed (rc=%d)\n", id, rc);
                continue;
            }
        } else if (g_board.smp_method == SMP_METHOD_SPIN_TABLE) {
            uint64_t rel_pa = (id < BOARD_MAX_CPUS) ? g_board.cpu_release_addr[id] : 0;
            if (rel_pa == 0) {
                kprintf("[smp]  CPU %u missing spin-table release address\n", id);
                continue;
            }
            volatile uint64_t *rel = (volatile uint64_t *)PHYS_TO_VIRT(rel_pa);
            *rel = entry_pa;
            __asm__ volatile(
                "dc cvac, %0\n\t"
                "dsb sy\n\t"
                "sev\n\t"
                :: "r"(rel) : "memory"
            );
        } else {
            kprintf("[smp]  no secondary CPU bring-up method available\n");
            break;
        }
        for (uint64_t spin = 0; spin < 50000000UL; spin++) {
            if (cpus[id].online) {
                break;
            }
            __asm__ volatile("yield" ::: "memory");
        }
        if (!cpus[id].online) {
            kprintf("[smp]  CPU %u timed out coming online\n", id);
        }
    }

    uint32_t online = smp_online_cpus();
    kprintf("[smp]  %u %s online\n", online, online == 1U ? "CPU" : "CPUs");
}
