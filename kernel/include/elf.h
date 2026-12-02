#ifndef MALIX_ELF_H
#define MALIX_ELF_H

#include "proc.h"

int elf_exec(struct proc *p, const char *path, char *const argv[], int argc);

#endif /* MALIX_ELF_H */
