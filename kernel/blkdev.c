#include "blkdev.h"
#include "kprintf.h"
#include "kstring.h"
#include "spinlock.h"

/*
 * Block device registry + MBR partition parser.
 *
 * Devices are static; the registry is filled during boot (single-threaded)
 * and read afterwards, so a lock only guards the registry as a scan fills it.
 */

static struct blkdev blkdevs[BLKDEV_MAX_DEVICES + BLKDEV_MAX_PARTITIONS];
static uint32_t blkdev_num;

/* MBR geometry */
#define MBR_SIG_OFFSET      510u
#define MBR_PART_OFFSET     0x1BEu
#define MBR_PART_SIZE       16u
#define MBR_PART_COUNT      4u
#define MBR_SIG             0xAA55u

/* MBR partition types we know about (informational; registration accepts
 * every non-empty, non-extended entry). */
#define MBR_TYPE_EMPTY        0x00
#define MBR_TYPE_FAT12        0x01
#define MBR_TYPE_FAT16_SM     0x04
#define MBR_TYPE_EXT_CHS      0x05
#define MBR_TYPE_FAT16        0x06
#define MBR_TYPE_NTFS_EXFAT   0x07
#define MBR_TYPE_FAT32        0x0B
#define MBR_TYPE_FAT32_LBA    0x0C
#define MBR_TYPE_FAT16_LBA    0x0E
#define MBR_TYPE_EXT_LBA      0x0F
#define MBR_TYPE_LINUX        0x83
#define MBR_TYPE_EXT_LINUX    0x85
#define MBR_TYPE_GPT_PROTECT  0xEE

static bool part_is_extended(uint8_t type) {
    return type == MBR_TYPE_EXT_CHS || type == MBR_TYPE_EXT_LBA ||
           type == MBR_TYPE_EXT_LINUX;
}

static bool part_is_fat(uint8_t type) {
    return type == MBR_TYPE_FAT12 || type == MBR_TYPE_FAT16_SM ||
           type == MBR_TYPE_FAT16 || type == MBR_TYPE_FAT32 ||
           type == MBR_TYPE_FAT32_LBA || type == MBR_TYPE_FAT16_LBA;
}

void blkdev_init(void) {
    memset(blkdevs, 0, sizeof(blkdevs));
    blkdev_num = 0;
}

struct blkdev *blkdev_register(const char *name, uint64_t capacity_sectors,
                               blkdev_read_fn read_fn, blkdev_write_fn write_fn,
                               void *priv) {
    if (!name || !read_fn || capacity_sectors == 0) {
        return NULL;
    }
    if (blkdev_num >= (uint32_t)(sizeof(blkdevs) / sizeof(blkdevs[0]))) {
        return NULL;
    }

    struct blkdev *dev = &blkdevs[blkdev_num++];
    memset(dev, 0, sizeof(*dev));
    strncpy(dev->name, name, sizeof(dev->name) - 1);
    dev->capacity_sectors = capacity_sectors;
    dev->read_fn  = read_fn;
    dev->write_fn = write_fn;
    dev->priv     = priv;
    dev->in_use   = true;

    kprintf("[blkdev] %s: %lu sectors (%lu MiB)\n", dev->name,
            (unsigned long)capacity_sectors,
            (unsigned long)((capacity_sectors * BLKDEV_SECTOR_SIZE) / (1024u * 1024u)));
    return dev;
}

uint32_t blkdev_count(void) {
    return blkdev_num;
}

struct blkdev *blkdev_get(uint32_t index) {
    if (index >= blkdev_num) {
        return NULL;
    }
    return &blkdevs[index];
}

struct blkdev *blkdev_find(const char *name) {
    if (!name) {
        return NULL;
    }
    for (uint32_t i = 0; i < blkdev_num; i++) {
        if (strcmp(blkdevs[i].name, name) == 0) {
            return &blkdevs[i];
        }
    }
    return NULL;
}

struct blkdev *blkdev_first_child(const struct blkdev *disk) {
    if (!disk) {
        return NULL;
    }
    for (uint32_t i = 0; i < blkdev_num; i++) {
        if (blkdevs[i].in_use && blkdevs[i].parent == disk) {
            return &blkdevs[i];
        }
    }
    return NULL;
}

struct blkdev *blkdev_next_sibling(const struct blkdev *dev) {
    if (!dev || !dev->parent) {
        return NULL;
    }
    for (uint32_t i = 0; i < blkdev_num; i++) {
        if (&blkdevs[i] == dev) {
            for (uint32_t j = i + 1; j < blkdev_num; j++) {
                if (blkdevs[j].in_use && blkdevs[j].parent == dev->parent) {
                    return &blkdevs[j];
                }
            }
            return NULL;
        }
    }
    return NULL;
}

static int dev_io_raw(struct blkdev *dev, uint64_t sector, uint32_t count,
                      void *buf, bool is_write) {
    if (!dev || !buf) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }
    if (is_write) {
        if (!dev->write_fn) {
            return -EIO; /* read-only device */
        }
        return dev->write_fn(dev->priv, sector, count, buf);
    }
    return dev->read_fn(dev->priv, sector, count, buf);
}

int blkdev_read(struct blkdev *dev, uint64_t sector, uint32_t count,
                void *buf) {
    if (!dev) {
        return -EINVAL;
    }
    /* Bounds are relative to THIS device (partition children are strictly
     * inside their parent; the MBR scan guarantees that). */
    if (count == 0) {
        return 0;
    }
    if (sector > dev->capacity_sectors ||
        (uint64_t)count > dev->capacity_sectors - sector) {
        return -EINVAL;
    }
    return dev_io_raw(dev, dev->base_sector + sector, count, buf, false);
}

int blkdev_write(struct blkdev *dev, uint64_t sector, uint32_t count,
                 const void *buf) {
    if (!dev) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }
    if (sector > dev->capacity_sectors ||
        (uint64_t)count > dev->capacity_sectors - sector) {
        return -EINVAL;
    }
    return dev_io_raw(dev, dev->base_sector + sector, count, (void *)buf,
                      true);
}

/* --- MBR partition table scan --- */

static struct spinlock mbr_lock = SPINLOCK_INIT;

static uint32_t mbr_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

int blkdev_scan_partitions(struct blkdev *disk) {
    if (!disk || disk->parent != NULL) {
        return -EINVAL;
    }

    /* The first sector is read before the lock is taken: the disk is asked
     * through a lock that sleeps, which no spinlock may be held for. */
    uint8_t mbr_sector[BLKDEV_SECTOR_SIZE];
    int rc = dev_io_raw(disk, 0, 1, mbr_sector, false);
    if (rc < 0) {
        kprintf("[blkdev] %s: cannot read sector 0 (%d)\n", disk->name, rc);
        return rc;
    }

    uint64_t daif = spin_lock_irqsave(&mbr_lock);
    uint16_t sig = (uint16_t)(mbr_sector[MBR_SIG_OFFSET] |
                              ((uint16_t)mbr_sector[MBR_SIG_OFFSET + 1] << 8));
    if (sig != MBR_SIG) {
        spin_unlock_irqrestore(&mbr_lock, daif);
        kprintf("[blkdev] %s: no MBR signature (0x%04x), whole-disk filesystem\n",
                disk->name, sig);
        return 0;
    }

    int children = 0;
    bool has_gpt_protect = false;
    for (uint32_t i = 0; i < MBR_PART_COUNT; i++) {
        const uint8_t *e = mbr_sector + MBR_PART_OFFSET + i * MBR_PART_SIZE;
        uint8_t  type = e[4];
        uint32_t lba  = mbr_le32(e + 8);
        uint32_t cnt  = mbr_le32(e + 12);

        if (type == MBR_TYPE_EMPTY || lba == 0 || cnt == 0) {
            continue;
        }
        if (type == MBR_TYPE_GPT_PROTECT) {
            has_gpt_protect = true;
            continue;
        }
        if (part_is_extended(type)) {
            kprintf("[blkdev] %s: extended partition (type 0x%02x) not parsed\n",
                    disk->name, type);
            continue;
        }
        /* Guard against entries overrunning the disk. */
        if ((uint64_t)lba + cnt > disk->capacity_sectors) {
            kprintf("[blkdev] %s: partition %u out of range (lba %u+%u)\n",
                    disk->name, i + 1u, lba, cnt);
            continue;
        }

        if (blkdev_num >= (uint32_t)(sizeof(blkdevs) / sizeof(blkdevs[0]))) {
            break;
        }

        struct blkdev *part = &blkdevs[blkdev_num++];
        memset(part, 0, sizeof(*part));
        size_t base_len = strlen(disk->name);
        if (base_len > sizeof(part->name) - 4) {
            base_len = sizeof(part->name) - 4;
        }
        memcpy(part->name, disk->name, base_len);
        part->name[base_len]     = 'p';
        part->name[base_len + 1] = (char)('1' + i);
        part->name[base_len + 2] = '\0';
        part->base_sector       = lba;
        part->capacity_sectors  = cnt;
        part->read_fn           = disk->read_fn;
        part->write_fn          = disk->write_fn;
        part->priv              = disk->priv;
        part->parent            = disk;
        part->part_type         = type;
        part->in_use            = true;
        children++;

        kprintf("[blkdev] %s: type 0x%02x lba %u +%u sectors%s%s\n",
                part->name, type, lba, cnt,
                part_is_fat(type) ? " (fat)" : "",
                type == MBR_TYPE_LINUX ? " (linux)" : "");
    }

    if (has_gpt_protect && children == 0) {
        kprintf("[blkdev] %s: GPT protective MBR, no usable partitions\n",
                disk->name);
    } else if (children == 0) {
        kprintf("[blkdev] %s: MBR has no partitions\n", disk->name);
    } else {
        kprintf("[blkdev] %s: %d partition(s)\n", disk->name, children);
    }

    spin_unlock_irqrestore(&mbr_lock, daif);
    return children;
}
