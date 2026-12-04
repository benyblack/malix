#ifndef MALIX_FUTEX_H
#define MALIX_FUTEX_H

#include <malix/types.h>

struct proc;

void    futex_init(void);
/* Full futex(2) syscall (aarch64 arity). Returns the op result or -errno. */
int64_t futex_syscall(struct proc *p, uint64_t uaddr, uint32_t op_full,
                      uint32_t val, uint64_t ts_or_val2, uint64_t uaddr2,
                      uint32_t val3);
/* Wake nr waiters on the shared-keyed futex word at (user VA) uaddr,
 * translated through p's page tables.  Used on thread exit for
 * clear_child_tid (pthread_join waits there with a shared futex op). */
int64_t futex_wake_addr(struct proc *p, uint64_t uaddr, int nr, uint32_t bits);
/* Wake nr waiters keyed by an already-computed futex key.
 * Returns the number woken. */
int     futex_wake_key(uint64_t key, int nr, uint32_t bits);

#endif /* MALIX_FUTEX_H */
