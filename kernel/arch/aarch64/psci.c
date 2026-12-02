#include "psci.h"
#include "arch.h"

#define PSCI_SYSTEM_OFF   0x84000008UL
#define PSCI_SYSTEM_RESET 0x84000009UL
#define PSCI_CPU_ON_64    0xC4000003UL

static void psci_call(uint64_t fn) {
    register uint64_t x0 __asm__("x0") = fn;
    __asm__ volatile("hvc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
}

int psci_cpu_on(uint64_t target_mpidr, uint64_t entry_pa, uint64_t context_id) {
    register uint64_t x0 __asm__("x0") = PSCI_CPU_ON_64;
    register uint64_t x1 __asm__("x1") = target_mpidr;
    register uint64_t x2 __asm__("x2") = entry_pa;
    register uint64_t x3 __asm__("x3") = context_id;
    __asm__ volatile(
        "hvc #0"
        : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3)
        : "memory"
    );
    return (int)(int64_t)x0;
}

void psci_poweroff(void) {
    irq_disable();
    psci_call(PSCI_SYSTEM_OFF);
    for (;;) {
        cpu_wfi();
    }
}

void psci_reboot(void) {
    irq_disable();
    psci_call(PSCI_SYSTEM_RESET);
    for (;;) {
        cpu_wfi();
    }
}
