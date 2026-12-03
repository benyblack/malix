#ifndef MALIX_ELF_H
#define MALIX_ELF_H

#include "proc.h"

/* Initial-stack argv pointer cap (auxv/argv/envp vectors must stay bounded) */
#define EXEC_MAX_ARGC 63

/* Load `path` into p's address space.  argv/envp are kernel-space NUL-
 * terminated string arrays; envp == NULL selects the kernel default
 * environment for Linux-ABI binaries (Malix exec carries no envp). */
int elf_exec(struct proc *p, const char *path, char *const argv[], int argc,
             char *const envp[], int envc);
/* execve(path, argv, envp) with user-space vector addresses */
int elf_execve_user(struct proc *p, uint64_t path_va, uint64_t argv_va,
                    uint64_t envp_va);

#endif /* MALIX_ELF_H */
