#ifndef MALIX_BLKDEV_H
#define MALIX_BLKDEV_H

/*
 * Block device abstraction.
 *
 * A whole-disk device (virtio-blk volume, SD card) registers itself with
 * blkdev_register(); blkdev_scan_partitions() then parses an MBR partition
 * table on it and exposes each primary partition as a child blkdev whose
 * base_sector is its LBA start.  Filesystems (ext2, fat) iterate the
 * registered devices and mount by partition type or filesystem magic, so a
 * raw whole-disk filesystem (every existing test disk) keeps working: with
 * no valid MBR the whole disk simply has no children.
 */

#include <malix/types.h>

#define BLKDEV_SECTOR_SIZE    512u
#define BLKDEV_MAX_DEVICES    8u
#define BLKDEV_MAX_PARTITIONS 4u /* MBR primary entries */
#define BLKDEV_NAME_MAX       24

typedef int (*blkdev_read_fn)(void *priv, uint64_t sector, uint32_t count,
                              void *buf);
typedef int (*blkdev_write_fn)(void *priv, uint64_t sector, uint32_t count,
                              const void *buf);

struct blkdev {
    char            name[BLKDEV_NAME_MAX];
    uint64_t        base_sector;      /* start within parent (0 = whole disk) */
    uint64_t        capacity_sectors; /* size in 512-byte sectors */
    blkdev_read_fn  read_fn;
    blkdev_write_fn write_fn;
    void           *priv;
    struct blkdev  *parent;           /* NULL for whole-disk devices */
    uint8_t         part_type;        /* MBR partition type (0 = whole disk) */
    bool            in_use;
};

/* Reset the registry (boot time). */
void blkdev_init(void);

/* Register a whole-disk block device; returns it or NULL if the registry is
 * full or arguments are invalid. */
struct blkdev *blkdev_register(const char *name, uint64_t capacity_sectors,
                               blkdev_read_fn read_fn, blkdev_write_fn write_fn,
                               void *priv);

/* Parse an MBR on *disk and register each usable primary partition as a
 * child blkdev named "<disk>p1..p4".  A missing/invalid signature registers
 * nothing (callers then treat the whole disk as one filesystem).  Returns
 * the number of children created. */
int blkdev_scan_partitions(struct blkdev *disk);

uint32_t       blkdev_count(void);
struct blkdev *blkdev_get(uint32_t index);
struct blkdev *blkdev_find(const char *name);

/* I/O in 512-byte sectors, relative to the device (partition children get
 * their parent's base added).  Range-checked against capacity. */
int blkdev_read(struct blkdev *dev, uint64_t sector, uint32_t count,
                void *buf);
int blkdev_write(struct blkdev *dev, uint64_t sector, uint32_t count,
                 const void *buf);

/* Child iteration: NULL at the end of the chain. */
struct blkdev *blkdev_first_child(const struct blkdev *disk);
struct blkdev *blkdev_next_sibling(const struct blkdev *dev);

#endif /* MALIX_BLKDEV_H */
