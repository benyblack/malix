#ifndef MALIX_PSCI_H
#define MALIX_PSCI_H

#include <malix/types.h>

int  psci_cpu_on(uint64_t target_mpidr, uint64_t entry_pa, uint64_t context_id);
void psci_poweroff(void) __attribute__((noreturn));
/* the firmware's reset, and nothing else */
void psci_reboot(void) __attribute__((noreturn));
/* a restart as the command line asks for it: of the host where it says
 * reboot=host, else the firmware's reset */
void psci_reboot_or_ask_host(void) __attribute__((noreturn));
bool psci_is_halting(void);

#endif /* MALIX_PSCI_H */
