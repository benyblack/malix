#ifndef MALIX_KSYSCALL_H
#define MALIX_KSYSCALL_H

#include "trap.h"

void syscall_dispatch(struct trap_frame *tf);

#endif /* MALIX_KSYSCALL_H */
