#ifndef MALIX_PSCI_H
#define MALIX_PSCI_H

void psci_poweroff(void) __attribute__((noreturn));
void psci_reboot(void) __attribute__((noreturn));

#endif /* MALIX_PSCI_H */
