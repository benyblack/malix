#include "fat.h"
#include "blkdev.h"
#include "fs.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "spinlock.h"
#include "timer.h"

/*
 * FAT12/16/32 + VFAT long file names, read and written.
 *
 * Layout is the classic BPB geometry: reserved sectors, `num_fats` FAT
 * copies, a fixed root directory area (FAT12/16 only), then the cluster
 * area.  All buffers are static and every VFS entry point serialises on
 * fat_io_lock, mirroring the ext2 driver's locking discipline.  Reads and
 * writes go straight to and from the block device (no page cache), so page
 * counts stay flat across /boot workloads.
 *
 * What a write cut short leaves.  A file is as long as its directory entry
 * says, and that is written after the data of it: so a file is never longer
 * than what reached its clusters.  A cluster is marked as taken in every
 * copy of the FAT before it is linked into a chain: one cut short between
 * the two is lost to the volume, and is never given to two files.  A name
 * is made by its long-name slots first and its short entry last, and goes
 * by its short entry first: slots without a short entry are skipped by
 * every reader.  A rename writes the new name and then takes the old one
 * away, so a file cut between the two has both names and is whole under
 * either.
 */

#define FAT_ATTR_RO       0x01u
#define ATTR_HIDDEN       0x02u
#define ATTR_SYSTEM       0x04u
#define FAT_ATTR_VOLUME   0x08u
#define FAT_ATTR_DIR      0x10u
#define FAT_ATTR_ARCHIVE  0x20u
#define FAT_ATTR_LFN      0x0Fu

#define FAT_ENTRY_END     0x00u
#define FAT_ENTRY_DELETED 0xE5u

#define FAT_LFN_LAST      0x40u /* the first slot of a long name, read first */

/* The bits that say which half of a short name is lower case in the name
 * the user gave (the NT reserved byte) */
#define FAT_NTRES_BASE_LOWER 0x08u
#define FAT_NTRES_EXT_LOWER  0x10u

/* The ends of chains, as written */
#define FAT12_EOC          0x0FFFu
#define FAT16_EOC          0xFFFFu
#define FAT32_EOC          0x0FFFFFFFu
#define FAT32_CLUSTER_MASK 0x0FFFFFFFu

#define FAT_LFN_MAX       13u /* UTF-16 chars per LFN entry */
#define FAT_ENTRIES_PER_SECTOR (BLKDEV_SECTOR_SIZE / 32u)

/* Boot sector (BPB) offsets */
#define BPB_OFF_BYTES_PER_SECTOR   11u
#define BPB_OFF_SECTORS_PER_CLUSTER 13u
#define BPB_OFF_RESERVED           14u
#define BPB_OFF_NUM_FATS           16u
#define BPB_OFF_ROOT_ENTRIES       17u
#define BPB_OFF_TOTAL16            19u
#define BPB_OFF_FAT_SIZE16         22u
#define BPB_OFF_TOTAL32            32u
#define BPB_OFF_FAT_SIZE32         36u
#define BPB_OFF_ROOT_CLUSTER       44u
#define BPB_OFF_FSINFO             48u
#define BPB_OFF_BACKUP_BOOT        50u
#define BPB_OFF_BOOT_SIG           510u

/* FSInfo sector (FAT32) */
#define FSI_OFF_FREE_COUNT 488u
#define FSI_OFF_NEXT_FREE  492u

/* 32-byte directory entry offsets */
#define DE_OFF_NAME       0u
#define DE_OFF_ATTR       11u
#define DE_OFF_NTRES      12u
#define DE_OFF_CRT_TIME   14u
#define DE_OFF_CRT_DATE   16u
#define DE_OFF_ACC_DATE   18u
#define DE_OFF_CLUSTER_HI 20u
#define DE_OFF_WRT_TIME   22u
#define DE_OFF_WRT_DATE   24u
#define DE_OFF_CLUSTER_LO 26u
#define DE_OFF_SIZE       28u

static struct fat_fs    fat_state;
static struct spinlock  fat_io_lock = SPINLOCK_INIT;

/* Static scratch: the directory sector being looked at, the FAT sector in
 * the cache (and the one after it, where a FAT12 entry straddles two), the
 * boot sector at mount time and a sector in hand after it, and a sector
 * written in part. */
static uint8_t fat_dir_buf[BLKDEV_SECTOR_SIZE];
static uint8_t fat_fat_buf[BLKDEV_SECTOR_SIZE * 2];
static uint8_t fat_boot_buf[BLKDEV_SECTOR_SIZE];
static uint8_t fat_wr_buf[BLKDEV_SECTOR_SIZE];
/* Never written to: zeros, for what a file has that no write covered */
static uint8_t fat_zero_buf[BLKDEV_SECTOR_SIZE];
/* The entries of a name being made or renamed: its long-name slots and its
 * short entry, as many as a name of NAME_MAX characters takes at most */
static uint8_t fat_new_ents[(NAME_MAX / FAT_LFN_MAX + 2u) * 32u];
#define FAT_NEW_ENTS_MAX (sizeof(fat_new_ents) / 32u)
/* Assembled VFAT long name of the entry being visited (static: the dir
 * iterator is serialised by fat_io_lock). */
static char fat_lfn_buf[NAME_MAX];

static int fat_read_sector_u(const struct fat_fs *fs, uint32_t sector,
                             void *buf) {
    return blkdev_read(fs->dev, (uint64_t)sector, 1, buf);
}

static int fat_write_sector_u(const struct fat_fs *fs, uint32_t sector,
                              const void *buf) {
    return blkdev_write(fs->dev, (uint64_t)sector, 1, buf);
}

/* --- Mount ---------------------------------------------------------------- */

static bool fat_parse_bpb_u(struct fat_fs *fs, const uint8_t *bs) {
    if (bs[BPB_OFF_BOOT_SIG] != 0x55u || bs[BPB_OFF_BOOT_SIG + 1u] != 0xAAu) {
        return false;
    }
    uint32_t bps = bs[BPB_OFF_BYTES_PER_SECTOR] |
                   ((uint32_t)bs[BPB_OFF_BYTES_PER_SECTOR + 1u] << 8);
    uint32_t spc = bs[BPB_OFF_SECTORS_PER_CLUSTER];
    uint32_t reserved = bs[BPB_OFF_RESERVED] |
                        ((uint32_t)bs[BPB_OFF_RESERVED + 1u] << 8);
    uint32_t nfats = bs[BPB_OFF_NUM_FATS];
    uint32_t root_entries = bs[BPB_OFF_ROOT_ENTRIES] |
                            ((uint32_t)bs[BPB_OFF_ROOT_ENTRIES + 1u] << 8);
    uint32_t total16 = bs[BPB_OFF_TOTAL16] |
                       ((uint32_t)bs[BPB_OFF_TOTAL16 + 1u] << 8);
    uint32_t fat_size16 = bs[BPB_OFF_FAT_SIZE16] |
                          ((uint32_t)bs[BPB_OFF_FAT_SIZE16 + 1u] << 8);
    uint32_t fat_size32 = bs[BPB_OFF_FAT_SIZE32] |
                          ((uint32_t)bs[BPB_OFF_FAT_SIZE32 + 1u] << 8) |
                          ((uint32_t)bs[BPB_OFF_FAT_SIZE32 + 2u] << 16) |
                          ((uint32_t)bs[BPB_OFF_FAT_SIZE32 + 3u] << 24);
    uint32_t total32 = bs[BPB_OFF_TOTAL32] |
                       ((uint32_t)bs[BPB_OFF_TOTAL32 + 1u] << 8) |
                       ((uint32_t)bs[BPB_OFF_TOTAL32 + 2u] << 16) |
                       ((uint32_t)bs[BPB_OFF_TOTAL32 + 3u] << 24);
    uint32_t root_cluster = bs[BPB_OFF_ROOT_CLUSTER] |
                            ((uint32_t)bs[BPB_OFF_ROOT_CLUSTER + 1u] << 8) |
                            ((uint32_t)bs[BPB_OFF_ROOT_CLUSTER + 2u] << 16) |
                            ((uint32_t)bs[BPB_OFF_ROOT_CLUSTER + 3u] << 24);

    /* Only 512-byte sectors: they map 1:1 onto the block device. */
    if (bps != BLKDEV_SECTOR_SIZE || spc == 0 || spc > 128u || nfats == 0 ||
        reserved == 0) {
        return false;
    }

    uint32_t fat_size = (fat_size16 != 0u) ? fat_size16 : fat_size32;
    uint32_t total = (total16 != 0u) ? total16 : total32;
    if (fat_size == 0u || total == 0u) {
        return false;
    }
    /* 32-byte entries, 16 per 512-byte sector */
    uint32_t per_sector = BLKDEV_SECTOR_SIZE / 32u;
    uint32_t root_dir_sectors = (root_entries + per_sector - 1u) / per_sector;
    uint32_t first_data = reserved + nfats * fat_size + root_dir_sectors;
    if (first_data >= total) {
        return false;
    }
    uint32_t total_clusters = (total - first_data) / spc;

    fs->bytes_per_sector    = bps;
    fs->sectors_per_cluster = spc;
    fs->reserved_sectors    = reserved;
    fs->num_fats            = nfats;
    fs->fat_size_sectors    = fat_size;
    fs->root_dir_sectors    = root_dir_sectors;
    fs->root_entries        = root_entries;
    fs->root_cluster        = (fat_size16 != 0u) ? 0u : root_cluster;
    fs->total_sectors       = total;
    fs->first_data_sector   = first_data;
    fs->total_clusters      = total_clusters;

    if (total_clusters > 65525u) {
        fs->type = FAT_TYPE_FAT32;
        if (root_cluster < 2u || root_cluster >= total_clusters + 2u) {
            return false;
        }
    } else if (total_clusters > 4085u) {
        fs->type = FAT_TYPE_FAT16;
    } else {
        fs->type = FAT_TYPE_FAT12;
    }

    /* The FSInfo sector of a FAT32, where it has one: it says how many
     * clusters are free and where to look for one. */
    fs->fsinfo_sector = 0;
    fs->fsinfo_backup = 0;
    fs->free_known = false;
    fs->free_clusters = 0;
    fs->next_free = 2;
    if (fs->type == FAT_TYPE_FAT32) {
        uint32_t info = bs[BPB_OFF_FSINFO] |
                        ((uint32_t)bs[BPB_OFF_FSINFO + 1u] << 8);
        uint32_t backup_boot = bs[BPB_OFF_BACKUP_BOOT] |
                               ((uint32_t)bs[BPB_OFF_BACKUP_BOOT + 1u] << 8);
        if (info != 0u && info < reserved) {
            fs->fsinfo_sector = info;
            if (backup_boot != 0u) {
                fs->fsinfo_backup = backup_boot + 1u;
            }
        }
    }
    return true;
}

/* --- The FAT -------------------------------------------------------------- */

#define FAT_NO_SECTOR 0xFFFFFFFFu

/* The sector of the FAT in fat_fat_buf, counted from the first copy, and
 * FAT_NO_SECTOR when none is.  A change to it is written to every copy of
 * the FAT as it is made.  Nothing but this driver writes the volume while
 * it is mounted, and all of it is under fat_io_lock, so nothing can make
 * the cache stale. */
static uint32_t fat_cache_sector = FAT_NO_SECTOR;

static uint32_t fat_eoc_u(const struct fat_fs *fs) {
    if (fs->type == FAT_TYPE_FAT12) {
        return FAT12_EOC;
    }
    return (fs->type == FAT_TYPE_FAT16) ? FAT16_EOC : FAT32_EOC;
}

static int fat_read_fat_sector_u(const struct fat_fs *fs, uint32_t sector) {
    if (fat_cache_sector == sector) {
        return 0;
    }
    int rc = fat_read_sector_u(fs, fs->reserved_sectors + sector, fat_fat_buf);
    if (rc < 0) {
        return rc;
    }
    fat_cache_sector = sector;
    return 0;
}

/* fat_fat_buf, in every copy of the FAT */
static int fat_write_fat_sector_u(const struct fat_fs *fs, uint32_t sector) {
    for (uint32_t i = 0; i < fs->num_fats; i++) {
        int rc = fat_write_sector_u(fs, fs->reserved_sectors +
                                    i * fs->fat_size_sectors + sector, fat_fat_buf);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

/* Where the FAT entry of CLUSTER is: the sector, counted from the first
 * copy, and the byte in it.  1 where a FAT12 entry straddles two sectors,
 * its last byte being the first of the next sector. */
static int fat_entry_offset_u(const struct fat_fs *fs, uint32_t cluster,
                              uint32_t *sector, uint32_t *offset) {
    uint64_t off;
    if (fs->type == FAT_TYPE_FAT12) {
        off = (uint64_t)cluster + (uint64_t)cluster / 2u;
    } else if (fs->type == FAT_TYPE_FAT16) {
        off = (uint64_t)cluster * 2u;
    } else {
        off = (uint64_t)cluster * 4u;
    }
    *sector = (uint32_t)(off / BLKDEV_SECTOR_SIZE);
    *offset = (uint32_t)(off % BLKDEV_SECTOR_SIZE);
    return (fs->type == FAT_TYPE_FAT12 &&
            *offset + 1u >= BLKDEV_SECTOR_SIZE) ? 1 : 0;
}

/* The next sector in the upper half of fat_fat_buf, where an entry straddles */
static int fat_read_straddle_u(const struct fat_fs *fs, uint32_t sector) {
    return fat_read_sector_u(fs, fs->reserved_sectors + sector + 1u,
                             fat_fat_buf + BLKDEV_SECTOR_SIZE);
}

static int fat_write_straddle_u(const struct fat_fs *fs, uint32_t sector) {
    for (uint32_t i = 0; i < fs->num_fats; i++) {
        int rc = fat_write_sector_u(fs, fs->reserved_sectors +
                                    i * fs->fat_size_sectors + sector + 1u,
                                    fat_fat_buf + BLKDEV_SECTOR_SIZE);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

/* The FAT entry of CLUSTER in *val as it is stored: 0 for a free cluster,
 * and the end of a chain as the value that says so. */
static int fat_entry_get_u(const struct fat_fs *fs, uint32_t cluster,
                           uint32_t *val) {
    uint32_t sec, off;
    int straddle = fat_entry_offset_u(fs, cluster, &sec, &off);
    int rc = fat_read_fat_sector_u(fs, sec);
    if (rc < 0) {
        return rc;
    }
    if (straddle) {
        rc = fat_read_straddle_u(fs, sec);
        if (rc < 0) {
            return rc;
        }
    }
    uint32_t v = (uint32_t)fat_fat_buf[off] |
                 ((uint32_t)fat_fat_buf[off + 1u] << 8);
    if (fs->type == FAT_TYPE_FAT32) {
        v |= ((uint32_t)fat_fat_buf[off + 2u] << 16) |
             ((uint32_t)fat_fat_buf[off + 3u] << 24);
        v &= FAT32_CLUSTER_MASK;
    } else if (fs->type == FAT_TYPE_FAT12) {
        v = (cluster & 1u) ? (v >> 4) : (v & 0x0FFFu);
    }
    *val = v;
    return 0;
}

/* The FAT entry of CLUSTER set to VAL, in every copy of the FAT */
static int fat_entry_set_u(struct fat_fs *fs, uint32_t cluster, uint32_t val) {
    uint32_t sec, off;
    int straddle = fat_entry_offset_u(fs, cluster, &sec, &off);
    int rc = fat_read_fat_sector_u(fs, sec);
    if (rc < 0) {
        return rc;
    }
    if (straddle) {
        rc = fat_read_straddle_u(fs, sec);
        if (rc < 0) {
            return rc;
        }
    }
    if (fs->type == FAT_TYPE_FAT12) {
        uint32_t v = (uint32_t)fat_fat_buf[off] |
                     ((uint32_t)fat_fat_buf[off + 1u] << 8);
        if (cluster & 1u) {
            v = (v & 0x000Fu) | ((val & 0x0FFFu) << 4);
        } else {
            v = (v & 0xF000u) | (val & 0x0FFFu);
        }
        fat_fat_buf[off] = (uint8_t)(v & 0xFFu);
        fat_fat_buf[off + 1u] = (uint8_t)((v >> 8) & 0xFFu);
    } else if (fs->type == FAT_TYPE_FAT16) {
        fat_fat_buf[off] = (uint8_t)(val & 0xFFu);
        fat_fat_buf[off + 1u] = (uint8_t)((val >> 8) & 0xFFu);
    } else {
        fat_fat_buf[off] = (uint8_t)(val & 0xFFu);
        fat_fat_buf[off + 1u] = (uint8_t)((val >> 8) & 0xFFu);
        fat_fat_buf[off + 2u] = (uint8_t)((val >> 16) & 0xFFu);
        fat_fat_buf[off + 3u] = (uint8_t)((val >> 24) & 0xFFu);
    }
    rc = fat_write_fat_sector_u(fs, sec);
    if (rc < 0) {
        return rc;
    }
    return straddle ? fat_write_straddle_u(fs, sec) : 0;
}

/* The cluster after CLUSTER in its chain: 0 where CLUSTER is the last of
 * it, and where the FAT names no cluster of this volume. */
static int fat_next_cluster_u(const struct fat_fs *fs, uint32_t cluster,
                              uint32_t *next_out) {
    *next_out = 0;
    if (cluster < 2u || cluster >= fs->total_clusters + 2u) {
        return 0;
    }
    uint32_t next;
    int rc = fat_entry_get_u(fs, cluster, &next);
    if (rc < 0) {
        return rc;
    }
    if (next >= 2u && next < fs->total_clusters + 2u) {
        *next_out = next;
    }
    return 0;
}

/* --- Clusters ------------------------------------------------------------- */

static uint32_t cluster_sector_u(const struct fat_fs *fs, uint32_t cluster) {
    return fs->first_data_sector + (cluster - 2u) * fs->sectors_per_cluster;
}

static uint32_t cluster_bytes_u(const struct fat_fs *fs) {
    return fs->sectors_per_cluster * fs->bytes_per_sector;
}

static uint32_t le32_u(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void set_le32_u(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* The FSInfo sector of a FAT32 read: what it says of the free clusters and
 * of where to look for one is kept right where it says anything. */
static int fat_read_fsinfo_u(struct fat_fs *fs) {
    if (fs->fsinfo_sector == 0u) {
        return 0;
    }
    int rc = fat_read_sector_u(fs, fs->fsinfo_sector, fat_boot_buf);
    if (rc < 0) {
        return rc;
    }
    /* The signature before the two words (0x61417272, "rraA") and the one
     * at the end of the sector (0xAA550000). */
    if (fat_boot_buf[484] != 0x72u || fat_boot_buf[485] != 0x72u ||
        fat_boot_buf[486] != 0x41u || fat_boot_buf[487] != 0x61u ||
        fat_boot_buf[510] != 0x55u || fat_boot_buf[511] != 0xAAu) {
        return 0;
    }
    uint32_t count = le32_u(fat_boot_buf + FSI_OFF_FREE_COUNT);
    uint32_t next = le32_u(fat_boot_buf + FSI_OFF_NEXT_FREE);
    if (count <= fs->total_clusters) {
        fs->free_known = true;
        fs->free_clusters = count;
    }
    if (next >= 2u && next < fs->total_clusters + 2u) {
        fs->next_free = next;
    }
    return 0;
}

/* One cluster more in use, or less, where DELTA says which: said in the
 * FSInfo sector of a FAT32.  The count is only written where the volume
 * kept one. */
static int fat_count_changed_u(struct fat_fs *fs, int delta) {
    if (fs->free_known) {
        fs->free_clusters = (uint32_t)((int32_t)fs->free_clusters + delta);
    }
    if (fs->fsinfo_sector == 0u || !fs->free_known) {
        return 0;
    }
    int rc = fat_read_sector_u(fs, fs->fsinfo_sector, fat_boot_buf);
    if (rc < 0) {
        return rc;
    }
    set_le32_u(fat_boot_buf + FSI_OFF_FREE_COUNT, fs->free_clusters);
    set_le32_u(fat_boot_buf + FSI_OFF_NEXT_FREE, fs->next_free);
    rc = fat_write_sector_u(fs, fs->fsinfo_sector, fat_boot_buf);
    if (rc < 0) {
        return rc;
    }
    if (fs->fsinfo_backup != 0u) {
        rc = fat_write_sector_u(fs, fs->fsinfo_backup, fat_boot_buf);
    }
    return rc;
}

/* A cluster nobody holds, marked as the end of a chain in every copy of the
 * FAT: its number, or 0 where the volume is full or the FAT could not be
 * read or written.  The search starts where the last one was found. */
static uint32_t fat_alloc_cluster_u(struct fat_fs *fs) {
    uint32_t last = fs->total_clusters + 2u;
    uint32_t start = (fs->next_free >= 2u && fs->next_free < last) ? fs->next_free : 2u;
    for (uint32_t n = 0; n < fs->total_clusters; n++) {
        uint32_t c = start + n;
        if (c >= last) {
            c -= fs->total_clusters;
        }
        uint32_t v;
        if (fat_entry_get_u(fs, c, &v) < 0) {
            return 0;
        }
        if (v != 0u) {
            continue;
        }
        if (fat_entry_set_u(fs, c, fat_eoc_u(fs)) < 0) {
            return 0;
        }
        fs->next_free = c + 1u;
        fat_count_changed_u(fs, -1);
        return c;
    }
    return 0;
}

/* Every cluster of the chain that begins at FIRST, given back to the volume */
static int fat_free_chain_u(struct fat_fs *fs, uint32_t first) {
    uint32_t cluster = first;
    for (uint32_t n = 0; n <= fs->total_clusters; n++) {
        if (cluster < 2u || cluster >= fs->total_clusters + 2u) {
            return 0;
        }
        uint32_t next;
        int rc = fat_entry_get_u(fs, cluster, &next);
        if (rc < 0) {
            return rc;
        }
        rc = fat_entry_set_u(fs, cluster, 0);
        if (rc < 0) {
            return rc;
        }
        if (cluster < fs->next_free) {
            fs->next_free = cluster;
        }
        fat_count_changed_u(fs, 1);
        if (next < 2u || next >= fs->total_clusters + 2u) {
            return 0;
        }
        cluster = next;
    }
    return 0;
}

static int fat_zero_cluster_u(const struct fat_fs *fs, uint32_t cluster) {
    for (uint32_t s = 0; s < fs->sectors_per_cluster; s++) {
        int rc = fat_write_sector_u(fs, cluster_sector_u(fs, cluster) + s, fat_zero_buf);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

/* --- File data ------------------------------------------------------------ */

/* Read up to `len` bytes of file data at `off` along a cluster chain,
 * zero-filling past the end of the chain.  `dst` must be kernel memory. */
static int fat_read_data_u(const struct fat_fs *fs, uint32_t first_cluster,
                           uint32_t off, uint8_t *dst, uint32_t len) {
    uint32_t cbytes = cluster_bytes_u(fs);
    uint32_t cluster = first_cluster;

    /* Skip to the cluster containing `off`. */
    uint32_t skip = off / cbytes;
    for (uint32_t i = 0; i < skip && cluster != 0u; i++) {
        int rc = fat_next_cluster_u(fs, cluster, &cluster);
        if (rc < 0) {
            return rc;
        }
    }

    uint32_t cpos = off % cbytes;
    uint32_t done = 0;
    while (done < len) {
        if (cluster == 0u) {
            memset(dst + done, 0, len - done); /* sparse/short chain tail */
            return 0;
        }
        uint32_t cstart = cluster_sector_u(fs, cluster) + cpos / fs->bytes_per_sector;
        uint32_t coff = cpos % fs->bytes_per_sector;
        uint32_t chunk = fs->bytes_per_sector - coff;
        if (chunk > len - done) {
            chunk = len - done;
        }
        uint32_t sdone = 0;
        while (sdone < chunk) {
            uint32_t sec = cstart + (coff + sdone) / fs->bytes_per_sector;
            uint32_t soff = (coff + sdone) % fs->bytes_per_sector;
            uint32_t schunk = fs->bytes_per_sector - soff;
            if (schunk > chunk - sdone) {
                schunk = chunk - sdone;
            }
            if (soff == 0 && schunk == fs->bytes_per_sector) {
                int rc = fat_read_sector_u(fs, sec, dst + done + sdone);
                if (rc < 0) {
                    return rc;
                }
            } else {
                int rc = fat_read_sector_u(fs, sec, fat_dir_buf);
                if (rc < 0) {
                    return rc;
                }
                memcpy(dst + done + sdone, fat_dir_buf + soff, schunk);
            }
            sdone += schunk;
        }

        done += chunk;
        cpos += chunk;
        if (cpos >= cbytes) {
            cpos = 0;
            int rc = fat_next_cluster_u(fs, cluster, &cluster);
            if (rc < 0) {
                return rc;
            }
        }
    }
    return 0;
}

/* LEN bytes at CPOS of one cluster: from SRC, or zeros where SRC is NULL.
 * Whole sectors go as they are, the rest through a sector read, changed in
 * part and written back: what lies beside the write in its sector stays. */
static int fat_write_in_cluster_u(const struct fat_fs *fs, uint32_t cluster,
                                  uint32_t cpos, const uint8_t *src, uint32_t len) {
    uint32_t sec = cluster_sector_u(fs, cluster) + cpos / fs->bytes_per_sector;
    uint32_t so = cpos % fs->bytes_per_sector;
    while (len > 0) {
        if (so == 0u && src != NULL) {
            /* whole sectors straight from the buffer, as many as go at once */
            uint32_t m = len / fs->bytes_per_sector;
            if (m > 0u) {
                int rc = blkdev_write(fs->dev, (uint64_t)sec, m, src);
                if (rc < 0) {
                    return rc;
                }
                src += m * fs->bytes_per_sector;
                len -= m * fs->bytes_per_sector;
                sec += m;
                continue;
            }
        }
        uint32_t n = fs->bytes_per_sector - so;
        if (n > len) {
            n = len;
        }
        int rc;
        if (so == 0u && n == fs->bytes_per_sector) {
            rc = fat_write_sector_u(fs, sec, (src != NULL) ? (const void *)src : (const void *)fat_zero_buf);
        } else {
            rc = fat_read_sector_u(fs, sec, fat_wr_buf);
            if (rc == 0) {
                if (src != NULL) {
                    memcpy(fat_wr_buf + so, src, n);
                } else {
                    memset(fat_wr_buf + so, 0, n);
                }
                rc = fat_write_sector_u(fs, sec, fat_wr_buf);
            }
        }
        if (rc < 0) {
            return rc;
        }
        if (src != NULL) {
            src += n;
        }
        len -= n;
        sec++;
        so = 0;
    }
    return 0;
}

/* --- Directories ---------------------------------------------------------- */

struct fat_dirent_k {
    uint32_t first_cluster;
    uint32_t size;
    uint8_t  attr;
    char     name[NAME_MAX];
};

/* A directory of the volume, and what the inode of a file keeps of where it
 * is (inode->fs_priv, kzalloc'd).  A directory is known by its first
 * cluster, or by IS_ROOT where it is the fixed root area of a FAT12/16. */
struct fat_inode_k {
    uint32_t first_cluster; /* 0 for the FAT12/16 fixed root area */
    bool     is_root;
    bool     is_dir;
    uint32_t size;
    /* Where the entry of the file is, where it has one: the directory
     * holding it, the index of the short entry in it, and the short name
     * that entry must still say for it to be this file's */
    bool     has_entry;
    uint32_t dir_cluster;
    bool     dir_is_root;
    uint32_t entry;
    uint8_t  short11[11];
};

/* The directory of CLUSTER, or the root where IS_ROOT, as a descriptor */
static void fat_dirref(struct fat_inode_k *out, uint32_t cluster, bool is_root) {
    memset(out, 0, sizeof(*out));
    out->first_cluster = cluster;
    out->is_root = is_root;
    out->is_dir = true;
}

static bool dir_is_root_fixed(const struct fat_fs *fs,
                              const struct fat_inode_k *dir) {
    return dir->is_root && fs->type != FAT_TYPE_FAT32;
}

static uint32_t dir_entry_capacity_u(const struct fat_fs *fs,
                                     const struct fat_inode_k *dir) {
    if (dir_is_root_fixed(fs, dir)) {
        return fs->root_entries;
    }
    /* Cluster-chain directories: bound the walk to what the chain can hold
     * even if it is not zero-terminated properly. */
    return fs->total_clusters * (fs->sectors_per_cluster *
                                 FAT_ENTRIES_PER_SECTOR);
}

static bool de_is_lfn(const uint8_t *de) {
    return (de[DE_OFF_ATTR] & (FAT_ATTR_RO | ATTR_HIDDEN | ATTR_SYSTEM |
                               FAT_ATTR_VOLUME)) == FAT_ATTR_LFN;
}

static bool de_is_dir(const uint8_t *de) {
    return (de[DE_OFF_ATTR] & FAT_ATTR_DIR) != 0u;
}

static bool de_is_free(const uint8_t *de) {
    return de[DE_OFF_NAME] == FAT_ENTRY_END || de[DE_OFF_NAME] == FAT_ENTRY_DELETED;
}

static uint32_t de_cluster(const uint8_t *de) {
    return (uint32_t)de[DE_OFF_CLUSTER_LO] |
           ((uint32_t)de[DE_OFF_CLUSTER_LO + 1u] << 8) |
           ((uint32_t)de[DE_OFF_CLUSTER_HI] << 16) |
           ((uint32_t)de[DE_OFF_CLUSTER_HI + 1u] << 24);
}

static void de_set_cluster(uint8_t *de, uint32_t c) {
    de[DE_OFF_CLUSTER_LO] = (uint8_t)(c & 0xFFu);
    de[DE_OFF_CLUSTER_LO + 1u] = (uint8_t)((c >> 8) & 0xFFu);
    de[DE_OFF_CLUSTER_HI] = (uint8_t)((c >> 16) & 0xFFu);
    de[DE_OFF_CLUSTER_HI + 1u] = (uint8_t)((c >> 24) & 0xFFu);
}

static uint32_t de_u16(const uint8_t *de, uint32_t off) {
    return (uint32_t)de[off] | ((uint32_t)de[off + 1u] << 8);
}

static void de_set_u16(uint8_t *de, uint32_t off, uint32_t v) {
    de[off] = (uint8_t)(v & 0xFFu);
    de[off + 1u] = (uint8_t)((v >> 8) & 0xFFu);
}

/* The sector holding the physical entry IDX of the directory DIR: 1 and its
 * number in *SECTOR, 0 where the chain of the directory ends before it. */
static int dir_entry_sector_u(const struct fat_fs *fs,
                              const struct fat_inode_k *dir, uint32_t idx,
                              uint32_t *sector) {
    if (dir_is_root_fixed(fs, dir)) {
        if (idx >= fs->root_entries) {
            return 0;
        }
        *sector = fs->reserved_sectors + fs->num_fats * fs->fat_size_sectors +
                  idx / FAT_ENTRIES_PER_SECTOR;
        return 1;
    }
    uint32_t per_cluster = fs->sectors_per_cluster * FAT_ENTRIES_PER_SECTOR;
    uint32_t cluster = dir->first_cluster;
    if (cluster < 2u) {
        return -EIO;
    }
    for (uint32_t i = 0; i < idx / per_cluster; i++) {
        int rc = fat_next_cluster_u(fs, cluster, &cluster);
        if (rc < 0) {
            return rc;
        }
        if (cluster == 0u) {
            return 0; /* end of chain: no such entry */
        }
    }
    *sector = cluster_sector_u(fs, cluster) +
              (idx % per_cluster) / FAT_ENTRIES_PER_SECTOR;
    return 1;
}

/* Physical entry `idx` -> 32 bytes, crossing sector/cluster boundaries. */
static int dir_read_entry_u(const struct fat_fs *fs,
                            const struct fat_inode_k *dir, uint32_t idx,
                            uint8_t *out /* 32 bytes */) {
    uint32_t sec;
    int rc = dir_entry_sector_u(fs, dir, idx, &sec);
    if (rc <= 0) {
        return rc;
    }
    rc = fat_read_sector_u(fs, sec, fat_dir_buf);
    if (rc < 0) {
        return rc;
    }
    memcpy(out, fat_dir_buf + (idx % FAT_ENTRIES_PER_SECTOR) * 32u, 32);
    return 1;
}

/* Physical entry `idx` overwritten with the 32 bytes of DE, the rest of its
 * sector as it was. */
static int dir_write_entry_u(const struct fat_fs *fs,
                             const struct fat_inode_k *dir, uint32_t idx,
                             const uint8_t *de) {
    uint32_t sec;
    int rc = dir_entry_sector_u(fs, dir, idx, &sec);
    if (rc <= 0) {
        return (rc < 0) ? rc : -EIO;
    }
    rc = fat_read_sector_u(fs, sec, fat_wr_buf);
    if (rc < 0) {
        return rc;
    }
    memcpy(fat_wr_buf + (idx % FAT_ENTRIES_PER_SECTOR) * 32u, de, 32);
    return fat_write_sector_u(fs, sec, fat_wr_buf);
}

static uint8_t lfn_checksum(const uint8_t *short_name /* 11 bytes */) {
    uint8_t sum = 0;
    for (uint32_t i = 0; i < 11u; i++) {
        sum = (uint8_t)(((sum << 7) | (sum >> 1)) + short_name[i]);
    }
    return sum;
}

/* UTF-16LE name field fragment -> ASCII into fat_lfn_buf at the offset of
 * its sequence number (fragment `seq` holds characters (seq-1)*13..seq*13).
 * An LFN entry carries 13 characters in three fields: name1 at bytes 1..10,
 * name2 at 14..25 and name3 at 28..31; the other bytes are attr, type,
 * checksum and cluster. */
static void lfn_append_entry(const uint8_t *de, uint32_t seq, size_t *len) {
    size_t base = (size_t)(seq - 1u) * 13u;

    for (uint32_t k = 0; k < 13u; k++) {
        /* Walk 13 UTF-16 code units across the three interleaved fields. */
        uint32_t byte = k * 2u;
        const uint8_t *q;
        uint32_t off;
        if (byte < 10u) {
            q = de + 1;
            off = byte;
        } else if (byte < 22u) {
            q = de + 14;
            off = byte - 10u;
        } else {
            q = de + 28;
            off = byte - 22u;
        }
        uint16_t ch = (uint16_t)(q[off] | ((uint16_t)q[off + 1u] << 8));
        if (ch == 0xFFFFu || ch == 0x0000u) {
            continue; /* padding / terminator: leave NUL */
        }
        size_t pos = base + k;
        if (pos + 1u < sizeof(fat_lfn_buf)) {
            fat_lfn_buf[pos] = (ch >= 0x20u && ch < 0x7Fu) ? (char)ch : '?';
            if (pos + 1u > *len) {
                *len = pos + 1u;
            }
        }
    }
}

static void short_name_to_str(const uint8_t *de, char *out, size_t outsz) {
    uint8_t ntres = de[DE_OFF_NTRES];
    char base[9];
    char ext[4];
    memcpy(base, de + 0, 8);
    base[8] = '\0';
    memcpy(ext, de + 8, 3);
    ext[3] = '\0';
    for (uint32_t i = 0; i < 8u && base[i] != ' '; i++) {
        char c = base[i];
        if (ntres & 0x08u) {
            c = (char)((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
        }
        out[i] = c;
        out[i + 1] = '\0';
    }
    size_t blen = strnlen(out, outsz);
    if (ext[0] != ' ') {
        if (blen + 1u < outsz) {
            out[blen++] = '.';
            out[blen] = '\0';
        }
        for (uint32_t i = 0; i < 3u && ext[i] != ' '; i++) {
            if (blen + 1u >= outsz) {
                break;
            }
            char c = ext[i];
            if (ntres & 0x10u) {
                c = (char)((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
            }
            out[blen++] = c;
            out[blen] = '\0';
        }
    }
}

static bool name_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* Get the next *visible* directory entry (skipping deleted entries, volume
 * labels and long-name filler) starting the physical scan at *scan_idx.
 * Assembles the VFAT long name when valid.  Returns 1 and advances
 * *scan_idx past the consumed entry (so the short entry is the one before
 * it), 0 at the end, negative on I/O error. */
static int dir_next_entry_u(const struct fat_fs *fs,
                            const struct fat_inode_k *dir,
                            uint32_t *scan_idx, struct fat_dirent_k *out) {
    uint8_t de[32];
    uint32_t idx = *scan_idx;
    uint32_t capacity = dir_entry_capacity_u(fs, dir);
    /* LFN assembly state: fragments are stored highest-sequence-first
     * (seq N, N-1, ..., 1|0x40 immediately before the short entry), so each
     * fragment is written at its (seq-1)*13 offset in a buffer cleared
     * whenever the checksum changes or a new name starts. */
    uint8_t lfn_cksum = 0;
    bool lfn_any = false; /* slots of a long name are being collected */
    bool lfn_started = false;
    size_t lfn_len = 0;

    while (idx < capacity) {
        int rc = dir_read_entry_u(fs, dir, idx, de);
        if (rc < 0) {
            return rc;
        }
        if (rc == 0) {
            return 0;
        }
        if (de[DE_OFF_NAME] == FAT_ENTRY_END) {
            return 0; /* no more entries */
        }
        if (de[DE_OFF_NAME] == FAT_ENTRY_DELETED) {
            idx++;
            lfn_any = false;
            lfn_started = false;
            continue;
        }
        uint8_t attr = de[DE_OFF_ATTR];
        if ((attr & (FAT_ATTR_RO | ATTR_HIDDEN | ATTR_SYSTEM |
                     FAT_ATTR_VOLUME)) == FAT_ATTR_LFN) {
            uint8_t seq = de[DE_OFF_NAME] & 0x1Fu;
            uint8_t cks = de[13];
            if (!lfn_any || cks != lfn_cksum) {
                /* A long name begins: nothing was being collected, or the
                 * slots are those of another short entry, which has a
                 * checksum of its own */
                memset(fat_lfn_buf, 0, sizeof(fat_lfn_buf));
                lfn_len = 0;
                lfn_started = false;
                lfn_cksum = cks;
                lfn_any = true;
            }
            if (de[DE_OFF_NAME] & FAT_LFN_LAST) {
                lfn_started = true; /* seq 1: first characters of the name */
            }
            if (seq >= 1u) {
                lfn_append_entry(de, seq, &lfn_len);
            }
            idx++;
            continue;
        }
        if (attr & FAT_ATTR_VOLUME) {
            idx++;
            continue;
        }
        /* "." and ".." of subdirectories are not exposed through readdir */
        if (de[DE_OFF_NAME] == '.' && (de[1] == ' ' ||
            (de[1] == '.' && de[2] == ' '))) {
            idx++;
            continue;
        }

        /* Short entry: materialise the name (LFN wins if checksum matches). */
        uint8_t csum = lfn_checksum(de + DE_OFF_NAME);
        if (lfn_any && lfn_started && csum == lfn_cksum && lfn_len > 0) {
            /* fat_lfn_buf is memset-clean beyond lfn_len. */
            strncpy(out->name, fat_lfn_buf, sizeof(out->name) - 1);
            out->name[sizeof(out->name) - 1] = '\0';
        } else {
            short_name_to_str(de, out->name, sizeof(out->name));
        }
        lfn_any = false;
        lfn_started = false;
        out->attr = attr;
        out->size = le32_u(de + DE_OFF_SIZE);
        out->first_cluster = de_cluster(de);
        if (out->first_cluster >= fs->total_clusters + 2u) {
            out->first_cluster = 0; /* corrupt; treat as empty file */
            out->size = 0;
        }
        idx++; /* past this entry (LFN fragments precede it) */
        *scan_idx = idx;
        return 1;
    }
    return 0;
}

/* The sectors of a directory, one at a time, each read into fat_dir_buf: a
 * scan says where the one in the buffer is. */
struct fat_dirscan {
    struct fat_inode_k dir;
    bool     started;
    uint32_t cluster;     /* the cluster whose sectors are being read */
    uint32_t in_cluster;  /* the sector within it, or within the fixed root area */
    uint32_t index;       /* the entry index of the first entry of the sector */
    uint32_t sector;      /* the volume sector in fat_dir_buf */
    uint32_t count;       /* sectors read so far */
};

/* The next sector of the directory in fat_dir_buf: 1, or 0 after the last
 * of it.  What is in the buffer is looked at before the next call. */
static int fat_dirscan_next_u(const struct fat_fs *fs, struct fat_dirscan *s) {
    if (!s->started) {
        s->started = true;
        s->in_cluster = 0;
        s->index = 0;
        s->count = 0;
        s->cluster = s->dir.first_cluster;
    } else {
        s->in_cluster++;
        s->index += FAT_ENTRIES_PER_SECTOR;
    }
    if (dir_is_root_fixed(fs, &s->dir)) {
        if (s->in_cluster >= fs->root_dir_sectors) {
            return 0;
        }
        s->sector = fs->reserved_sectors + fs->num_fats * fs->fat_size_sectors +
                    s->in_cluster;
    } else {
        if (s->cluster < 2u) {
            return -EIO;
        }
        if (s->in_cluster >= fs->sectors_per_cluster) {
            uint32_t next;
            int rc = fat_next_cluster_u(fs, s->cluster, &next);
            if (rc < 0) {
                return rc;
            }
            if (next == 0u) {
                return 0;
            }
            s->cluster = next;
            s->in_cluster = 0;
        }
        s->sector = cluster_sector_u(fs, s->cluster) + s->in_cluster;
    }
    s->count++;
    int rc = fat_read_sector_u(fs, s->sector, fat_dir_buf);
    return (rc < 0) ? rc : 1;
}

/* The chain of the directory DIR, K clusters longer: each written with
 * zeros before it is linked, so that a cluster cut short between the two is
 * lost and is never read as entries.  The fixed root of a FAT12/16 is as
 * long as it is. */
static int fat_dir_extend_u(struct fat_fs *fs, const struct fat_inode_k *dir,
                            uint32_t k) {
    if (dir_is_root_fixed(fs, dir)) {
        return -ENOSPC;
    }
    uint32_t cluster = dir->first_cluster;
    if (cluster < 2u) {
        return -EIO;
    }
    for (;;) {
        uint32_t next;
        int rc = fat_next_cluster_u(fs, cluster, &next);
        if (rc < 0) {
            return rc;
        }
        if (next == 0u) {
            break;
        }
        cluster = next;
    }
    for (uint32_t i = 0; i < k; i++) {
        uint32_t c = fat_alloc_cluster_u(fs);
        if (c == 0u) {
            return -ENOSPC;
        }
        int rc = fat_zero_cluster_u(fs, c);
        if (rc < 0) {
            return rc;
        }
        rc = fat_entry_set_u(fs, cluster, c);
        if (rc < 0) {
            return rc;
        }
        cluster = c;
    }
    return 0;
}

/* Where NEED entries in a row go in the directory DIR: entries that are
 * free, which are those marked deleted and, from the first that ends the
 * directory, every one after it.  A directory in clusters that is too short
 * is made longer.  The index of the first of them in *IDX. */
static int fat_dir_free_u(struct fat_fs *fs, const struct fat_inode_k *dir,
                          uint32_t need, uint32_t *idx) {
    struct fat_dirscan s;
    memset(&s, 0, sizeof(s));
    s.dir = *dir;
    bool in_run = false;
    bool ended = false;
    uint32_t run = 0;
    int rc;
    while ((rc = fat_dirscan_next_u(fs, &s)) == 1) {
        for (uint32_t i = 0; i < FAT_ENTRIES_PER_SECTOR; i++) {
            if (ended) {
                continue; /* nothing follows the end of a directory */
            }
            uint8_t first = fat_dir_buf[i * 32u];
            if (first == FAT_ENTRY_END) {
                ended = true;
            }
            if (first == FAT_ENTRY_END || first == FAT_ENTRY_DELETED) {
                if (!in_run) {
                    in_run = true;
                    run = s.index + i;
                }
            } else {
                in_run = false;
            }
        }
    }
    if (rc < 0) {
        return rc;
    }
    uint32_t total = s.count * FAT_ENTRIES_PER_SECTOR;
    if (!in_run) {
        run = total; /* used to its end: the first new entry goes after the last */
    }
    uint32_t have = total - run;
    if (have < need) {
        uint32_t per_cluster = fs->sectors_per_cluster * FAT_ENTRIES_PER_SECTOR;
        rc = fat_dir_extend_u(fs, dir, (need - have + per_cluster - 1u) / per_cluster);
        if (rc < 0) {
            return rc;
        }
    }
    *idx = run;
    return 0;
}

/* Whether the directory DIR has a short name SHORT11 in an entry of its own */
static bool fat_dir_has_short_u(const struct fat_fs *fs, const struct fat_inode_k *dir,
                                const uint8_t *short11) {
    struct fat_dirscan s;
    memset(&s, 0, sizeof(s));
    s.dir = *dir;
    while (fat_dirscan_next_u(fs, &s) == 1) {
        for (uint32_t i = 0; i < FAT_ENTRIES_PER_SECTOR; i++) {
            const uint8_t *de = fat_dir_buf + i * 32u;
            if (de_is_free(de) || de_is_lfn(de) || (de[DE_OFF_ATTR] & FAT_ATTR_VOLUME)) {
                continue;
            }
            if (memcmp(de, short11, 11) == 0) {
                return true;
            }
        }
    }
    return false;
}

/* COUNT entries of fat_new_ents, from the one at IDX of the directory DIR:
 * the slots of the long name first, the short entry last. */
static int fat_dir_put_u(struct fat_fs *fs, const struct fat_inode_k *dir,
                         uint32_t idx, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        int rc = dir_write_entry_u(fs, dir, idx + i, fat_new_ents + i * 32u);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

/* The entries of what is at IDX of the directory DIR, its short entry and
 * the slots of its long name before it, marked deleted: the short entry
 * first, for without it the slots are nothing to a reader. */
static int fat_dir_delete_u(struct fat_fs *fs, const struct fat_inode_k *dir,
                            uint32_t idx) {
    uint8_t de[32];
    int rc = dir_read_entry_u(fs, dir, idx, de);
    if (rc != 1) {
        return (rc < 0) ? rc : -EIO;
    }
    uint8_t sum = lfn_checksum(de); /* of the name as it is, before it goes */
    de[DE_OFF_NAME] = FAT_ENTRY_DELETED;
    rc = dir_write_entry_u(fs, dir, idx, de);
    if (rc < 0) {
        return rc;
    }
    while (idx > 0u) {
        idx--;
        rc = dir_read_entry_u(fs, dir, idx, de);
        if (rc != 1) {
            break;
        }
        /* Only the slots of this name: they carry the sum of this short
         * name, and those of another name before them do not. */
        if (!de_is_lfn(de) || de[13] != sum) {
            break;
        }
        de[DE_OFF_NAME] = FAT_ENTRY_DELETED;
        rc = dir_write_entry_u(fs, dir, idx, de);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

/* --- Time, as a directory entry keeps it: the day since 1980 and the
 * seconds in two-second ticks.  The clock of the machine is UTC here. ----- */

static const uint8_t fat_month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

static bool fat_leap_year(uint32_t year) {
    return (year % 4u == 0u && year % 100u != 0u) || year % 400u == 0u;
}

static uint32_t fat_days_in(uint32_t year, uint32_t month) {
    uint32_t days = fat_month_days[month - 1u];
    if (month == 2u && fat_leap_year(year)) {
        days++;
    }
    return days;
}

/* Nanoseconds since the epoch as the date and the time of an entry.  A time
 * before 1980, which is what the clock of a machine without one of its own
 * says, is the first of January of 1980. */
static void fat_dos_of(uint64_t ns, uint16_t *ddate, uint16_t *dtime) {
    uint64_t secs = ns / 1000000000UL;
    uint64_t days = secs / 86400u;
    uint32_t rem = (uint32_t)(secs % 86400u);
    uint32_t year = 1970u;
    while (days >= (fat_leap_year(year) ? 366u : 365u)) {
        days -= fat_leap_year(year) ? 366u : 365u;
        year++;
    }
    if (year < 1980u || year > 2107u) {
        *ddate = 0x0021u;
        *dtime = 0u;
        return;
    }
    uint32_t month = 1u;
    while (days >= fat_days_in(year, month)) {
        days -= fat_days_in(year, month);
        month++;
    }
    *ddate = (uint16_t)(((year - 1980u) << 9) | (month << 5) | (days + 1u));
    *dtime = (uint16_t)(((rem / 3600u) << 11) | (((rem / 60u) % 60u) << 5) |
                       ((rem % 60u) / 2u));
}

/* The time of a directory entry in nanoseconds since the epoch, 0 where the
 * entry says no date */
static uint64_t fat_dos_to_ns(uint16_t ddate, uint16_t dtime) {
    uint32_t year = 1980u + ((uint32_t)ddate >> 9);
    uint32_t month = ((uint32_t)ddate >> 5) & 15u;
    uint32_t day = (uint32_t)ddate & 31u;
    if (month < 1u || month > 12u || day < 1u || day > fat_days_in(year, month)) {
        return 0;
    }
    uint64_t days = 0;
    for (uint32_t y = 1970u; y < year; y++) {
        days += fat_leap_year(y) ? 366u : 365u;
    }
    for (uint32_t m = 1u; m < month; m++) {
        days += fat_days_in(year, m);
    }
    uint64_t secs = (days + day - 1u) * 86400u + ((uint64_t)dtime >> 11) * 3600u +
                    ((((uint64_t)dtime >> 5) & 63u) * 60u) + ((uint64_t)dtime & 31u) * 2u;
    return secs * 1000000000UL;
}

static void fat_dos_now(uint16_t *ddate, uint16_t *dtime) {
    fat_dos_of(timer_walltime_ns(), ddate, dtime);
}

/* --- Names ---------------------------------------------------------------- */

static bool fat_char_83(char c) {
    if (c == '\0') {
        return false;
    }
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
        return true;
    }
    return strchr("!#$%&()@^_`{}~-", c) != NULL;
}

static char fat_upper(char c) {
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

/* NAME as a short name where it is one: at most eight letters and, after
 * one point, at most three, in the letters a short name has.  The 11 bytes
 * of it in SHORT11, and the bits saying which half of it is lower case in
 * NAME.  A half with capitals and small letters both keeps its case only in
 * a long name, and is no short name here. */
static bool fat_name_83(const char *name, uint8_t *short11, uint8_t *ntres) {
    const char *dot = strchr(name, '.');
    size_t blen = (dot != NULL) ? (size_t)(dot - name) : strlen(name);
    const char *ext = (dot != NULL) ? dot + 1 : "";
    size_t elen = strlen(ext);
    if (blen == 0u || blen > 8u || elen > 3u || (dot != NULL && elen == 0u) ||
        (elen > 0u && strchr(ext, '.') != NULL)) {
        return false;
    }
    memset(short11, ' ', 11);
    bool base_upper = false;
    bool base_lower = false;
    bool ext_upper = false;
    bool ext_lower = false;
    for (size_t i = 0; i < blen; i++) {
        char c = name[i];
        if (c >= 'a' && c <= 'z') {
            base_lower = true;
        } else if (c >= 'A' && c <= 'Z') {
            base_upper = true;
        }
        c = fat_upper(c);
        if (!fat_char_83(c)) {
            return false;
        }
        short11[i] = (uint8_t)c;
    }
    for (size_t i = 0; i < elen; i++) {
        char c = ext[i];
        if (c >= 'a' && c <= 'z') {
            ext_lower = true;
        } else if (c >= 'A' && c <= 'Z') {
            ext_upper = true;
        }
        c = fat_upper(c);
        if (!fat_char_83(c)) {
            return false;
        }
        short11[8u + i] = (uint8_t)c;
    }
    if ((base_upper && base_lower) || (ext_upper && ext_lower)) {
        return false;
    }
    *ntres = (uint8_t)((base_lower ? FAT_NTRES_BASE_LOWER : 0u) |
                       (ext_lower ? FAT_NTRES_EXT_LOWER : 0u));
    return true;
}

/* The short name a long one goes under: the first letters of its name and
 * of its extension as capitals, with ~ and the first number with which no
 * entry of the directory DIR has them yet. */
static int fat_alias_u(const struct fat_fs *fs, const struct fat_inode_k *dir,
                       const char *name, uint8_t *short11) {
    const char *start = name;
    while (*start == '.') {
        start++; /* the periods a name begins with are no part of a short name */
    }
    const char *last_dot = NULL;
    for (const char *p = start; *p != '\0'; p++) {
        if (*p == '.') {
            last_dot = p;
        }
    }
    char base[8];
    char ext[3];
    uint32_t blen = 0;
    uint32_t elen = 0;
    for (const char *p = start; p != last_dot && *p != '\0'; p++) {
        char c = fat_upper(*p);
        if (c == ' ') {
            continue;
        }
        if (!fat_char_83(c)) {
            c = '_';
        }
        if (blen < 8u) {
            base[blen++] = c;
        }
    }
    for (const char *p = (last_dot != NULL) ? last_dot + 1 : start + strlen(start);
         *p != '\0'; p++) {
        char c = fat_upper(*p);
        if (c == ' ') {
            continue;
        }
        if (!fat_char_83(c)) {
            c = '_';
        }
        if (elen < 3u) {
            ext[elen++] = c;
        }
    }
    if (blen == 0u) {
        base[blen++] = '_';
    }
    for (uint32_t n = 1u; n < 100000u; n++) {
        char digits[5];
        uint32_t nd = 0;
        for (uint32_t v = n; v > 0u; v /= 10u) {
            digits[nd++] = (char)('0' + (v % 10u));
        }
        uint32_t keep = 8u - 1u - nd; /* the letters that go before the ~ */
        uint32_t letters = (blen < keep) ? blen : keep;
        memset(short11, ' ', 11);
        memcpy(short11, base, letters);
        uint32_t pos = letters;
        short11[pos++] = '~';
        while (nd > 0u) {
            short11[pos++] = digits[--nd];
        }
        for (uint32_t i = 0; i < elen; i++) {
            short11[8u + i] = (uint8_t)ext[i];
        }
        if (!fat_dir_has_short_u(fs, dir, short11)) {
            return 0;
        }
    }
    return -ENOSPC;
}

/* The directory entries of a file or a directory called NAME, holding
 * CLUSTER and SIZE and last written at the time DDATE and DTIME say: in
 * fat_new_ents, the slots of its long file name first where the name has
 * one, and its short entry last.  How many they are, and the short name in
 * SHORT11; a negative error.  DIR is the directory they go into, which the
 * short name of a long one must not be in yet. */
static int fat_make_entries_u(const struct fat_fs *fs, const struct fat_inode_k *dir,
                              const char *name, uint8_t attr, uint32_t cluster, uint32_t size,
                              uint16_t ddate, uint16_t dtime, uint8_t *short11) {
    size_t len = strlen(name);
    if (len == 0u || len >= NAME_MAX) {
        return -ENAMETOOLONG;
    }
    for (const char *p = name; *p != '\0'; p++) {
        if (*p == '/' || (uint8_t)*p < 0x20u) {
            return -EINVAL;
        }
    }
    uint32_t nlfn = 0;
    uint8_t ntres = 0;
    if (!fat_name_83(name, short11, &ntres)) {
        int rc = fat_alias_u(fs, dir, name, short11);
        if (rc < 0) {
            return rc;
        }
        ntres = 0;
        nlfn = ((uint32_t)len + FAT_LFN_MAX) / FAT_LFN_MAX; /* room for the end of the name too */
    }
    uint32_t count = nlfn + 1u;
    if (count > FAT_NEW_ENTS_MAX) {
        return -ENAMETOOLONG;
    }

    uint8_t *se = fat_new_ents + nlfn * 32u;
    memset(se, 0, 32);
    memcpy(se, short11, 11);
    se[DE_OFF_ATTR] = attr;
    se[DE_OFF_NTRES] = ntres;
    uint16_t now_date, now_time;
    fat_dos_now(&now_date, &now_time);
    de_set_u16(se, DE_OFF_CRT_TIME, now_time);
    de_set_u16(se, DE_OFF_CRT_DATE, now_date);
    de_set_u16(se, DE_OFF_ACC_DATE, ddate);
    de_set_u16(se, DE_OFF_WRT_TIME, dtime);
    de_set_u16(se, DE_OFF_WRT_DATE, ddate);
    de_set_cluster(se, cluster);
    set_le32_u(se + DE_OFF_SIZE, size);

    /* The slots of the long name, the last of them first, each with the sum
     * of the short name; the name in UTF-16, then its end, then 0xFFFF. */
    uint8_t sum = lfn_checksum(short11);
    for (uint32_t i = 1u; i <= nlfn; i++) {
        uint8_t *e = fat_new_ents + (nlfn - i) * 32u;
        memset(e, 0, 32);
        e[DE_OFF_NAME] = (uint8_t)(i | ((i == nlfn) ? FAT_LFN_LAST : 0u));
        e[DE_OFF_ATTR] = FAT_ATTR_LFN;
        e[13] = sum;
        for (uint32_t k = 0; k < FAT_LFN_MAX; k++) {
            uint32_t pos = (i - 1u) * FAT_LFN_MAX + k;
            uint16_t ch = 0xFFFFu;
            if (pos < len) {
                ch = (uint16_t)(uint8_t)name[pos];
            } else if (pos == len) {
                ch = 0x0000u;
            }
            uint32_t byte = k * 2u;
            uint8_t *q;
            uint32_t off;
            if (byte < 10u) {
                q = e + 1;
                off = byte;
            } else if (byte < 22u) {
                q = e + 14;
                off = byte - 10u;
            } else {
                q = e + 28;
                off = byte - 22u;
            }
            q[off] = (uint8_t)(ch & 0xFFu);
            q[off + 1u] = (uint8_t)(ch >> 8);
        }
    }
    return (int)count;
}

/* --- Inodes --------------------------------------------------------------- */

/* An inode of the mount MNT for the file of RELPATH, with nothing known of
 * the file yet.  The name of the file is the last of its path, or "boot"
 * for the root of the mount. */
static struct inode *fat_inode_alloc(struct vfs_mount *mnt, const char *relpath) {
    struct fat_inode_k *ki = (struct fat_inode_k *)kzalloc(sizeof(*ki));
    if (!ki) {
        return NULL;
    }
    struct inode *in = (struct inode *)kzalloc(sizeof(*in));
    if (!in) {
        kfree(ki);
        return NULL;
    }
    in->refcnt = 1;
    in->ephemeral = true;
    in->mount = mnt;
    in->fs_priv = ki;

    const char *base = "boot";
    if (relpath && relpath[0] != '\0') {
        base = relpath;
        for (const char *p = relpath; *p; p++) {
            if (*p == '/' && p[1] != '\0') {
                base = p + 1;
            }
        }
    }
    strncpy(in->name, base, NAME_MAX - 1);
    in->name[NAME_MAX - 1] = '\0';
    return in;
}

/* The inode of the root of the volume */
static int fat_root_inode(struct vfs_mount *mnt, const char *relpath, struct inode **out) {
    struct inode *in = fat_inode_alloc(mnt, relpath);
    if (!in) {
        return -ENOMEM;
    }
    fat_dirref((struct fat_inode_k *)in->fs_priv, fat_state.root_cluster, true);
    in->ino = 1;
    in->type = FT_DIR;
    in->size = 0;
    in->mode = 0755;
    *out = in;
    return 0;
}

/* The inode of the file whose short entry is entry ENTRY of the directory
 * DIR, the 32 bytes of it in DE.  A file says no permission bits on a FAT,
 * and is 0644 where it can be written and 0444 where the entry says read
 * only; a directory is 0755. */
static struct inode *fat_inode_of(struct vfs_mount *mnt, const char *relpath,
                                  const struct fat_inode_k *dir, uint32_t entry,
                                  const uint8_t *de) {
    struct inode *in = fat_inode_alloc(mnt, relpath);
    if (!in) {
        return NULL;
    }
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    ki->is_dir = de_is_dir(de);
    ki->first_cluster = de_cluster(de);
    if (ki->first_cluster >= fat_state.total_clusters + 2u) {
        ki->first_cluster = 0; /* corrupt; an empty file */
    }
    ki->size = ki->is_dir ? 0u : le32_u(de + DE_OFF_SIZE);
    ki->has_entry = true;
    ki->dir_cluster = dir->first_cluster;
    ki->dir_is_root = dir->is_root;
    ki->entry = entry;
    memcpy(ki->short11, de, 11);
    in->ino = ki->first_cluster ? ki->first_cluster : 1u;
    in->type = ki->is_dir ? FT_DIR : FT_FILE;
    in->size = ki->size;
    in->mode = ki->is_dir ? 0755 : ((de[DE_OFF_ATTR] & FAT_ATTR_RO) ? 0444 : 0644);
    in->mtime_ns = fat_dos_to_ns((uint16_t)de_u16(de, DE_OFF_WRT_DATE),
                                 (uint16_t)de_u16(de, DE_OFF_WRT_TIME));
    return in;
}

/* The directory the file IN is in, as one to read again */
static void fat_dir_of(const struct fat_inode_k *ki, struct fat_inode_k *out) {
    fat_dirref(out, ki->dir_cluster, ki->dir_is_root);
}

/* --- Walking the volume --------------------------------------------------- */

/* PATH in the volume, a name at a time from the root: 1 where it names
 * something, and then the directory holding it is in DIR_OUT, the index of
 * its short entry in that directory in ENTRY_OUT, what the entry says in
 * OUT, and the thing itself as a directory descriptor in AT_OUT (a file
 * too, with IS_DIR false).  0 where PATH is the root itself, which is in
 * DIR_OUT then.  -ENOENT where a name of the path is none, -ENOTDIR where
 * one that must be a directory is not. */
static int fat_walk_u(const struct fat_fs *fs, const char *path,
                      struct fat_inode_k *dir_out, uint32_t *entry_out,
                      struct fat_dirent_k *out, struct fat_inode_k *at_out) {
    struct fat_inode_k here;
    fat_dirref(&here, fs->root_cluster, true);
    struct fat_dirent_k cur;
    const char *p = path;
    bool found_any = false;
    while (*p != '\0') {
        /* Extract the next path component. */
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        size_t n = 0;
        while (p[n] != '\0' && p[n] != '/') {
            n++;
        }
        char comp[NAME_MAX];
        if (n >= sizeof(comp)) {
            return -ENAMETOOLONG;
        }
        memcpy(comp, p, n);
        comp[n] = '\0';
        p += n;

        if (!here.is_dir) {
            return -ENOTDIR;
        }
        uint32_t idx = 0;
        bool found = false;
        for (;;) {
            int rc = dir_next_entry_u(fs, &here, &idx, &cur);
            if (rc < 0) {
                return rc;
            }
            if (rc == 0) {
                break;
            }
            if (name_eq_ci(cur.name, comp)) {
                found = true;
                break;
            }
        }
        if (!found) {
            return -ENOENT;
        }
        *dir_out = here;
        *entry_out = idx - 1u; /* the short entry is the one the walk stopped after */
        *out = cur;
        found_any = true;
        fat_dirref(&here, cur.first_cluster, false);
        here.is_dir = (cur.attr & FAT_ATTR_DIR) != 0u;
        here.size = cur.size;
    }
    if (!found_any) {
        *dir_out = here;
        return 0;
    }
    *at_out = here;
    return 1;
}

/* The directory PATH names, the root where PATH is empty */
static int fat_walk_dir_u(const struct fat_fs *fs, const char *path, struct fat_inode_k *dir_out) {
    struct fat_inode_k at;
    uint32_t entry;
    struct fat_dirent_k cur;
    int rc = fat_walk_u(fs, path, dir_out, &entry, &cur, &at);
    if (rc < 0) {
        return rc;
    }
    if (rc == 1) {
        if (!at.is_dir) {
            return -ENOTDIR;
        }
        *dir_out = at;
    }
    return 0;
}

/* RELPATH split into the path of the directory it is in and its own name */
static int fat_split_u(const char *relpath, char *parent, char *leaf) {
    const char *slash = NULL;
    for (const char *p = relpath; *p != '\0'; p++) {
        if (*p == '/') {
            slash = p;
        }
    }
    size_t n = (slash != NULL) ? (size_t)(slash - relpath) : 0u;
    if (n >= PATH_MAX) {
        return -ENAMETOOLONG;
    }
    memcpy(parent, relpath, n);
    parent[n] = '\0';
    const char *name = (slash != NULL) ? slash + 1 : relpath;
    size_t len = strlen(name);
    if (len == 0u || len >= NAME_MAX) {
        return -ENAMETOOLONG;
    }
    if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
        return -EINVAL;
    }
    memcpy(leaf, name, len + 1u);
    return 0;
}

/* --- What the directory says of a file ------------------------------------ */

/* The entry of the file IN read again.  An inode is made for each lookup,
 * and two descriptors may hold one each, so what another wrote is known
 * from the directory and not from the inode.  The entry is read where the
 * inode remembers it; where that is no longer this file's, because the file
 * was renamed (the kernel's inode knows its new path) or was deleted and
 * its place taken by another, it is looked up by that path again.  A file
 * whose entry is gone, or that was unlinked, is empty: what it held went
 * back to the volume when its name did. */
static int fat_refresh_u(struct fat_fs *fs, struct inode *in) {
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    if (!ki->has_entry) {
        return 0;
    }
    if (in->unlinked) {
        ki->first_cluster = 0;
        ki->size = 0;
        in->size = 0;
        return 0;
    }
    uint8_t de[32];
    struct fat_inode_k dir;
    fat_dir_of(ki, &dir);
    int rc = dir_read_entry_u(fs, &dir, ki->entry, de);
    if (rc < 0) {
        return rc;
    }
    bool same = rc == 1 && memcmp(de, ki->short11, 11) == 0 &&
                de_is_dir(de) == ki->is_dir &&
                (ki->first_cluster == 0u || de_cluster(de) == ki->first_cluster);
    if (!same && in->relpath != NULL) {
        struct fat_inode_k ndir;
        struct fat_inode_k at;
        uint32_t nentry;
        struct fat_dirent_k cur;
        if (fat_walk_u(fs, in->relpath, &ndir, &nentry, &cur, &at) == 1) {
            rc = dir_read_entry_u(fs, &ndir, nentry, de);
            if (rc == 1) {
                ki->dir_cluster = ndir.first_cluster;
                ki->dir_is_root = ndir.is_root;
                ki->entry = nentry;
                memcpy(ki->short11, de, 11);
                same = true;
            }
        }
    }
    if (rc < 0) {
        return rc;
    }
    if (!same) {
        ki->first_cluster = 0;
        ki->size = 0;
        in->size = 0;
        return 0;
    }
    ki->first_cluster = de_cluster(de);
    if (ki->first_cluster >= fs->total_clusters + 2u) {
        ki->first_cluster = 0;
    }
    ki->size = de_is_dir(de) ? 0u : le32_u(de + DE_OFF_SIZE);
    in->size = ki->size;
    in->mtime_ns = fat_dos_to_ns((uint16_t)de_u16(de, DE_OFF_WRT_DATE),
                                 (uint16_t)de_u16(de, DE_OFF_WRT_TIME));
    return 0;
}

/* The entry of the file IN written as its inode knows the file: its first
 * cluster and its size, and where WROTE says it was written to, the time of
 * that.  (fat_refresh_u has been called.) */
static int fat_entry_update_u(struct fat_fs *fs, struct inode *in, bool wrote) {
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    if (!ki->has_entry) {
        return 0;
    }
    uint8_t de[32];
    struct fat_inode_k dir;
    fat_dir_of(ki, &dir);
    int rc = dir_read_entry_u(fs, &dir, ki->entry, de);
    if (rc != 1) {
        return (rc < 0) ? rc : -EIO;
    }
    if (memcmp(de, ki->short11, 11) != 0) {
        return -EIO;
    }
    de_set_cluster(de, ki->first_cluster);
    set_le32_u(de + DE_OFF_SIZE, ki->size);
    if (wrote) {
        uint16_t ddate, dtime;
        fat_dos_now(&ddate, &dtime);
        de_set_u16(de, DE_OFF_WRT_TIME, dtime);
        de_set_u16(de, DE_OFF_WRT_DATE, ddate);
        de_set_u16(de, DE_OFF_ACC_DATE, ddate);
    }
    rc = dir_write_entry_u(fs, &dir, ki->entry, de);
    if (rc == 0 && wrote) {
        in->mtime_ns = timer_walltime_ns();
    }
    return rc;
}

/* LEN bytes at OFF of the file of the inode IN: from SRC, or zeros where
 * SRC is NULL.  The chain of the file is made as long as the write goes,
 * each cluster marked as taken before the one before it points to it; and
 * what lies between the end the file had and OFF is zeros, for a file has
 * zeros that no write covered.  The directory entry is written last, with
 * the size the file has now. */
static int fat_write_data_u(struct fat_fs *fs, struct inode *in, uint32_t off,
                            const uint8_t *src, uint32_t len) {
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    uint32_t cbytes = cluster_bytes_u(fs);
    if (off > ki->size) {
        int rc = fat_write_data_u(fs, in, ki->size, NULL, off - ki->size);
        if (rc < 0) {
            return rc;
        }
    }
    uint32_t cluster = ki->first_cluster;
    if (cluster < 2u) {
        cluster = fat_alloc_cluster_u(fs);
        if (cluster == 0u) {
            return -ENOSPC;
        }
        ki->first_cluster = cluster;
    }
    /* To the cluster OFF is in, the chain made longer where it is shorter. */
    for (uint32_t i = 0; i < off / cbytes; i++) {
        uint32_t next;
        int rc = fat_next_cluster_u(fs, cluster, &next);
        if (rc < 0) {
            return rc;
        }
        if (next == 0u) {
            next = fat_alloc_cluster_u(fs);
            if (next == 0u) {
                return -ENOSPC;
            }
            rc = fat_entry_set_u(fs, cluster, next);
            if (rc < 0) {
                return rc;
            }
        }
        cluster = next;
    }
    uint32_t done = 0;
    uint32_t cpos = off % cbytes;
    while (done < len) {
        uint32_t chunk = cbytes - cpos;
        if (chunk > len - done) {
            chunk = len - done;
        }
        int rc = fat_write_in_cluster_u(fs, cluster, cpos,
                                        (src != NULL) ? src + done : NULL, chunk);
        if (rc < 0) {
            return rc;
        }
        done += chunk;
        cpos += chunk;
        if (cpos >= cbytes && done < len) {
            uint32_t next;
            rc = fat_next_cluster_u(fs, cluster, &next);
            if (rc < 0) {
                return rc;
            }
            if (next == 0u) {
                next = fat_alloc_cluster_u(fs);
                if (next == 0u) {
                    return -ENOSPC;
                }
                rc = fat_entry_set_u(fs, cluster, next);
                if (rc < 0) {
                    return rc;
                }
            }
            cluster = next;
            cpos = 0;
        }
    }
    if (off + len > ki->size) {
        ki->size = off + len;
    }
    in->size = ki->size;
    return fat_entry_update_u(fs, in, true);
}

/* The file of the inode IN SIZE bytes long: what comes after that goes
 * back to the volume, and the last cluster keeps zeros past SIZE, so that
 * the file grows into zeros; a longer file has zeros where it had nothing.
 * (fat_refresh_u has been called.) */
static int fat_truncate_u(struct fat_fs *fs, struct inode *in, uint32_t size) {
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    if (size >= ki->size) {
        return (size == ki->size) ? 0 : fat_write_data_u(fs, in, ki->size, NULL, size - ki->size);
    }
    int rc;
    if (size == 0u) {
        rc = fat_free_chain_u(fs, ki->first_cluster);
        ki->first_cluster = 0;
    } else {
        uint32_t cbytes = cluster_bytes_u(fs);
        uint32_t cluster = ki->first_cluster;
        for (uint32_t i = 0; i < (size - 1u) / cbytes && cluster >= 2u; i++) {
            rc = fat_next_cluster_u(fs, cluster, &cluster);
            if (rc < 0) {
                return rc;
            }
        }
        if (cluster >= 2u) {
            /* The chain ends in the cluster SIZE ends in; the rest is free. */
            uint32_t next;
            rc = fat_next_cluster_u(fs, cluster, &next);
            if (rc < 0) {
                return rc;
            }
            if (next != 0u) {
                rc = fat_entry_set_u(fs, cluster, fat_eoc_u(fs));
                if (rc < 0) {
                    return rc;
                }
                rc = fat_free_chain_u(fs, next);
                if (rc < 0) {
                    return rc;
                }
            }
            rc = fat_write_in_cluster_u(fs, cluster, size % cbytes, NULL,
                                        cbytes - size % cbytes);
            if (rc < 0) {
                return rc;
            }
        }
    }
    ki->size = size;
    in->size = size;
    return fat_entry_update_u(fs, in, true);
}

/* --- The VFS entry points ------------------------------------------------- */

static int fat_lookup(struct vfs_mount *mnt, const char *relpath,
                      struct inode **out) {
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    struct fat_inode_k dir;
    struct fat_inode_k at;
    uint32_t entry;
    struct fat_dirent_k cur;
    int rc = fat_walk_u(&fat_state, relpath, &dir, &entry, &cur, &at);
    if (rc < 0) {
        goto out;
    }
    if (rc == 0) {
        rc = fat_root_inode(mnt, relpath, out);
        goto out;
    }
    /* The entry whole, for the inode keeps what it must still say */
    uint8_t de[32];
    rc = dir_read_entry_u(&fat_state, &dir, entry, de);
    if (rc != 1) {
        rc = (rc < 0) ? rc : -EIO;
        goto out;
    }
    *out = fat_inode_of(mnt, relpath, &dir, entry, de);
    rc = (*out != NULL) ? 0 : -ENOMEM;
out:
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return rc;
}

/* The mode asked for is not kept: a FAT says only whether a file is read
 * only, and the entry is made to be written to */
static int fat_create(struct vfs_mount *mnt, const char *relpath, uint32_t type,
                      uint32_t mode, struct inode **out) {
    (void)mode;
    char parent[PATH_MAX];
    char leaf[NAME_MAX];
    int rc = fat_split_u(relpath, parent, leaf);
    if (rc < 0) {
        return rc;
    }
    struct fat_fs *fs = &fat_state;
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    struct fat_inode_k dir;
    rc = fat_walk_dir_u(fs, parent, &dir);
    if (rc < 0) {
        goto out;
    }
    /* Not there already: names are one, the case of their letters apart. */
    struct fat_dirent_k cur;
    uint32_t idx = 0;
    for (;;) {
        rc = dir_next_entry_u(fs, &dir, &idx, &cur);
        if (rc < 0) {
            goto out;
        }
        if (rc == 0) {
            break;
        }
        if (name_eq_ci(cur.name, leaf)) {
            rc = -EEXIST;
            goto out;
        }
    }
    uint16_t ddate, dtime;
    fat_dos_now(&ddate, &dtime);
    uint8_t short11[11];
    uint32_t cluster = 0;
    if (type == FT_DIR) {
        /* A directory is a cluster of zeros, with . and .. for its first
         * entries: itself, and the directory it is in. */
        cluster = fat_alloc_cluster_u(fs);
        if (cluster == 0u) {
            rc = -ENOSPC;
            goto out;
        }
        rc = fat_zero_cluster_u(fs, cluster);
        memset(fat_wr_buf, 0, BLKDEV_SECTOR_SIZE);
        memcpy(fat_wr_buf, ".          ", 11);
        fat_wr_buf[DE_OFF_ATTR] = FAT_ATTR_DIR;
        de_set_cluster(fat_wr_buf, cluster);
        de_set_u16(fat_wr_buf, DE_OFF_CRT_DATE, ddate);
        de_set_u16(fat_wr_buf, DE_OFF_WRT_DATE, ddate);
        uint8_t *up = fat_wr_buf + 32u;
        memcpy(up, "..         ", 11);
        up[DE_OFF_ATTR] = FAT_ATTR_DIR;
        de_set_cluster(up, dir.is_root ? 0u : dir.first_cluster);
        de_set_u16(up, DE_OFF_CRT_DATE, ddate);
        de_set_u16(up, DE_OFF_WRT_DATE, ddate);
        if (rc == 0) {
            rc = fat_write_sector_u(fs, cluster_sector_u(fs, cluster), fat_wr_buf);
        }
        if (rc < 0) {
            fat_free_chain_u(fs, cluster);
            goto out;
        }
    }
    int count = fat_make_entries_u(fs, &dir, leaf,
                                   (type == FT_DIR) ? FAT_ATTR_DIR : FAT_ATTR_ARCHIVE,
                                   cluster, 0, ddate, dtime, short11);
    if (count < 0) {
        rc = count;
        goto free_cluster;
    }
    uint32_t where;
    rc = fat_dir_free_u(fs, &dir, (uint32_t)count, &where);
    if (rc < 0) {
        goto free_cluster;
    }
    rc = fat_dir_put_u(fs, &dir, where, (uint32_t)count);
    if (rc < 0) {
        goto out; /* what was written of the name is skipped by every reader */
    }
    *out = fat_inode_of(mnt, relpath, &dir, where + (uint32_t)count - 1u,
                        fat_new_ents + ((uint32_t)count - 1u) * 32u);
    rc = (*out != NULL) ? 0 : -ENOMEM;
    goto out;

free_cluster:
    if (cluster != 0u) {
        fat_free_chain_u(fs, cluster);
    }
out:
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return rc;
}

static int fat_unlink(struct vfs_mount *mnt, const char *relpath) {
    struct fat_fs *fs = &fat_state;
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    struct fat_inode_k dir;
    struct fat_inode_k at;
    uint32_t entry;
    struct fat_dirent_k cur;
    int rc = fat_walk_u(fs, relpath, &dir, &entry, &cur, &at);
    if (rc < 0) {
        goto out;
    }
    if (rc == 0) {
        rc = -EPERM; /* the root of the mount */
        goto out;
    }
    if (cur.attr & FAT_ATTR_DIR) {
        rc = -EISDIR; /* a directory is not removed: the kernel has no call that asks */
        goto out;
    }
    /* The name goes first, and what it held after: a file cut between the
     * two is lost to the volume, and never points at what is another's. */
    rc = fat_dir_delete_u(fs, &dir, entry);
    if (rc < 0) {
        goto out;
    }
    if (cur.first_cluster != 0u) {
        fs_mount_inodes_detached(mnt, cur.first_cluster);
        rc = fat_free_chain_u(fs, cur.first_cluster);
    }
out:
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return rc;
}

/* rename(2) in the volume: the entry of the old name as it is, under the
 * new name; then the old name taken away.  What had the new name gives way:
 * a file, and a directory only to a directory and only where it is empty. */
static int fat_rename(struct vfs_mount *mnt, const char *oldrel, const char *newrel) {
    char nparent[PATH_MAX];
    char nleaf[NAME_MAX];
    int rc = fat_split_u(newrel, nparent, nleaf);
    if (rc < 0) {
        return rc;
    }
    struct fat_fs *fs = &fat_state;
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    struct fat_inode_k odir;
    struct fat_inode_k oat;
    struct fat_inode_k ndir;
    uint32_t oentry;
    struct fat_dirent_k ocur;
    rc = fat_walk_u(fs, oldrel, &odir, &oentry, &ocur, &oat);
    if (rc < 0) {
        goto out;
    }
    if (rc == 0) {
        rc = -EPERM; /* the root of the mount */
        goto out;
    }
    rc = fat_walk_dir_u(fs, nparent, &ndir);
    if (rc < 0) {
        goto out;
    }
    uint8_t ode[32];
    rc = dir_read_entry_u(fs, &odir, oentry, ode);
    if (rc != 1) {
        rc = (rc < 0) ? rc : -EIO;
        goto out;
    }

    struct fat_inode_k tdir;
    struct fat_inode_k tat;
    uint32_t tentry;
    struct fat_dirent_k tcur;
    rc = fat_walk_u(fs, newrel, &tdir, &tentry, &tcur, &tat);
    if (rc == 0) {
        rc = -EPERM;
        goto out;
    }
    if (rc == 1) {
        bool old_dir = (ocur.attr & FAT_ATTR_DIR) != 0u;
        if (tdir.first_cluster == odir.first_cluster && tdir.is_root == odir.is_root &&
            tentry == oentry) {
            rc = 0; /* the name it has, in other letters perhaps: it keeps them */
            goto out;
        }
        if (tcur.attr & FAT_ATTR_DIR) {
            if (!old_dir) {
                rc = -EISDIR;
                goto out;
            }
            uint32_t i = 0;
            struct fat_dirent_k inside;
            rc = dir_next_entry_u(fs, &tat, &i, &inside);
            if (rc < 0) {
                goto out;
            }
            if (rc == 1) {
                rc = -ENOTEMPTY;
                goto out;
            }
        } else if (old_dir) {
            rc = -ENOTDIR;
            goto out;
        }
        rc = fat_dir_delete_u(fs, &tdir, tentry);
        if (rc < 0) {
            goto out;
        }
        if (tcur.first_cluster != 0u) {
            fs_mount_inodes_detached(mnt, tcur.first_cluster);
            rc = fat_free_chain_u(fs, tcur.first_cluster);
            if (rc < 0) {
                goto out;
            }
        }
        rc = 0;
    } else if (rc != -ENOENT) {
        goto out;
    }

    uint8_t short11[11];
    int count = fat_make_entries_u(fs, &ndir, nleaf, ode[DE_OFF_ATTR], de_cluster(ode),
                                   le32_u(ode + DE_OFF_SIZE),
                                   (uint16_t)de_u16(ode, DE_OFF_WRT_DATE),
                                   (uint16_t)de_u16(ode, DE_OFF_WRT_TIME), short11);
    if (count < 0) {
        rc = count;
        goto out;
    }
    /* Made when it was made */
    uint8_t *se = fat_new_ents + ((uint32_t)count - 1u) * 32u;
    memcpy(se + DE_OFF_CRT_TIME, ode + DE_OFF_CRT_TIME, 4);
    uint32_t where;
    rc = fat_dir_free_u(fs, &ndir, (uint32_t)count, &where);
    if (rc < 0) {
        goto out;
    }
    rc = fat_dir_put_u(fs, &ndir, where, (uint32_t)count);
    if (rc < 0) {
        goto out;
    }
    rc = fat_dir_delete_u(fs, &odir, oentry);
    if (rc < 0) {
        goto out;
    }
    /* A directory that went into another directory: its .. names the one it
     * is in now */
    if ((ode[DE_OFF_ATTR] & FAT_ATTR_DIR) && oat.first_cluster >= 2u &&
        (ndir.first_cluster != odir.first_cluster || ndir.is_root != odir.is_root)) {
        uint32_t sec = cluster_sector_u(fs, oat.first_cluster);
        rc = fat_read_sector_u(fs, sec, fat_wr_buf);
        if (rc == 0) {
            de_set_cluster(fat_wr_buf + 32u, ndir.is_root ? 0u : ndir.first_cluster);
            rc = fat_write_sector_u(fs, sec, fat_wr_buf);
        }
    }
out:
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return rc;
}

static ssize_t fat_read(struct inode *in, uint32_t off, void *dst,
                        size_t len) {
    if (!in || !in->fs_priv || in->type != FT_FILE) {
        return -EINVAL;
    }
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    int rc = fat_refresh_u(&fat_state, in);
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    ssize_t n = 0;
    if (rc < 0) {
        n = rc;
    } else if (off < ki->size && len > 0) {
        uint32_t want = (len > (size_t)(ki->size - off)) ? ki->size - off : (uint32_t)len;
        rc = fat_read_data_u(&fat_state, ki->first_cluster, off, (uint8_t *)dst, want);
        n = (rc < 0) ? rc : (ssize_t)want;
    }
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return n;
}

static ssize_t fat_write(struct inode *in, uint32_t off, const void *src,
                         size_t len) {
    if (!in || !in->fs_priv || in->type != FT_FILE) {
        return -EINVAL;
    }
    if (len == 0) {
        return 0;
    }
    if ((uint64_t)off + (uint64_t)len > 0xFFFFFFFFULL) {
        len = (size_t)(0xFFFFFFFFu - off); /* a file is as long as its entry can say */
        if (len == 0) {
            return (ssize_t)-ENOSPC;
        }
    }
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    int rc = fat_refresh_u(&fat_state, in);
    if (rc == 0) {
        rc = in->unlinked ? -ENOENT : fat_write_data_u(&fat_state, in, off,
                                                       (const uint8_t *)src, (uint32_t)len);
    }
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return (rc < 0) ? (ssize_t)rc : (ssize_t)len;
}

static int fat_truncate(struct inode *in, uint32_t size) {
    if (!in || !in->fs_priv || in->type != FT_FILE) {
        return -EINVAL;
    }
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    int rc = fat_refresh_u(&fat_state, in);
    if (rc == 0) {
        rc = in->unlinked ? -ENOENT : fat_truncate_u(&fat_state, in, size);
    }
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return rc;
}

static int fat_readdir(struct inode *dir, uint32_t index,
                       struct malix_dirent *de_out) {
    if (!dir || !dir->fs_priv || dir->type != FT_DIR) {
        return -ENOTDIR;
    }
    struct fat_inode_k *ki = (struct fat_inode_k *)dir->fs_priv;

    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    struct fat_dirent_k cur;
    uint32_t idx = 0;
    uint32_t visible = 0;
    int rc;
    for (;;) {
        rc = dir_next_entry_u(&fat_state, ki, &idx, &cur);
        if (rc <= 0) {
            break;
        }
        if (visible == index) {
            break;
        }
        visible++;
    }
    spin_unlock_irqrestore(&fat_io_lock, daif);
    if (rc <= 0) {
        return rc;
    }

    de_out->ino  = cur.first_cluster ? cur.first_cluster : 1u;
    de_out->type = (cur.attr & FAT_ATTR_DIR) ? FT_DIR : FT_FILE;
    de_out->size = de_out->type == FT_DIR ? 0u : cur.size;
    strncpy(de_out->name, cur.name, NAME_MAX - 1);
    de_out->name[NAME_MAX - 1] = '\0';
    return 1;
}

static int fat_stat(struct inode *in, struct malix_stat *st) {
    if (!in || !in->fs_priv || !st) {
        return -EINVAL;
    }
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    int rc = fat_refresh_u(&fat_state, in);
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    st->ino  = in->ino;
    st->type = ki->is_dir ? FT_DIR : FT_FILE;
    st->size = ki->is_dir ? 0u : ki->size;
    in->size = ki->size;
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return rc;
}

/* The permission bits as a FAT keeps them: whether the file is read only */
static int fat_chmod(struct inode *in, uint32_t mode) {
    if (!in || !in->fs_priv) {
        return -EINVAL;
    }
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    int rc = fat_refresh_u(&fat_state, in);
    if (rc < 0 || !ki->has_entry) {
        rc = (rc < 0) ? rc : -EPERM;
        goto out;
    }
    uint8_t de[32];
    struct fat_inode_k dir;
    fat_dir_of(ki, &dir);
    rc = dir_read_entry_u(&fat_state, &dir, ki->entry, de);
    if (rc != 1) {
        rc = (rc < 0) ? rc : -EIO;
        goto out;
    }
    if (mode & 0222u) {
        de[DE_OFF_ATTR] &= (uint8_t)~FAT_ATTR_RO;
    } else {
        de[DE_OFF_ATTR] |= FAT_ATTR_RO;
    }
    rc = dir_write_entry_u(&fat_state, &dir, ki->entry, de);
    if (rc == 0) {
        in->mode = ki->is_dir ? 0755 : ((mode & 0222u) ? 0644 : 0444);
    }
out:
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return rc;
}

/* The time of the last modification as the entry of the file says it */
static int fat_utime(struct inode *in, uint64_t mtime_ns) {
    if (!in || !in->fs_priv) {
        return -EINVAL;
    }
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    int rc = fat_refresh_u(&fat_state, in);
    if (rc < 0 || !ki->has_entry) {
        rc = (rc < 0) ? rc : -EPERM;
        goto out;
    }
    uint8_t de[32];
    struct fat_inode_k dir;
    fat_dir_of(ki, &dir);
    rc = dir_read_entry_u(&fat_state, &dir, ki->entry, de);
    if (rc != 1) {
        rc = (rc < 0) ? rc : -EIO;
        goto out;
    }
    uint16_t ddate, dtime;
    fat_dos_of(mtime_ns, &ddate, &dtime);
    de_set_u16(de, DE_OFF_WRT_TIME, dtime);
    de_set_u16(de, DE_OFF_WRT_DATE, ddate);
    de_set_u16(de, DE_OFF_ACC_DATE, ddate);
    rc = dir_write_entry_u(&fat_state, &dir, ki->entry, de);
    if (rc == 0) {
        in->mtime_ns = mtime_ns;
    }
out:
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return rc;
}

static void fat_release(struct inode *in) {
    if (!in) {
        return;
    }
    if (in->fs_priv) {
        kfree(in->fs_priv);
        in->fs_priv = NULL;
    }
    kfree(in);
}

static const struct vfs_ops fat_ops = {
    .name     = "fat",
    .lookup   = fat_lookup,
    .create   = fat_create,
    .unlink   = fat_unlink,
    .rename   = fat_rename,
    .read     = fat_read,
    .write    = fat_write,
    .truncate = fat_truncate,
    .readdir  = fat_readdir,
    .stat     = fat_stat,
    .chmod    = fat_chmod,
    .utime    = fat_utime,
    .release  = fat_release,
};

/* --- Mount ---------------------------------------------------------------- */

static bool part_type_is_fat(uint8_t type) {
    return type == 0x01u || type == 0x04u || type == 0x06u ||
           type == 0x0Bu || type == 0x0Cu || type == 0x0Eu;
}

void fat_init(void) {
    memset(&fat_state, 0, sizeof(fat_state));
    spin_init(&fat_io_lock);
    fat_cache_sector = FAT_NO_SECTOR;

    struct blkdev *fat_dev = NULL;
    for (uint32_t i = 0; i < blkdev_count() && !fat_dev; i++) {
        struct blkdev *dev = blkdev_get(i);
        for (struct blkdev *child = blkdev_first_child(dev); child;
             child = blkdev_next_sibling(child)) {
            if (part_type_is_fat(child->part_type)) {
                fat_dev = child;
                break;
            }
        }
    }

    if (!fat_dev) {
        kprintf("[fat] no FAT partition found\n");
        return;
    }

    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    int rc = blkdev_read(fat_dev, 0, 1, fat_boot_buf);
    struct fat_fs probe;
    memset(&probe, 0, sizeof(probe));
    bool ok = rc == 0 && fat_parse_bpb_u(&probe, fat_boot_buf);
    spin_unlock_irqrestore(&fat_io_lock, daif);
    if (!ok) {
        kprintf("[fat] %s: bad FAT boot sector\n", fat_dev->name);
        return;
    }

    fat_state = probe;
    fat_state.dev = fat_dev;
    daif = spin_lock_irqsave(&fat_io_lock);
    fat_read_fsinfo_u(&fat_state);
    fat_cache_sector = FAT_NO_SECTOR;
    spin_unlock_irqrestore(&fat_io_lock, daif);

    rc = vfs_register_mount("/boot", &fat_ops, &fat_state);
    if (rc < 0) {
        fat_state.mounted = false;
        kprintf("[fat] failed to mount /boot (%d)\n", rc);
        return;
    }
    fat_state.mounted = true;

    if (fat_state.free_known) {
        kprintf("[fat] mounted /boot from %s (FAT%u, %u clusters x %u sectors, %u free)\n",
                fat_dev->name, fat_state.type, fat_state.total_clusters,
                fat_state.sectors_per_cluster, fat_state.free_clusters);
    } else {
        kprintf("[fat] mounted /boot from %s (FAT%u, %u clusters x %u sectors)\n",
                fat_dev->name, fat_state.type, fat_state.total_clusters,
                fat_state.sectors_per_cluster);
    }
}
