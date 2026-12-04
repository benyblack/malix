#ifndef MALIX_FAT_H
#define MALIX_FAT_H

/*
 * Read-only FAT12/16/32 filesystem with VFAT long file names, mounted at
 * /boot.  Backed by a FAT partition child of a registered blkdev (see
 * scripts/make_sdcard.py).  Mutating VFS operations are left NULL in the
 * ops table so the VFS core reports them like any other read-only mount
 * (procfs convention).
 */

#include <malix/types.h>

#define FAT_TYPE_FAT12 12
#define FAT_TYPE_FAT16 16
#define FAT_TYPE_FAT32 32

struct fat_fs {
    struct blkdev *dev;              /* FAT partition device */
    uint32_t bytes_per_sector;       /* 512 (device sector size) */
    uint32_t sectors_per_cluster;    /* 1..128 */
    uint32_t reserved_sectors;
    uint32_t num_fats;
    uint32_t fat_size_sectors;       /* per FAT copy */
    uint32_t root_dir_sectors;       /* FAT12/16 fixed root area */
    uint32_t root_entries;           /* FAT12/16 */
    uint32_t root_cluster;           /* FAT32 */
    uint32_t total_sectors;
    uint32_t first_data_sector;      /* relative to partition start */
    uint32_t total_clusters;
    uint8_t  type;                   /* FAT_TYPE_* */
    bool     mounted;
};

/* Probe registered blkdevs for a FAT partition and mount it at /boot.
 * Safe to call on any board: without a FAT partition it only logs. */
void fat_init(void);

#endif /* MALIX_FAT_H */
