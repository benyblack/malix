#ifndef MALIX_SMP_H
#define MALIX_SMP_H

#include <malix/types.h>
#include "proc.h"

#define MAX_CPUS 4U

struct cpu {
    uint32_t       id;
    volatile bool  online;
    struct proc   *current;
    struct context sched_ctx;
    uint64_t      *cur_pt;   /* user page table currently loaded in TTBR0 */
    uint64_t       ticks;
    int            noff;
    bool           intena;
    volatile bool  need_resched; /* a process was woken on this CPU: it gives way before user mode */
};

void        smp_init_boot_cpu(void);
void        smp_init(uint32_t num_cpus);
void        smp_secondary_main(uint32_t cpu_id) __attribute__((noreturn));
struct cpu *smp_cpu(void);
uint32_t    smp_cpu_id(void);
uint32_t    smp_online_cpus(void);
struct cpu *smp_cpu_by_id(uint32_t id);
void        smp_wakeup_others(void);

#endif /* MALIX_SMP_H */
