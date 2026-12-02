#ifndef MALIX_PROCFS_H
#define MALIX_PROCFS_H

#include "fs.h"

extern const struct vfs_ops procfs_ops;

void procfs_init(void);

#endif /* MALIX_PROCFS_H */
