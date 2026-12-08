#include "psci.h"
#include "arch.h"
#include "board.h"
#include "kprintf.h"
#include "kstring.h"
#include "spinlock.h"
#include "timer.h"

#define PSCI_SYSTEM_OFF   0x84000008UL
#define PSCI_SYSTEM_RESET 0x84000009UL
#define PSCI_CPU_ON_64    0xC4000003UL

/* ARM64 semihosting SYS_EXIT (ADP_Stopped_ApplicationExit) */
#define SEMIHOST_SYS_EXIT 0x18UL
#define ADP_STOPPED_EXIT  0x20026UL

/* How long a restart that is asked of the host waits for one to come */
#define REBOOT_HOST_WAIT_NS 3000000000ULL

static volatile bool g_halting;

bool psci_is_halting(void) {
    return g_halting;
}

/* Whether TOKEN stands alone on the kernel's command line, a word of it */
static bool cmdline_has(const char *token) {
    const char *s = g_board.cmdline;
    size_t n = strlen(token);
    while (*s == ' ') {
        s++;
    }
    while (*s != '\0') {
        const char *word = s;
        while (*s != '\0' && *s != ' ') {
            s++;
        }
        if ((size_t)(s - word) == n && strncmp(word, token, n) == 0) {
            return true;
        }
        while (*s == ' ') {
            s++;
        }
    }
    return false;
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
    lo_dump_hold_times();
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

/* A restart on a machine whose host starts it again from its own disk.
 *
 * The window of an Apple Silicon Mac (tools/malix-vm) is given one kernel
 * file, and Virtualization.framework boots a guest that resets from that
 * file again, without a word to the window.  A kernel installed on the disk
 * since would never be booted.  So with reboot=host on the command line the
 * kernel says on the console that the machine may be started again, in the
 * words the window looks for (the line is in main.swift as well), and waits
 * to be stopped: the window reads it, stops the machine, reads the kernel
 * from the disk, and starts another.  Where no host comes, the firmware's
 * reset is asked after REBOOT_HOST_WAIT_NS, as it is anywhere else. */
void psci_reboot_or_ask_host(void) {
    if (cmdline_has("reboot=host")) {
        irq_disable();
        kprintf("[reboot] malix-vm: start the machine again\n");
        uint64_t deadline = timer_mono_ns() + REBOOT_HOST_WAIT_NS;
        while (timer_mono_ns() < deadline) {
            cpu_wfi();
        }
    }
    psci_reboot();
}
