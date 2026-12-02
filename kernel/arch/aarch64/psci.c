#include "psci.h"
#include "arch.h"

#define PSCI_SYSTEM_OFF   0x84000008UL
#define PSCI_SYSTEM_RESET 0x84000009UL

static void psci_call(uint64_t fn) {
    register uint64_t x0 __asm__("x0") = fn;
    __asm__ volatile("hvc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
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
