#ifndef MALIX_VIRTIO_BLK_H
#define MALIX_VIRTIO_BLK_H

#include <malix/types.h>

#define VIRTIO_BLK_SECTOR_SIZE 512U

int      virtio_blk_init(void);
bool     virtio_blk_present(void);
uint64_t virtio_blk_capacity_sectors(void);
int      virtio_blk_read(uint64_t sector, uint32_t count, void *buf);
int      virtio_blk_write(uint64_t sector, uint32_t count, const void *buf);
/* The requests sent to the disk since the boot, of at most a block each */
void     virtio_blk_counts(uint64_t *reads, uint64_t *writes);

#endif /* MALIX_VIRTIO_BLK_H */
