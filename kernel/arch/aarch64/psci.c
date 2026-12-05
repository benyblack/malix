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

/* The conduits, in psci_conduit.S: the function code and its three
 * arguments are x0..x3, where the C ABI passes them, and x0 comes back. */
int64_t psci_smc(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3);
int64_t psci_hvc(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3);
/* ARM64 semihosting: the operation number and the parameter block's address */
int64_t semihost_call(uint64_t op, uint64_t param_block);

static int64_t psci_invoke(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3) {
    if (g_board.psci_method == PSCI_METHOD_SMC) {
        return psci_smc(fn, a1, a2, a3);
    }
    if (g_board.psci_method == PSCI_METHOD_HVC) {
        return psci_hvc(fn, a1, a2, a3);
    }
    return -ENOSYS;
}

static void semihost_exit_or_halt(void) {
    g_halting = true;
    __asm__ volatile("dsb sy" ::: "memory");

    /* Attempt QEMU ARM64 semihosting SYS_EXIT (exits cleanly with code 0 when
     * -semihosting-config is enabled; traps silently into halt when disabled). */
    uint64_t params[2] = { ADP_STOPPED_EXIT, 0 };
    semihost_call(SEMIHOST_SYS_EXIT, (uint64_t)(uintptr_t)params);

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
