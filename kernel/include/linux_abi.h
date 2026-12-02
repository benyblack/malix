#ifndef MALIX_LINUX_ABI_H
#define MALIX_LINUX_ABI_H

#include "trap.h"

void linux_syscall_dispatch(struct trap_frame *tf);

#endif /* MALIX_LINUX_ABI_H */
