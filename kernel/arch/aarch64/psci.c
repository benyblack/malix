#include "psci.h"
#include "arch.h"
#include "board.h"
#include "kprintf.h"

#define PSCI_SYSTEM_OFF   0x84000008UL
#define PSCI_SYSTEM_RESET 0x84000009UL
#define PSCI_CPU_ON_64    0xC4000003UL

/* ARM64 semihosting SYS_EXIT (ADP_Stopped_ApplicationExit) */
#define SEMIHOST_SYS_EXIT 0x18UL
#define ADP_STOPPED_EXIT  0x20026UL

static volatile bool g_halting;

bool psci_is_halting(void) {
    return g_halting;
}

static int64_t psci_invoke(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3) {
    register uint64_t x0 __asm__("x0") = fn;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;

    if (g_board.psci_method == PSCI_METHOD_SMC) {
        __asm__ volatile(
            "smc #0"
            : "+r"(x0)
            : "r"(x1), "r"(x2), "r"(x3)
            : "memory"
        );
        return (int64_t)x0;
    }
    if (g_board.psci_method == PSCI_METHOD_HVC) {
        __asm__ volatile(
            "hvc #0"
            : "+r"(x0)
            : "r"(x1), "r"(x2), "r"(x3)
            : "memory"
        );
        return (int64_t)x0;
    }
    return -ENOSYS;
}

static void semihost_exit_or_halt(void) {
    g_halting = true;
    __asm__ volatile("dsb sy" ::: "memory");

    /* Attempt QEMU ARM64 semihosting SYS_EXIT (exits cleanly with code 0 when
     * -semihosting-config is enabled; traps silently into halt when disabled). */
    uint64_t params[2] = { ADP_STOPPED_EXIT, 0 };
    register uint64_t x0 __asm__("x0") = SEMIHOST_SYS_EXIT;
    register uint64_t x1 __asm__("x1") = (uint64_t)(uintptr_t)params;
    __asm__ volatile("hlt #0xF000" : "+r"(x0) : "r"(x1) : "memory");

    for (;;) {
        cpu_wfi();
    }
}

int psci_cpu_on(uint64_t target_mpidr, uint64_t entry_pa, uint64_t context_id) {
    return (int)psci_invoke(PSCI_CPU_ON_64, target_mpidr, entry_pa, context_id);
}

void psci_poweroff(void) {
    irq_disable();
    if (g_board.psci_method != PSCI_METHOD_NONE) {
        psci_invoke(PSCI_SYSTEM_OFF, 0, 0, 0);
    }
    kprintf("[power] System halted.\n");
    semihost_exit_or_halt();
    for (;;) {
        cpu_wfi();
    }
}

void psci_reboot(void) {
    irq_disable();
    if (g_board.psci_method != PSCI_METHOD_NONE) {
        psci_invoke(PSCI_SYSTEM_RESET, 0, 0, 0);
    }
    kprintf("[power] Reboot unavailable; system halted.\n");
    semihost_exit_or_halt();
    for (;;) {
        cpu_wfi();
    }
}
