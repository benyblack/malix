#include "fat.h"
#include "blkdev.h"
#include "fs.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "spinlock.h"

/*
 * Read-only FAT12/16/32 + VFAT long file names.
 *
 * Layout is the classic BPB geometry: reserved sectors, `num_fats` FAT
 * copies, a fixed root directory area (FAT12/16 only), then the cluster
 * area.  All buffers are static and every VFS entry point serialises on
 * fat_io_lock, mirroring the ext2 driver's locking discipline.  Reads go
 * straight from the block device into the destination (no page cache), so
 * page counts stay flat across /boot workloads.
 */

#define FAT_ATTR_RO       0x01u
#define ATTR_HIDDEN       0x02u
#define ATTR_SYSTEM       0x04u
#define FAT_ATTR_VOLUME   0x08u
#define FAT_ATTR_DIR      0x10u
#define FAT_ATTR_LFN      0x0Fu

#define FAT_ENTRY_END     0x00u
#define FAT_ENTRY_DELETED 0xE5u

#define FAT12_EOC_MIN     0x0FF8u
#define FAT16_EOC_MIN     0xFFF8u
#define FAT32_EOC_MIN     0x0FFFFFF8u
#define FAT32_CLUSTER_MASK 0x0FFFFFFFu

#define FAT_LFN_MAX       13u /* UTF-16 chars per LFN entry */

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
#define BPB_OFF_BOOT_SIG           510u

/* 32-byte directory entry offsets */
#define DE_OFF_NAME       0u
#define DE_OFF_ATTR       11u
#define DE_OFF_NTRES      12u
#define DE_OFF_CLUSTER_HI 20u
#define DE_OFF_CLUSTER_LO 26u
#define DE_OFF_SIZE       28u

static struct fat_fs    fat_state;
static struct spinlock  fat_io_lock = SPINLOCK_INIT;

/* Static scratch: directory sector scan, FAT window (2 sectors for the
 * FAT12 odd-byte boundary), and the boot sector at mount time. */
static uint8_t fat_dir_buf[BLKDEV_SECTOR_SIZE];
static uint8_t fat_fat_buf[BLKDEV_SECTOR_SIZE * 2];
static uint8_t fat_boot_buf[BLKDEV_SECTOR_SIZE];
/* Assembled VFAT long name of the entry being visited (static: the dir
 * iterator is serialised by fat_io_lock). */
static char fat_lfn_buf[NAME_MAX];

static int fat_read_sector_u(const struct fat_fs *fs, uint32_t sector,
                             void *buf) {
    return blkdev_read(fs->dev, (uint64_t)sector, 1, buf);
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
    return true;
}

/* --- Cluster chains -------------------------------------------------------- */

static uint32_t cluster_sector_u(const struct fat_fs *fs, uint32_t cluster) {
    return fs->first_data_sector + (cluster - 2u) * fs->sectors_per_cluster;
}

/* Follow the FAT chain one step; returns 0 at end-of-chain. */
static int fat_next_cluster_u(const struct fat_fs *fs, uint32_t cluster,
                              uint32_t *next_out) {
    uint64_t entry_off;
    uint32_t eoc;
    if (fs->type == FAT_TYPE_FAT12) {
        entry_off = (uint64_t)cluster + (uint64_t)cluster / 2u;
        eoc = FAT12_EOC_MIN;
    } else if (fs->type == FAT_TYPE_FAT16) {
        entry_off = (uint64_t)cluster * 2u;
        eoc = FAT16_EOC_MIN;
    } else {
        entry_off = (uint64_t)cluster * 4u;
        eoc = FAT32_EOC_MIN;
    }

    uint32_t fat_start = fs->reserved_sectors;
    uint32_t sec = fat_start + (uint32_t)(entry_off / BLKDEV_SECTOR_SIZE);
    uint32_t off = (uint32_t)(entry_off % BLKDEV_SECTOR_SIZE);

    /* FAT12 entries can straddle a sector boundary: read two sectors. */
    uint32_t nsec = (fs->type == FAT_TYPE_FAT12 &&
                     off + 1u >= BLKDEV_SECTOR_SIZE)
                        ? 2u
                        : 1u;
    int rc = blkdev_read(fs->dev, (uint64_t)sec, nsec, fat_fat_buf);
    if (rc < 0) {
        return rc;
    }

    uint32_t next;
    if (fs->type == FAT_TYPE_FAT12) {
        uint16_t v = (uint16_t)(fat_fat_buf[off] |
                                ((uint16_t)fat_fat_buf[off + 1u] << 8));
        next = (cluster & 1u) ? (v >> 4) : (v & 0x0FFFu);
    } else if (fs->type == FAT_TYPE_FAT16) {
        next = fat_fat_buf[off] | ((uint32_t)fat_fat_buf[off + 1u] << 8);
    } else {
        next = fat_fat_buf[off] | ((uint32_t)fat_fat_buf[off + 1u] << 8) |
               ((uint32_t)fat_fat_buf[off + 2u] << 16) |
               ((uint32_t)fat_fat_buf[off + 3u] << 24);
        next &= FAT32_CLUSTER_MASK;
    }
    *next_out = (next >= eoc) ? 0u : next;
    return 0;
}

/* Read up to `len` bytes of file data at `off` along a cluster chain,
 * zero-filling past the end of the chain.  `dst` must be kernel memory. */
static int fat_read_data_u(const struct fat_fs *fs, uint32_t first_cluster,
                           uint32_t off, uint8_t *dst, uint32_t len) {
    uint32_t cbytes = fs->sectors_per_cluster * fs->bytes_per_sector;
    uint32_t cluster = first_cluster;
    uint32_t done = 0;

    /* Skip to the cluster containing `off`. */
    uint32_t skip = off / cbytes;
    for (uint32_t i = 0; i < skip && cluster != 0u; i++) {
        int rc = fat_next_cluster_u(fs, cluster, &cluster);
        if (rc < 0) {
            return rc;
        }
    }

    uint32_t cpos = off % cbytes;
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

/* --- Directory iteration --------------------------------------------------- */

struct fat_dirent_k {
    uint32_t first_cluster;
    uint32_t size;
    uint8_t  attr;
    char     name[NAME_MAX];
};

/* Per-inode kernel state (inode->fs_priv, kzalloc'd). */
struct fat_inode_k {
    uint32_t first_cluster; /* 0 for the FAT12/16 fixed root area */
    bool     is_root;
    bool     is_dir;
    uint32_t size;
};

/* Directory walk cursor (static state; callers hold fat_io_lock). */
struct fat_dir_cursor {
    uint32_t phys;      /* physical entry index within the directory */
    uint32_t total;     /* capacity: root_entries or clusters*entries */
};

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
                                 (BLKDEV_SECTOR_SIZE / 32u));
}

/* Physical entry `idx` -> 32 bytes, crossing sector/cluster boundaries. */
static int dir_read_entry_u(const struct fat_fs *fs,
                            const struct fat_inode_k *dir, uint32_t idx,
                            uint8_t *out /* 32 bytes */) {
    uint32_t sec;
    if (dir_is_root_fixed(fs, dir)) {
        sec = fs->reserved_sectors + fs->num_fats * fs->fat_size_sectors +
              idx / (BLKDEV_SECTOR_SIZE / 32u);
    } else {
        uint32_t per_cluster =
            fs->sectors_per_cluster * (BLKDEV_SECTOR_SIZE / 32u);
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
        sec = cluster_sector_u(fs, cluster) +
              (idx % per_cluster) / (BLKDEV_SECTOR_SIZE / 32u);
    }
    int rc = fat_read_sector_u(fs, sec, fat_dir_buf);
    if (rc < 0) {
        return rc;
    }
    memcpy(out, fat_dir_buf + (idx % (BLKDEV_SECTOR_SIZE / 32u)) * 32u, 32);
    return 1;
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

/* Per-inode kernel state (inode->fs_priv, kzalloc'd; see above). */

/* Get the next *visible* directory entry (skipping deleted entries, volume
 * labels and long-name filler) starting the physical scan at *scan_idx.
 * Assembles the VFAT long name when valid.  Returns 1 and advances
 * *scan_idx past the consumed entry, 0 at the end, negative on I/O error. */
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
    uint8_t lfn_cksum = 0; /* 0 = no collection in progress (checksums of
                            * real entries are never 0 for our names) */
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
            lfn_cksum = 0;
            lfn_started = false;
            continue;
        }
        uint8_t attr = de[DE_OFF_ATTR];
        if ((attr & (FAT_ATTR_RO | ATTR_HIDDEN | ATTR_SYSTEM |
                     FAT_ATTR_VOLUME)) == FAT_ATTR_LFN) {
            uint8_t seq = de[DE_OFF_NAME] & 0x1Fu;
            uint8_t cks = de[13];
            if (cks != lfn_cksum) {
                /* A new long name begins (checksum changes per short entry) */
                memset(fat_lfn_buf, 0, sizeof(fat_lfn_buf));
                lfn_len = 0;
                lfn_started = false;
                lfn_cksum = cks;
            }
            if (de[DE_OFF_NAME] & 0x40u) {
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
        if (lfn_started && csum == lfn_cksum && lfn_len > 0) {
            /* fat_lfn_buf is memset-clean beyond lfn_len. */
            strncpy(out->name, fat_lfn_buf, sizeof(out->name) - 1);
            out->name[sizeof(out->name) - 1] = '\0';
        } else {
            short_name_to_str(de, out->name, sizeof(out->name));
        }
        lfn_cksum = 0;
        lfn_started = false;
        out->attr = attr;
        out->size = de[DE_OFF_SIZE] | ((uint32_t)de[DE_OFF_SIZE + 1u] << 8) |
                    ((uint32_t)de[DE_OFF_SIZE + 2u] << 16) |
                    ((uint32_t)de[DE_OFF_SIZE + 3u] << 24);
        out->first_cluster = (de[DE_OFF_CLUSTER_LO] |
                              ((uint32_t)de[DE_OFF_CLUSTER_LO + 1u] << 8)) |
                             ((uint32_t)(de[DE_OFF_CLUSTER_HI] |
                                         ((uint32_t)de[DE_OFF_CLUSTER_HI + 1u] << 8))
                              << 16);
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

/* --- VFS inode plumbing ---------------------------------------------------- */

static struct inode *fat_make_inode(struct vfs_mount *mnt,
                                    const struct fat_dirent_k *de,
                                    const char *relpath) {
    struct fat_inode_k *ki = (struct fat_inode_k *)kzalloc(sizeof(*ki));
    if (!ki) {
        return NULL;
    }
    ki->first_cluster = de->first_cluster;
    ki->is_dir        = (de->attr & FAT_ATTR_DIR) != 0u;
    ki->size          = ki->is_dir ? 0u : de->size;

    struct inode *in = (struct inode *)kzalloc(sizeof(*in));
    if (!in) {
        kfree(ki);
        return NULL;
    }
    in->ino       = de->first_cluster ? de->first_cluster : 1u;
    in->type      = ki->is_dir ? FT_DIR : FT_FILE;
    in->size      = ki->size;
    in->refcnt    = 1;
    in->ephemeral = true;
    in->mount     = mnt;
    in->fs_priv   = ki;
    /* The boot partition is read-only, and says of a file no permission
     * bits: so its files are 0444 and its directories 0555 */
    in->mode      = ki->is_dir ? 0555 : 0444;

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

/* Root pseudo-dirent for the mount root. */
static void fat_root_dirent(struct fat_dirent_k *de) {
    memset(de, 0, sizeof(*de));
    de->first_cluster = fat_state.root_cluster;
    de->attr = FAT_ATTR_DIR;
    de->size = 0;
    strncpy(de->name, "boot", sizeof(de->name) - 1);
}

static int fat_lookup_u(struct vfs_mount *mnt, const char *relpath,
                        struct inode **out) {
    struct fat_dirent_k cur;
    fat_root_dirent(&cur);
    struct fat_inode_k dir_ki = {
        .first_cluster = fat_state.root_cluster,
        .is_root = true,
        .is_dir = true,
        .size = 0,
    };

    struct inode *in = fat_make_inode(mnt, &cur, relpath);
    if (!in) {
        return -ENOMEM;
    }
    struct fat_inode_k *in_ki = (struct fat_inode_k *)in->fs_priv;
    in_ki->is_root = true;
    in_ki->is_dir = true;
    in_ki->first_cluster = fat_state.root_cluster;
    in_ki->size = 0;

    char comp[NAME_MAX];
    const char *p = relpath;
    while (*p) {
        /* Extract the next path component. */
        size_t n = 0;
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        while (p[n] != '\0' && p[n] != '/') {
            n++;
        }
        if (n >= sizeof(comp)) {
            kfree(in->fs_priv);
            kfree(in);
            return -ENAMETOOLONG;
        }
        memcpy(comp, p, n);
        comp[n] = '\0';
        p += n;

        if (!dir_ki.is_dir) {
            kfree(in->fs_priv);
            kfree(in);
            return -ENOTDIR;
        }

        uint32_t idx = 0;
        bool found = false;
        for (;;) {
            int rc = dir_next_entry_u(&fat_state, &dir_ki, &idx, &cur);
            if (rc < 0) {
                kfree(in->fs_priv);
                kfree(in);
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
            kfree(in->fs_priv);
            kfree(in);
            return -ENOENT;
        }

        /* Descend into the matched entry for the next component. */
        dir_ki.first_cluster = cur.first_cluster;
        dir_ki.is_root = false;
        dir_ki.is_dir = (cur.attr & FAT_ATTR_DIR) != 0u;
        dir_ki.size = cur.size;
    }

    in_ki->first_cluster = dir_ki.first_cluster;
    in_ki->is_root = dir_ki.is_root;
    in_ki->is_dir = dir_ki.is_dir;
    in_ki->size = dir_ki.is_dir ? 0u : dir_ki.size;
    in->type = in_ki->is_dir ? FT_DIR : FT_FILE;
    in->size = in_ki->size;
    in->ino = dir_ki.first_cluster ? dir_ki.first_cluster : 1u;
    *out = in;
    return 0;
}

static int fat_lookup(struct vfs_mount *mnt, const char *relpath,
                      struct inode **out) {
    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    int rc = fat_lookup_u(mnt, relpath, out);
    spin_unlock_irqrestore(&fat_io_lock, daif);
    return rc;
}

static ssize_t fat_read(struct inode *in, uint32_t off, void *dst,
                        size_t len) {
    if (!in || !in->fs_priv || in->type != FT_FILE) {
        return -EINVAL;
    }
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    if (off >= ki->size || len == 0) {
        return 0;
    }
    if (len > (size_t)(ki->size - off)) {
        len = ki->size - off;
    }

    uint64_t daif = spin_lock_irqsave(&fat_io_lock);
    int rc = fat_read_data_u(&fat_state, ki->first_cluster, off,
                             (uint8_t *)dst, (uint32_t)len);
    spin_unlock_irqrestore(&fat_io_lock, daif);
    if (rc < 0) {
        return rc;
    }
    return (ssize_t)len;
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
            spin_unlock_irqrestore(&fat_io_lock, daif);
            return rc < 0 ? rc : 0;
        }
        if (visible == index) {
            break;
        }
        visible++;
    }
    spin_unlock_irqrestore(&fat_io_lock, daif);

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
    struct fat_inode_k *ki = (struct fat_inode_k *)in->fs_priv;
    st->ino  = in->ino;
    st->type = ki->is_dir ? FT_DIR : FT_FILE;
    st->size = ki->is_dir ? 0u : ki->size;
    in->size = ki->size;
    return 0;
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
    .create   = NULL, /* read-only: the VFS core reports EROFS */
    .unlink   = NULL,
    .read     = fat_read,
    .write    = NULL,
    .truncate = NULL,
    .readdir  = fat_readdir,
    .stat     = fat_stat,
    .release  = fat_release,
    .readonly = true,
};

/* --- Mount ---------------------------------------------------------------- */

static bool part_type_is_fat(uint8_t type) {
    return type == 0x01u || type == 0x04u || type == 0x06u ||
           type == 0x0Bu || type == 0x0Cu || type == 0x0Eu;
}

void fat_init(void) {
    memset(&fat_state, 0, sizeof(fat_state));
    spin_init(&fat_io_lock);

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

    rc = vfs_register_mount("/boot", &fat_ops, &fat_state);
    if (rc < 0) {
        fat_state.mounted = false;
        kprintf("[fat] failed to mount /boot (%d)\n", rc);
        return;
    }
    fat_state.mounted = true;

    kprintf("[fat] mounted /boot from %s (FAT%u, %u clusters x %u sectors)\n",
            fat_dev->name, fat_state.type, fat_state.total_clusters,
            fat_state.sectors_per_cluster);
}
