#ifndef MALIX_KSYSCALL_H
#define MALIX_KSYSCALL_H

#include "proc.h"
#include "trap.h"

void    syscall_dispatch(struct trap_frame *tf);
int     copy_from_user(struct proc *p, void *kdst, uint64_t uva, size_t len);
int     copy_to_user(struct proc *p, uint64_t uva, const void *ksrc, size_t len);
int     copy_str_from_user(struct proc *p, char *kdst, uint64_t uva, size_t max_len);
int64_t sys_read(struct proc *p, int fd, uint64_t buf_va, size_t count);
int64_t sys_sendto(struct proc *p, int fd, uint64_t buf_va, size_t count,
                   uint32_t ip, uint16_t port);
int64_t sys_recvfrom(struct proc *p, int fd, uint64_t buf_va, size_t count,
                     uint32_t *ip, uint16_t *port);
/* Makes a range of the program's memory resident and writable, as
 * copy_to_user would; -EFAULT where it cannot */
int     user_range_ready(struct proc *p, uint64_t uva, size_t len);
int64_t sys_write(struct proc *p, int fd, uint64_t buf_va, size_t count);
int64_t sys_exec_impl(struct proc *p, uint64_t path_va, uint64_t argv_va);
int64_t sys_brk_impl(struct proc *p, uint64_t new_brk);
int64_t sys_mmap_impl(struct proc *p, uint64_t addr, uint64_t length, uint32_t prot, uint32_t flags,
                      int fd, uint64_t offset);
int64_t sys_munmap_impl(struct proc *p, uint64_t addr, uint64_t length);

#endif /* MALIX_KSYSCALL_H */
