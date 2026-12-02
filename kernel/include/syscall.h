#ifndef MALIX_KSYSCALL_H
#define MALIX_KSYSCALL_H

#include "proc.h"
#include "trap.h"

void syscall_dispatch(struct trap_frame *tf);
int  copy_from_user(struct proc *p, void *kdst, uint64_t uva, size_t len);
int  copy_to_user(struct proc *p, uint64_t uva, const void *ksrc, size_t len);

#endif /* MALIX_KSYSCALL_H */
