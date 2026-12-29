#include "ext2.h"
#include "arch.h"
#include "fs.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "pagecache.h"
#include "sleeplock.h"
#include "spinlock.h"
#include "blkdev.h"
#include "board.h" /* cmdline_value: the root the command line names */
#include "timer.h"

#define EXT2_SUPER_MAGIC               0xEF53U
#define EXT2_ROOT_INO                  2U
#define EXT2_MAX_BLOCK_SIZE            4096U

#define EXT2_S_IFMT                    0xF000U
#define EXT2_S_IFREG                   0x8000U
#define EXT2_S_IFDIR                   0x4000U
#define EXT2_S_IFIFO                   0x1000U
#define EXT2_S_IFLNK                   0xA000U

#define EXT2_FT_UNKNOWN                0U
#define EXT2_FT_FIFO                   5U
#define EXT2_FT_REG_FILE               1U
#define EXT2_FT_DIR                    2U
#define EXT2_FT_SYMLINK                7U

/* A link keeps its target in its inode where it is shorter than this, in the
 * sixty bytes that are a file's fifteen words of blocks, and says it has no
 * blocks; a target this long or longer has one block of its own, the first
 * word naming it.  Malix, mke2fs and Linux all keep them so; which of the
 * two a link is, the inode says by its blocks (ext2_link_in_inode_u) */
#define EXT2_LINK_IN_INODE             60U
/* links met one inside another on a walk, the most that are followed */
#define EXT2_LINK_DEPTH                8

#define EXT2_FEATURE_INCOMPAT_FILETYPE 0x0002U
#define EXT2_INDEX_FL                  0x00001000U

#define EXT2_NDIR_BLOCKS               12U
#define EXT2_IND_BLOCK                 12U
#define EXT2_DIND_BLOCK                13U

struct ext2_superblock {
    uint32_t s_inodes_count;
    uint32_t s_blocks_count;
    uint32_t s_r_blocks_count;
    uint32_t s_free_blocks_count;
    uint32_t s_free_inodes_count;
    uint32_t s_first_data_block;
    uint32_t s_log_block_size;
    uint32_t s_log_frag_size;
    uint32_t s_blocks_per_group;
    uint32_t s_frags_per_group;
    uint32_t s_inodes_per_group;
    uint32_t s_mtime;
    uint32_t s_wtime;
    uint16_t s_mnt_count;
    uint16_t s_max_mnt_count;
    uint16_t s_magic;
    uint16_t s_state;
    uint16_t s_errors;
    uint16_t s_minor_rev_level;
    uint32_t s_lastcheck;
    uint32_t s_checkinterval;
    uint32_t s_creator_os;
    uint32_t s_rev_level;
    uint16_t s_def_resuid;
    uint16_t s_def_resgid;
    /* EXT2_DYNAMIC_REV fields */
    uint32_t s_first_ino;
    uint16_t s_inode_size;
    uint16_t s_block_group_nr;
    uint32_t s_feature_compat;
    uint32_t s_feature_incompat;
    uint32_t s_feature_ro_compat;
    uint8_t  s_uuid[16];
    char     s_volume_name[16];
    char     s_last_mounted[64];
    uint32_t s_algo_bitmap;
    uint8_t  s_prealloc_blocks;
    uint8_t  s_prealloc_dir_blocks;
    uint16_t s_reserved_gdt_blocks;
    uint8_t  s_journal_uuid[16];
    uint32_t s_journal_inum;
    uint32_t s_journal_dev;
    uint32_t s_last_orphan;
    uint32_t s_hash_seed[4];
    uint8_t  s_def_hash_version;
    uint8_t  s_jnl_backup_type;
    uint16_t s_desc_size;
    uint32_t s_default_mount_opts;
    uint32_t s_first_meta_bg;
    uint32_t s_mkfs_time;
    uint32_t s_jnl_blocks[17];
    uint32_t s_blocks_count_hi;
    uint32_t s_r_blocks_count_hi;
    uint32_t s_free_blocks_count_hi;
    uint16_t s_min_extra_isize;
    uint16_t s_want_extra_isize;
    uint8_t  s_pad[1024 - 0x160];
} __attribute__((packed));

struct ext2_group_desc {
    uint32_t bg_block_bitmap;
    uint32_t bg_inode_bitmap;
    uint32_t bg_inode_table;
    uint16_t bg_free_blocks_count;
    uint16_t bg_free_inodes_count;
    uint16_t bg_used_dirs_count;
    uint16_t bg_pad;
    uint32_t bg_reserved[3];
} __attribute__((packed));

struct ext2_inode {
    uint16_t i_mode;
    uint16_t i_uid;
    uint32_t i_size;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint32_t i_mtime;
    uint32_t i_dtime;
    uint16_t i_gid;
    uint16_t i_links_count;
    uint32_t i_blocks;
    uint32_t i_flags;
    uint32_t i_osd1;
    uint32_t i_block[15];
    uint32_t i_generation;
    uint32_t i_file_acl;
    uint32_t i_dir_acl;
    uint32_t i_faddr;
    uint8_t  i_osd2[12];
} __attribute__((packed));

struct ext2_dirent {
    uint32_t inode;
    uint16_t rec_len;
    uint8_t  name_len;
    uint8_t  file_type;
    char     name[];
} __attribute__((packed));

_Static_assert(sizeof(struct ext2_superblock) == 1024, "ext2_superblock must be 1024 bytes");
_Static_assert(sizeof(struct ext2_group_desc) == 32,   "ext2_group_desc must be 32 bytes");
_Static_assert(sizeof(struct ext2_inode) == 128,       "ext2_inode must be 128 bytes");

struct ext2_fs {
    struct ext2_superblock sb;
    struct blkdev *dev;             /* backing block device (disk or partition) */
    uint32_t block_size;
    uint32_t sectors_per_block;
    uint32_t ptrs_per_block;
    uint32_t inode_size;
    uint32_t first_ino;
    uint32_t num_groups;
    uint32_t bgdt_block;
    bool     has_filetype;
    bool     mounted;
    /* A bit for each block: the block was given to a file and its page was
     * not written back since.  Made when the filesystem is mounted, and NULL
     * when there was no room: then a fill reads a block as it is. */
    uint8_t *fresh_bits;
};

static struct ext2_fs ext2_state;

/* Dedicated static block scratch buffers (zero stack usage, zero aliasing):
 *   bmap_buf: BGDT, inode table, block/inode bitmaps
 *   ind_buf:  single-indirect pointer table
 *   dind_buf: double-indirect pointer table
 *   dir_buf:  directory block scan/modify
 *   zero_buf: read-only zero block for clearing newly allocated metadata blocks
 *
 * These buffers are shared by all ext2 code paths, including the page-cache
 * fill/writeback callbacks invoked from arbitrary processes.  Every public
 * entry point takes ext2_io_lock for its whole body; internal helpers (suffixed
 * _u) must only be called with the lock held.
 *
 * The lock sleeps.  It is held across every block the disk is asked for, and
 * a thread that comes to the filesystem while another waits for the disk
 * gives up its CPU: a spinlock had it spin there with the interrupts off for
 * as long as the disk answered.  It is taken under the lock of the files,
 * which sleeps too, or by the page cache, which holds no lock when it asks
 * (ext2_fill_page, ext2_writeback_page). */
static struct sleeplock ext2_io_lock;

static uint8_t bmap_buf[EXT2_MAX_BLOCK_SIZE];
static uint8_t ind_buf[EXT2_MAX_BLOCK_SIZE];
static uint8_t dind_buf[EXT2_MAX_BLOCK_SIZE];
static uint8_t dir_buf[EXT2_MAX_BLOCK_SIZE];
static const uint8_t zero_buf[EXT2_MAX_BLOCK_SIZE];

/* --- The metadata kept in memory (callers hold ext2_io_lock) --- */

/* The blocks a filesystem is made of, other than those that hold what the
 * files hold, are read once: its group descriptors, its bitmaps, its inode
 * table, its directories and its indirect blocks.  A block is looked up by its
 * number in the set its number selects, where four blocks have a place: on a
 * small disk the block of the root's directory lies 256 blocks after the first
 * of the inode table, the two come to one set, and with a place for one only
 * each read of either read the other again.  A slot keeps a page as the disk
 * has it.  A write through here writes the block to the disk as it always did
 * and keeps the page after, so what reaches the disk, and when, is what
 * reached it before.  A block given out, freed or written past here is
 * forgotten, so that a block which comes to hold a file's bytes is never
 * served from what it was.  The pages are had when the filesystem is mounted,
 * all of them or none: where none were, the metadata is read as it was. */
#define EXT2_META_SETS 32U
#define EXT2_META_WAYS 4U

struct ext2_meta {
    uint8_t *page;    /* as the disk has the block */
    uint32_t blk;     /* the block kept, and 1: 0 is none */
    uint8_t  age;     /* 0 the one of its set looked at longest ago */
};

static struct ext2_meta ext2_meta[EXT2_META_SETS][EXT2_META_WAYS];
static bool ext2_meta_kept;

static struct ext2_meta *ext2_meta_set_of(uint32_t blk) {
    return ext2_meta[blk % EXT2_META_SETS];
}

/* The slot that keeps BLK, NULL when none does */
static struct ext2_meta *ext2_meta_of(uint32_t blk) {
    struct ext2_meta *set = ext2_meta_set_of(blk);
    for (uint32_t w = 0; w < EXT2_META_WAYS; w++) {
        if (set[w].blk == blk + 1U) {
            return &set[w];
        }
    }
    return NULL;
}

/* The slot of a set for a block it keeps nowhere: one that keeps nothing, or
 * the one of its set looked at longest ago */
static struct ext2_meta *ext2_meta_place(struct ext2_meta *set) {
    struct ext2_meta *best = &set[0];
    for (uint32_t w = 1; w < EXT2_META_WAYS; w++) {
        bool best_empty = best->blk == 0U;
        bool empty = set[w].blk == 0U;
        if ((empty && !best_empty) || (empty == best_empty && set[w].age < best->age)) {
            best = &set[w];
        }
    }
    return best;
}

/* SLOT was looked at: it is the last of its set to give way */
static void ext2_meta_touched(struct ext2_meta *slot) {
    struct ext2_meta *set = ext2_meta[(size_t)(slot - &ext2_meta[0][0]) / EXT2_META_WAYS];
    uint8_t was = slot->age;
    for (uint32_t w = 0; w < EXT2_META_WAYS; w++) {
        if (&set[w] != slot && set[w].age > was) {
            set[w].age--;
        }
    }
    slot->age = EXT2_META_WAYS - 1U;
}

static void ext2_meta_forget_u(uint32_t blk) {
    struct ext2_meta *m = ext2_meta_of(blk);
    if (m) {
        m->blk = 0U;
        m->age = 0U;
    }
}

/* --- Low-level block & metadata I/O (callers hold ext2_io_lock) --- */

static int ext2_read_block_u(const struct ext2_fs *fs, uint32_t block, void *buf) {
    if (block >= fs->sb.s_blocks_count) {
        return -EINVAL;
    }
    uint64_t sector = (uint64_t)block * (uint64_t)fs->sectors_per_block;
    return blkdev_read(fs->dev, sector, fs->sectors_per_block, buf);
}

/* A block as the disk has it, past the cache: what the files hold */
static int ext2_write_block_u(const struct ext2_fs *fs, uint32_t block, const void *buf) {
    if (block >= fs->sb.s_blocks_count) {
        return -EINVAL;
    }
    uint64_t sector = (uint64_t)block * (uint64_t)fs->sectors_per_block;
    int rc = blkdev_write(fs->dev, sector, fs->sectors_per_block, buf);
    ext2_meta_forget_u(block);
    return rc;
}

static int ext2_meta_read_u(const struct ext2_fs *fs, uint32_t blk, void *buf) {
    if (!ext2_meta_kept) {
        return ext2_read_block_u(fs, blk, buf);
    }
    struct ext2_meta *m = ext2_meta_of(blk);
    if (!m) {
        m = ext2_meta_place(ext2_meta_set_of(blk));
        int rc = ext2_read_block_u(fs, blk, m->page);
        if (rc < 0) {
            return rc;
        }
        m->blk = blk + 1U;
    }
    ext2_meta_touched(m);
    memcpy(buf, m->page, fs->block_size);
    return 0;
}

static int ext2_meta_write_u(const struct ext2_fs *fs, uint32_t blk, const void *buf) {
    int rc = ext2_write_block_u(fs, blk, buf);
    if (rc == 0 && ext2_meta_kept) {
        struct ext2_meta *m = ext2_meta_place(ext2_meta_set_of(blk));
        memcpy(m->page, buf, fs->block_size);
        m->blk = blk + 1U;
        ext2_meta_touched(m);
    }
    return rc;
}

static int ext2_flush_sb_u(struct ext2_fs *fs) {
    /* Superblock always lives at byte offset 1024 (sectors 2..3) */
    return blkdev_write(fs->dev, 2, 2, &fs->sb);
}

static int ext2_read_bgd_u(const struct ext2_fs *fs, uint32_t group, struct ext2_group_desc *gd) {
    if (group >= fs->num_groups) {
        return -EINVAL;
    }
    uint32_t desc_size = 32U;
    uint32_t descs_per_blk = fs->block_size / desc_size;
    uint32_t blk = fs->bgdt_block + (group / descs_per_blk);
    uint32_t off = (group % descs_per_blk) * desc_size;

    int rc = ext2_meta_read_u(fs, blk, bmap_buf);
    if (rc < 0) {
        return rc;
    }
    memcpy(gd, bmap_buf + off, sizeof(*gd));
    return 0;
}

static int ext2_write_bgd_u(const struct ext2_fs *fs, uint32_t group, const struct ext2_group_desc *gd) {
    if (group >= fs->num_groups) {
        return -EINVAL;
    }
    uint32_t desc_size = 32U;
    uint32_t descs_per_blk = fs->block_size / desc_size;
    uint32_t blk = fs->bgdt_block + (group / descs_per_blk);
    uint32_t off = (group % descs_per_blk) * desc_size;

    int rc = ext2_meta_read_u(fs, blk, bmap_buf);
    if (rc < 0) {
        return rc;
    }
    memcpy(bmap_buf + off, gd, sizeof(*gd));
    return ext2_meta_write_u(fs, blk, bmap_buf);
}

static int ext2_read_inode_u(const struct ext2_fs *fs, uint32_t ino, struct ext2_inode *out) {
    if (ino == 0 || ino > fs->sb.s_inodes_count) {
        return -EINVAL;
    }
    uint32_t group = (ino - 1U) / fs->sb.s_inodes_per_group;
    uint32_t index = (ino - 1U) % fs->sb.s_inodes_per_group;

    struct ext2_group_desc gd;
    int rc = ext2_read_bgd_u(fs, group, &gd);
    if (rc < 0) {
        return rc;
    }

    uint32_t byte_off = index * fs->inode_size;
    uint32_t blk      = gd.bg_inode_table + (byte_off / fs->block_size);
    uint32_t off      = byte_off % fs->block_size;

    rc = ext2_meta_read_u(fs, blk, bmap_buf);
    if (rc < 0) {
        return rc;
    }
    memcpy(out, bmap_buf + off, sizeof(*out));
    return 0;
}

static int ext2_write_inode_u(const struct ext2_fs *fs, uint32_t ino,
                            const struct ext2_inode *in, bool is_new) {
    if (ino == 0 || ino > fs->sb.s_inodes_count) {
        return -EINVAL;
    }
    uint32_t group = (ino - 1U) / fs->sb.s_inodes_per_group;
    uint32_t index = (ino - 1U) % fs->sb.s_inodes_per_group;

    struct ext2_group_desc gd;
    int rc = ext2_read_bgd_u(fs, group, &gd);
    if (rc < 0) {
        return rc;
    }

    uint32_t byte_off = index * fs->inode_size;
    uint32_t blk      = gd.bg_inode_table + (byte_off / fs->block_size);
    uint32_t off      = byte_off % fs->block_size;

    rc = ext2_meta_read_u(fs, blk, bmap_buf);
    if (rc < 0) {
        return rc;
    }
    if (is_new && fs->inode_size > sizeof(*in)) {
        memset(bmap_buf + off, 0, fs->inode_size);
        if (fs->sb.s_rev_level >= 1U && fs->sb.s_min_extra_isize > 0U &&
            sizeof(*in) + 2U <= fs->inode_size) {
            uint16_t extra = fs->sb.s_min_extra_isize;
            memcpy(bmap_buf + off + sizeof(*in), &extra, sizeof(extra));
        }
    }
    memcpy(bmap_buf + off, in, sizeof(*in));
    return ext2_meta_write_u(fs, blk, bmap_buf);
}

/* --- Bitmap block & inode allocators --- */

static uint32_t ext2_alloc_block_u(struct ext2_fs *fs) {
    for (uint32_t g = 0; g < fs->num_groups; g++) {
        struct ext2_group_desc gd;
        if (ext2_read_bgd_u(fs, g, &gd) < 0) {
            return 0;
        }
        if (gd.bg_free_blocks_count == 0) {
            continue;
        }
        if (ext2_meta_read_u(fs, gd.bg_block_bitmap, bmap_buf) < 0) {
            return 0;
        }

        uint32_t group_start = fs->sb.s_first_data_block + g * fs->sb.s_blocks_per_group;
        uint32_t max_bits = fs->sb.s_blocks_per_group;
        if (group_start + max_bits > fs->sb.s_blocks_count) {
            max_bits = fs->sb.s_blocks_count - group_start;
        }

        for (uint32_t bit = 0; bit < max_bits; bit++) {
            uint8_t mask = (uint8_t)(1U << (bit & 7U));
            if (!(bmap_buf[bit >> 3] & mask)) {
                bmap_buf[bit >> 3] |= mask;
                if (ext2_meta_write_u(fs, gd.bg_block_bitmap, bmap_buf) < 0) {
                    return 0;
                }
                gd.bg_free_blocks_count--;
                if (ext2_write_bgd_u(fs, g, &gd) < 0) {
                    return 0;
                }
                if (fs->sb.s_free_blocks_count > 0) {
                    fs->sb.s_free_blocks_count--;
                }
                ext2_flush_sb_u(fs);
                /* given out: what it held is not what it will */
                ext2_meta_forget_u(group_start + bit);
                return group_start + bit;
            }
        }
    }
    return 0;
}

/* A block the filesystem has just given a file holds, on the disk, what an
 * earlier file left in it: the data written to it is in the page cache until
 * the page is written back.  The block's number reaches the disk before that
 * (at once, for a block beyond a file's twelfth), so a fill of the page made
 * in between read the block: the mapper of a hole being written read the
 * whole page as the bytes of a file deleted before.  Such a block has its
 * bit here, from being given to being written back or given up, and a fill
 * of a page leaves it zeros and does not read it.
 *
 * Called with ext2_io_lock held. */
static void set_fresh(struct ext2_fs *fs, uint32_t blk, bool fresh) {
    if (!fs->fresh_bits || blk >= fs->sb.s_blocks_count) {
        return;
    }
    uint8_t mask = (uint8_t)(1U << (blk & 7U));
    if (fresh) {
        fs->fresh_bits[blk >> 3] |= mask;
    } else {
        fs->fresh_bits[blk >> 3] &= (uint8_t)~mask;
    }
}

static bool is_fresh(const struct ext2_fs *fs, uint32_t blk) {
    return fs->fresh_bits && blk < fs->sb.s_blocks_count &&
           (fs->fresh_bits[blk >> 3] & (1U << (blk & 7U))) != 0;
}

static void ext2_free_block_u(struct ext2_fs *fs, uint32_t blk) {
    if (blk < fs->sb.s_first_data_block || blk >= fs->sb.s_blocks_count) {
        return;
    }
    set_fresh(fs, blk, false);
    ext2_meta_forget_u(blk);
    uint32_t rel = blk - fs->sb.s_first_data_block;
    uint32_t g   = rel / fs->sb.s_blocks_per_group;
    uint32_t bit = rel % fs->sb.s_blocks_per_group;

    struct ext2_group_desc gd;
    if (ext2_read_bgd_u(fs, g, &gd) < 0) {
        return;
    }
    if (ext2_meta_read_u(fs, gd.bg_block_bitmap, bmap_buf) < 0) {
        return;
    }

    uint8_t mask = (uint8_t)(1U << (bit & 7U));
    if (!(bmap_buf[bit >> 3] & mask)) {
        return;
    }
    bmap_buf[bit >> 3] &= (uint8_t)~mask;
    if (ext2_meta_write_u(fs, gd.bg_block_bitmap, bmap_buf) < 0) {
        return;
    }

    gd.bg_free_blocks_count++;
    ext2_write_bgd_u(fs, g, &gd);
    fs->sb.s_free_blocks_count++;
    ext2_flush_sb_u(fs);
}

static uint32_t ext2_alloc_inode_u(struct ext2_fs *fs, bool is_dir) {
    for (uint32_t g = 0; g < fs->num_groups; g++) {
        struct ext2_group_desc gd;
        if (ext2_read_bgd_u(fs, g, &gd) < 0) {
            return 0;
        }
        if (gd.bg_free_inodes_count == 0) {
            continue;
        }
        if (ext2_meta_read_u(fs, gd.bg_inode_bitmap, bmap_buf) < 0) {
            return 0;
        }

        for (uint32_t idx = 0; idx < fs->sb.s_inodes_per_group; idx++) {
            uint32_t ino = g * fs->sb.s_inodes_per_group + idx + 1U;
            if (ino < fs->first_ino || ino > fs->sb.s_inodes_count) {
                continue;
            }
            uint8_t mask = (uint8_t)(1U << (idx & 7U));
            if (!(bmap_buf[idx >> 3] & mask)) {
                bmap_buf[idx >> 3] |= mask;
                if (ext2_meta_write_u(fs, gd.bg_inode_bitmap, bmap_buf) < 0) {
                    return 0;
                }
                gd.bg_free_inodes_count--;
                if (is_dir) {
                    gd.bg_used_dirs_count++;
                }
                if (ext2_write_bgd_u(fs, g, &gd) < 0) {
                    return 0;
                }
                if (fs->sb.s_free_inodes_count > 0) {
                    fs->sb.s_free_inodes_count--;
                }
                ext2_flush_sb_u(fs);
                return ino;
            }
        }
    }
    return 0;
}

static void ext2_free_inode_u(struct ext2_fs *fs, uint32_t ino, bool is_dir) {
    if (ino == 0 || ino > fs->sb.s_inodes_count) {
        return;
    }
    uint32_t g   = (ino - 1U) / fs->sb.s_inodes_per_group;
    uint32_t idx = (ino - 1U) % fs->sb.s_inodes_per_group;

    struct ext2_group_desc gd;
    if (ext2_read_bgd_u(fs, g, &gd) < 0) {
        return;
    }
    if (ext2_meta_read_u(fs, gd.bg_inode_bitmap, bmap_buf) < 0) {
        return;
    }

    uint8_t mask = (uint8_t)(1U << (idx & 7U));
    if (!(bmap_buf[idx >> 3] & mask)) {
        return;
    }
    bmap_buf[idx >> 3] &= (uint8_t)~mask;
    if (ext2_meta_write_u(fs, gd.bg_inode_bitmap, bmap_buf) < 0) {
        return;
    }

    gd.bg_free_inodes_count++;
    if (is_dir && gd.bg_used_dirs_count > 0) {
        gd.bg_used_dirs_count--;
    }
    ext2_write_bgd_u(fs, g, &gd);
    fs->sb.s_free_inodes_count++;
    ext2_flush_sb_u(fs);
}

/* --- Direct, single-indirect, and double-indirect block mapping --- */

static uint32_t ext2_get_block_u(const struct ext2_fs *fs, const struct ext2_inode *di,
                               uint32_t lblock) {
    uint32_t ppb = fs->ptrs_per_block;

    if (lblock < EXT2_NDIR_BLOCKS) {
        return di->i_block[lblock];
    }

    lblock -= EXT2_NDIR_BLOCKS;
    if (lblock < ppb) {
        uint32_t ind_blk = di->i_block[EXT2_IND_BLOCK];
        if (ind_blk == 0) {
            return 0;
        }
        if (ext2_meta_read_u(fs, ind_blk, ind_buf) < 0) {
            return 0;
        }
        const uint32_t *ptrs = (const uint32_t *)ind_buf;
        return ptrs[lblock];
    }

    lblock -= ppb;
    if (lblock < ppb * ppb) {
        uint32_t dind_blk = di->i_block[EXT2_DIND_BLOCK];
        if (dind_blk == 0) {
            return 0;
        }
        if (ext2_meta_read_u(fs, dind_blk, dind_buf) < 0) {
            return 0;
        }
        const uint32_t *dptrs = (const uint32_t *)dind_buf;
        uint32_t ind_blk = dptrs[lblock / ppb];
        if (ind_blk == 0) {
            return 0;
        }
        if (ext2_meta_read_u(fs, ind_blk, ind_buf) < 0) {
            return 0;
        }
        const uint32_t *ptrs = (const uint32_t *)ind_buf;
        return ptrs[lblock % ppb];
    }

    return 0;
}

static uint32_t ext2_get_or_alloc_block_u(struct ext2_fs *fs, struct ext2_inode *di,
                                        uint32_t lblock, bool *newly_alloc) {
    uint32_t ppb = fs->ptrs_per_block;
    *newly_alloc = false;

    if (lblock < EXT2_NDIR_BLOCKS) {
        if (di->i_block[lblock] == 0) {
            uint32_t blk = ext2_alloc_block_u(fs);
            if (blk == 0) {
                return 0;
            }
            di->i_block[lblock] = blk;
            di->i_blocks += fs->sectors_per_block;
            *newly_alloc = true;
            set_fresh(fs, blk, true);
        }
        return di->i_block[lblock];
    }

    lblock -= EXT2_NDIR_BLOCKS;
    if (lblock < ppb) {
        if (di->i_block[EXT2_IND_BLOCK] == 0) {
            uint32_t iblk = ext2_alloc_block_u(fs);
            if (iblk == 0) {
                return 0;
            }
            if (ext2_write_block_u(fs, iblk, zero_buf) < 0) {
                ext2_free_block_u(fs, iblk);
                return 0;
            }
            di->i_block[EXT2_IND_BLOCK] = iblk;
            di->i_blocks += fs->sectors_per_block;
        }
        uint32_t ind_blk = di->i_block[EXT2_IND_BLOCK];
        if (ext2_meta_read_u(fs, ind_blk, ind_buf) < 0) {
            return 0;
        }
        uint32_t *ptrs = (uint32_t *)ind_buf;
        if (ptrs[lblock] == 0) {
            uint32_t blk = ext2_alloc_block_u(fs);
            if (blk == 0) {
                return 0;
            }
            ptrs[lblock] = blk;
            if (ext2_meta_write_u(fs, ind_blk, ind_buf) < 0) {
                ext2_free_block_u(fs, blk);
                return 0;
            }
            di->i_blocks += fs->sectors_per_block;
            *newly_alloc = true;
            set_fresh(fs, blk, true);
        }
        return ptrs[lblock];
    }

    lblock -= ppb;
    if (lblock < ppb * ppb) {
        if (di->i_block[EXT2_DIND_BLOCK] == 0) {
            uint32_t dblk = ext2_alloc_block_u(fs);
            if (dblk == 0) {
                return 0;
            }
            if (ext2_write_block_u(fs, dblk, zero_buf) < 0) {
                ext2_free_block_u(fs, dblk);
                return 0;
            }
            di->i_block[EXT2_DIND_BLOCK] = dblk;
            di->i_blocks += fs->sectors_per_block;
        }
        uint32_t dind_blk = di->i_block[EXT2_DIND_BLOCK];
        if (ext2_meta_read_u(fs, dind_blk, dind_buf) < 0) {
            return 0;
        }
        uint32_t *dptrs = (uint32_t *)dind_buf;
        uint32_t i1 = lblock / ppb;
        uint32_t i2 = lblock % ppb;

        if (dptrs[i1] == 0) {
            uint32_t iblk = ext2_alloc_block_u(fs);
            if (iblk == 0) {
                return 0;
            }
            if (ext2_write_block_u(fs, iblk, zero_buf) < 0) {
                ext2_free_block_u(fs, iblk);
                return 0;
            }
            dptrs[i1] = iblk;
            if (ext2_meta_write_u(fs, dind_blk, dind_buf) < 0) {
                ext2_free_block_u(fs, iblk);
                return 0;
            }
            di->i_blocks += fs->sectors_per_block;
        }

        uint32_t ind_blk = dptrs[i1];
        if (ext2_meta_read_u(fs, ind_blk, ind_buf) < 0) {
            return 0;
        }
        uint32_t *ptrs = (uint32_t *)ind_buf;
        if (ptrs[i2] == 0) {
            uint32_t blk = ext2_alloc_block_u(fs);
            if (blk == 0) {
                return 0;
            }
            ptrs[i2] = blk;
            if (ext2_meta_write_u(fs, ind_blk, ind_buf) < 0) {
                ext2_free_block_u(fs, blk);
                return 0;
            }
            di->i_blocks += fs->sectors_per_block;
            *newly_alloc = true;
            set_fresh(fs, blk, true);
        }
        return ptrs[i2];
    }

    return 0;
}

/* The data blocks behind the indirect block INDBLK go, and the block with
 * them: how many blocks went, that one among them.  (ext2_io_lock held.) */
static uint32_t ext2_free_ind_u(struct ext2_fs *fs, uint32_t ind_blk) {
    uint32_t gone = 1;
    if (ext2_meta_read_u(fs, ind_blk, ind_buf) == 0) {
        const uint32_t *ptrs = (const uint32_t *)ind_buf;
        for (uint32_t i = 0; i < fs->ptrs_per_block; i++) {
            if (ptrs[i] != 0) {
                ext2_free_block_u(fs, ptrs[i]);
                gone++;
            }
        }
    }
    ext2_free_block_u(fs, ind_blk);
    return gone;
}

/* The blocks of the file from its block FROM on go, and with them an
 * indirect block that has nothing left to point at.  What the inode counts
 * goes with them.  (ext2_io_lock held; bmap_buf is not touched before the
 * first free.) */
static void ext2_free_blocks_from_u(struct ext2_fs *fs, struct ext2_inode *di, uint64_t from) {
    uint32_t ppb = fs->ptrs_per_block;
    uint32_t gone = 0;

    for (uint32_t i = from < EXT2_NDIR_BLOCKS ? (uint32_t)from : EXT2_NDIR_BLOCKS;
         i < EXT2_NDIR_BLOCKS; i++) {
        if (di->i_block[i] != 0) {
            ext2_free_block_u(fs, di->i_block[i]);
            di->i_block[i] = 0;
            gone++;
        }
    }

    /* the blocks behind the single indirect block: the file's twelfth on */
    uint32_t ind_blk = di->i_block[EXT2_IND_BLOCK];
    if (ind_blk != 0) {
        uint64_t first = from > EXT2_NDIR_BLOCKS ? from - EXT2_NDIR_BLOCKS : 0;
        if (first == 0) {
            gone += ext2_free_ind_u(fs, ind_blk);
            di->i_block[EXT2_IND_BLOCK] = 0;
        } else if (first < ppb && ext2_meta_read_u(fs, ind_blk, ind_buf) == 0) {
            uint32_t *ptrs = (uint32_t *)ind_buf;
            for (uint64_t i = first; i < ppb; i++) {
                if (ptrs[i] != 0) {
                    ext2_free_block_u(fs, ptrs[i]);
                    ptrs[i] = 0;
                    gone++;
                }
            }
            ext2_meta_write_u(fs, ind_blk, ind_buf);
        }
    }

    /* the blocks behind the double indirect block: the file's (12 + ppb)th
     * on, behind indirect blocks of its own */
    uint32_t dind_blk = di->i_block[EXT2_DIND_BLOCK];
    if (dind_blk != 0) {
        uint64_t base = EXT2_NDIR_BLOCKS + ppb;
        if (from <= base) {
            if (ext2_meta_read_u(fs, dind_blk, dind_buf) == 0) {
                const uint32_t *dptrs = (const uint32_t *)dind_buf;
                for (uint32_t i = 0; i < ppb; i++) {
                    if (dptrs[i] != 0) {
                        gone += ext2_free_ind_u(fs, dptrs[i]);
                    }
                }
            }
            ext2_free_block_u(fs, dind_blk);
            gone++;
            di->i_block[EXT2_DIND_BLOCK] = 0;
        } else if (from < base + (uint64_t)ppb * ppb &&
                   ext2_meta_read_u(fs, dind_blk, dind_buf) == 0) {
            uint32_t *dptrs = (uint32_t *)dind_buf;
            uint64_t d = from - base;
            for (uint64_t i = d / ppb; i < ppb; i++) {
                uint64_t first = i * ppb >= d ? 0 : d - i * ppb;
                if (dptrs[i] == 0) {
                    continue;
                }
                if (first == 0) {
                    gone += ext2_free_ind_u(fs, dptrs[i]);
                    dptrs[i] = 0;
                } else if (ext2_meta_read_u(fs, dptrs[i], ind_buf) == 0) {
                    uint32_t *ptrs = (uint32_t *)ind_buf;
                    for (uint64_t j = first; j < ppb; j++) {
                        if (ptrs[j] != 0) {
                            ext2_free_block_u(fs, ptrs[j]);
                            ptrs[j] = 0;
                            gone++;
                        }
                    }
                    ext2_meta_write_u(fs, dptrs[i], ind_buf);
                }
            }
            ext2_meta_write_u(fs, dind_blk, dind_buf);
        }
    }

    uint32_t count = gone * fs->sectors_per_block;
    di->i_blocks = di->i_blocks > count ? di->i_blocks - count : 0;
}

/* Whether the link DI keeps its target in its inode, and not in a block of
 * its own.  The inode says so by the blocks it has, none beyond the one of
 * its extended attributes where it has that, and not by the length of its
 * target: a short link with such a block has a block, and its words are
 * still its target.  As e2fsck tells them apart. */
static bool ext2_link_in_inode_u(const struct ext2_fs *fs, const struct ext2_inode *di) {
    uint32_t own = (di->i_file_acl != 0U) ? fs->sectors_per_block : 0U;
    return di->i_blocks == own;
}

static void ext2_free_all_blocks_u(struct ext2_fs *fs, struct ext2_inode *di) {
    if ((di->i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK) {
        /* the words of a link are its target where the inode keeps it, and
         * no blocks: they were freed as block numbers before, and a target
         * of one character freed a block of the inode table: "x" is 120 */
        if (!ext2_link_in_inode_u(fs, di) && di->i_block[0] != 0U &&
            di->i_block[0] < fs->sb.s_blocks_count) {
            ext2_free_block_u(fs, di->i_block[0]);
        }
        memset(di->i_block, 0, sizeof(di->i_block));
        di->i_blocks = 0;
        return;
    }
    ext2_free_blocks_from_u(fs, di, 0);
    di->i_blocks = 0;
}

/* --- Directory helpers --- */

static uint32_t ext2_mode_to_vfs_type(uint16_t mode) {
    uint16_t fmt = mode & EXT2_S_IFMT;
    if (fmt == EXT2_S_IFDIR) {
        return FT_DIR;
    }
    if (fmt == EXT2_S_IFREG) {
        return FT_FILE;
    }
    if (fmt == EXT2_S_IFIFO) {
        return FT_FIFO;
    }
    if (fmt == EXT2_S_IFLNK) {
        return FT_LNK;
    }
    return FT_FILE;
}

static int ext2_dir_find_u(const struct ext2_fs *fs, const struct ext2_inode *dir_di,
                         const char *name, size_t name_len, uint32_t *ino_out) {
    uint32_t num_blocks = (dir_di->i_size + fs->block_size - 1U) / fs->block_size;

    for (uint32_t lb = 0; lb < num_blocks; lb++) {
        uint32_t pblk = ext2_get_block_u(fs, dir_di, lb);
        if (pblk == 0) {
            continue;
        }
        if (ext2_meta_read_u(fs, pblk, dir_buf) < 0) {
            return -EIO;
        }

        uint32_t off = 0;
        while (off + 8U <= fs->block_size) {
            const struct ext2_dirent *de = (const struct ext2_dirent *)(dir_buf + off);
            if (de->rec_len < 8U || (de->rec_len & 3U) != 0U ||
                off + de->rec_len > fs->block_size) {
                break;
            }
            if (de->inode != 0 && de->name_len == name_len &&
                off + 8U + de->name_len <= fs->block_size &&
                memcmp(de->name, name, name_len) == 0) {
                *ino_out = de->inode;
                return 0;
            }
            off += de->rec_len;
        }
    }
    return -ENOENT;
}

static bool ext2_dir_is_empty_u(const struct ext2_fs *fs, const struct ext2_inode *dir_di) {
    uint32_t num_blocks = (dir_di->i_size + fs->block_size - 1U) / fs->block_size;

    for (uint32_t lb = 0; lb < num_blocks; lb++) {
        uint32_t pblk = ext2_get_block_u(fs, dir_di, lb);
        if (pblk == 0) {
            continue;
        }
        if (ext2_meta_read_u(fs, pblk, dir_buf) < 0) {
            return false;
        }

        uint32_t off = 0;
        while (off + 8U <= fs->block_size) {
            const struct ext2_dirent *de = (const struct ext2_dirent *)(dir_buf + off);
            if (de->rec_len < 8U || (de->rec_len & 3U) != 0U ||
                off + de->rec_len > fs->block_size) {
                break;
            }
            if (de->inode != 0) {
                bool is_dot    = (de->name_len == 1U && de->name[0] == '.');
                bool is_dotdot = (de->name_len == 2U && de->name[0] == '.' && de->name[1] == '.');
                if (!is_dot && !is_dotdot) {
                    return false;
                }
            }
            off += de->rec_len;
        }
    }
    return true;
}

static int ext2_dir_add_u(struct ext2_fs *fs, uint32_t parent_ino, struct ext2_inode *parent_di,
                        const char *name, uint32_t child_ino, uint8_t file_type) {
    size_t nlen = strlen(name);
    if (nlen == 0 || nlen > 255U) {
        return -EINVAL;
    }

    uint16_t need = (uint16_t)ALIGN_UP(8U + nlen, 4U);
    uint8_t  ft   = fs->has_filetype ? file_type : EXT2_FT_UNKNOWN;

    /* Clear HTree flag if present so e2fsck treats modified directory as linear */
    bool parent_dirty = false;
    if (parent_di->i_flags & EXT2_INDEX_FL) {
        parent_di->i_flags &= ~EXT2_INDEX_FL;
        parent_dirty = true;
    }

    uint32_t num_blocks = (parent_di->i_size + fs->block_size - 1U) / fs->block_size;

    for (uint32_t lb = 0; lb < num_blocks; lb++) {
        uint32_t pblk = ext2_get_block_u(fs, parent_di, lb);
        if (pblk == 0) {
            continue;
        }
        int rc = ext2_meta_read_u(fs, pblk, dir_buf);
        if (rc < 0) {
            return rc;
        }

        uint32_t off = 0;
        while (off + 8U <= fs->block_size) {
            struct ext2_dirent *de = (struct ext2_dirent *)(dir_buf + off);
            if (de->rec_len < 8U || (de->rec_len & 3U) != 0U ||
                off + de->rec_len > fs->block_size) {
                break;
            }

            if (de->inode == 0 && de->rec_len >= need) {
                de->inode     = child_ino;
                de->name_len  = (uint8_t)nlen;
                de->file_type = ft;
                memcpy(de->name, name, nlen);
                rc = ext2_meta_write_u(fs, pblk, dir_buf);
                if (rc == 0 && parent_dirty) {
                    rc = ext2_write_inode_u(fs, parent_ino, parent_di, false);
                }
                return rc;
            }

            if (de->inode != 0) {
                uint16_t actual = (uint16_t)ALIGN_UP(8U + de->name_len, 4U);
                if (de->rec_len >= actual + need) {
                    uint16_t slack = (uint16_t)(de->rec_len - actual);
                    de->rec_len = actual;

                    struct ext2_dirent *nde = (struct ext2_dirent *)(dir_buf + off + actual);
                    nde->inode     = child_ino;
                    nde->rec_len   = slack;
                    nde->name_len  = (uint8_t)nlen;
                    nde->file_type = ft;
                    memcpy(nde->name, name, nlen);

                    rc = ext2_meta_write_u(fs, pblk, dir_buf);
                    if (rc == 0 && parent_dirty) {
                        rc = ext2_write_inode_u(fs, parent_ino, parent_di, false);
                    }
                    return rc;
                }
            }

            off += de->rec_len;
        }
    }

    /* No slack in existing blocks: allocate a new directory block */
    bool newly_alloc = false;
    uint32_t new_pblk = ext2_get_or_alloc_block_u(fs, parent_di, num_blocks, &newly_alloc);
    if (new_pblk == 0) {
        return -ENOSPC;
    }

    memset(dir_buf, 0, fs->block_size);
    struct ext2_dirent *nde = (struct ext2_dirent *)dir_buf;
    nde->inode     = child_ino;
    nde->rec_len   = (uint16_t)fs->block_size;
    nde->name_len  = (uint8_t)nlen;
    nde->file_type = ft;
    memcpy(nde->name, name, nlen);

    int rc = ext2_meta_write_u(fs, new_pblk, dir_buf);
    if (rc < 0) {
        return rc;
    }
    set_fresh(fs, new_pblk, false); /* the disk has the block's first entry */

    parent_di->i_size = (num_blocks + 1U) * fs->block_size;
    return ext2_write_inode_u(fs, parent_ino, parent_di, false);
}

static int ext2_dir_remove_u(struct ext2_fs *fs, uint32_t parent_ino, struct ext2_inode *parent_di,
                           const char *name) {
    size_t nlen = strlen(name);
    uint32_t num_blocks = (parent_di->i_size + fs->block_size - 1U) / fs->block_size;

    for (uint32_t lb = 0; lb < num_blocks; lb++) {
        uint32_t pblk = ext2_get_block_u(fs, parent_di, lb);
        if (pblk == 0) {
            continue;
        }
        int rc = ext2_meta_read_u(fs, pblk, dir_buf);
        if (rc < 0) {
            return rc;
        }

        uint32_t off = 0;
        struct ext2_dirent *prev = NULL;
        while (off + 8U <= fs->block_size) {
            struct ext2_dirent *de = (struct ext2_dirent *)(dir_buf + off);
            if (de->rec_len < 8U || (de->rec_len & 3U) != 0U ||
                off + de->rec_len > fs->block_size) {
                break;
            }
            if (de->inode != 0 && de->name_len == nlen &&
                off + 8U + de->name_len <= fs->block_size &&
                memcmp(de->name, name, nlen) == 0) {
                if (prev != NULL) {
                    prev->rec_len = (uint16_t)(prev->rec_len + de->rec_len);
                } else {
                    de->inode = 0;
                }
                rc = ext2_meta_write_u(fs, pblk, dir_buf);
                if (rc == 0 && (parent_di->i_flags & EXT2_INDEX_FL)) {
                    parent_di->i_flags &= ~EXT2_INDEX_FL;
                    rc = ext2_write_inode_u(fs, parent_ino, parent_di, false);
                }
                return rc;
            }
            prev = de;
            off += de->rec_len;
        }
    }
    return -ENOENT;
}

/* The type a directory entry keeps for an inode: a file's, a directory's,
 * or none where the filesystem has no others */
static uint8_t ext2_dir_type_of(const struct ext2_inode *di) {
    uint16_t fmt = di->i_mode & EXT2_S_IFMT;
    if (fmt == EXT2_S_IFDIR) {
        return EXT2_FT_DIR;
    }
    if (fmt == EXT2_S_IFREG) {
        return EXT2_FT_REG_FILE;
    }
    if (fmt == EXT2_S_IFIFO) {
        return EXT2_FT_FIFO;
    }
    if (fmt == EXT2_S_IFLNK) {
        return EXT2_FT_SYMLINK;
    }
    return EXT2_FT_UNKNOWN;
}

/* The inode a directory's ".." names is set to PARENT.  A directory is made
 * with "." and ".." first, so the first block has it. */
static int ext2_dir_set_dotdot_u(const struct ext2_fs *fs, const struct ext2_inode *dir_di,
                                 uint32_t parent) {
    uint32_t pblk = ext2_get_block_u(fs, dir_di, 0);
    if (pblk == 0) {
        return -EIO;
    }
    int rc = ext2_meta_read_u(fs, pblk, dir_buf);
    if (rc < 0) {
        return rc;
    }
    uint32_t off = 0;
    while (off + 8U <= fs->block_size) {
        struct ext2_dirent *de = (struct ext2_dirent *)(dir_buf + off);
        if (de->rec_len < 8U || (de->rec_len & 3U) != 0U ||
            off + de->rec_len > fs->block_size) {
            break;
        }
        if (de->inode != 0 && de->name_len == 2U && de->name[0] == '.' && de->name[1] == '.') {
            de->inode = parent;
            return ext2_meta_write_u(fs, pblk, dir_buf);
        }
        off += de->rec_len;
    }
    return -EIO;
}

/* Whether DIR is ANCESTOR or lies under it, by the ".." of each up to the
 * root.  A directory that cannot be read counts as under: the caller is
 * about to move ANCESTOR, and will not put it below a place it cannot see
 * the end of. */
static bool ext2_dir_is_under_u(const struct ext2_fs *fs, uint32_t dir, uint32_t ancestor) {
    uint32_t cur = dir;
    for (int depth = 0; depth < 64; depth++) {
        if (cur == ancestor) {
            return true;
        }
        if (cur == EXT2_ROOT_INO) {
            return false;
        }
        struct ext2_inode di;
        uint32_t up = 0;
        if (ext2_read_inode_u(fs, cur, &di) < 0 ||
            ext2_dir_find_u(fs, &di, "..", 2U, &up) < 0) {
            return true;
        }
        if (up == 0 || up == cur) {
            return false;
        }
        cur = up;
    }
    return true;
}

/* --- Path walking --- */

/* What the link DI names: in BUF, with its end, as far as BUFSZ holds it, and
 * how many characters that is.  (ext2_io_lock held.) */
static int ext2_link_target_u(const struct ext2_fs *fs, const struct ext2_inode *di,
                              char *buf, size_t bufsz) {
    if ((di->i_mode & EXT2_S_IFMT) != EXT2_S_IFLNK) {
        return -EINVAL;
    }
    uint32_t len = di->i_size;
    if (len == 0U || len >= bufsz || len >= fs->block_size) {
        return -ENAMETOOLONG;
    }
    if (ext2_link_in_inode_u(fs, di)) {
        if (len >= EXT2_LINK_IN_INODE) {
            return -EIO;
        }
        memcpy(buf, di->i_block, len);
    } else {
        if (di->i_block[0] == 0U || di->i_block[0] >= fs->sb.s_blocks_count) {
            return -EIO;
        }
        int rc = ext2_read_block_u(fs, di->i_block[0], dir_buf);
        if (rc < 0) {
            return rc;
        }
        memcpy(buf, dir_buf, len);
    }
    buf[len] = '\0';
    return (int)len;
}

/* PATH from the directory START to the inode it names, the last name taken
 * for what it is, a link included: following that is for the one who asked
 * for the path.  A link met before the last name is gone through: its target
 * is taken from the root of the filesystem where it is absolute, as every
 * absolute target is on a disk, and from the directory the link is in where
 * it is not, and what followed the link's name is walked on from there.  At
 * the most DEPTH links, one inside another; then -ELOOP. */
static int ext2_walk_from_u(const struct ext2_fs *fs, uint32_t start, const char *path,
                            int depth, uint32_t *ino_out) {
    uint32_t cur_ino = start;
    const char *p = path;
    while (*p) {
        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }

        const char *name = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t len = (size_t)(p - name);
        while (*p == '/') {
            p++;
        }

        struct ext2_inode cur_di;
        int rc = ext2_read_inode_u(fs, cur_ino, &cur_di);
        if (rc < 0) {
            return rc;
        }
        if ((cur_di.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) {
            return -ENOTDIR;
        }
        /* a directory of the way lets itself be searched, by its bits and
         * its owner, by the thread that asked for the path */
        rc = fs_may_search((uint32_t)cur_di.i_mode, (uint32_t)cur_di.i_uid, (uint32_t)cur_di.i_gid);
        if (rc < 0) {
            return rc;
        }

        uint32_t next_ino = 0;
        rc = ext2_dir_find_u(fs, &cur_di, name, len, &next_ino);
        if (rc < 0) {
            return rc;
        }
        if (*p == '\0') {
            cur_ino = next_ino;
            break;
        }

        struct ext2_inode next_di;
        rc = ext2_read_inode_u(fs, next_ino, &next_di);
        if (rc < 0) {
            return rc;
        }
        if ((next_di.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK) {
            if (depth <= 0) {
                return -ELOOP;
            }
            char target[PATH_MAX];
            char through[PATH_MAX];
            rc = ext2_link_target_u(fs, &next_di, target, sizeof(target));
            if (rc < 0) {
                return rc;
            }
            size_t tlen = (size_t)rc;
            if (tlen + 1U + strlen(p) >= sizeof(through)) {
                return -ENAMETOOLONG;
            }
            memcpy(through, target, tlen);
            through[tlen] = '/';
            strcpy(through + tlen + 1U, p);
            uint32_t base = (target[0] == '/') ? EXT2_ROOT_INO : cur_ino;
            return ext2_walk_from_u(fs, base, through, depth - 1, ino_out);
        }
        cur_ino = next_ino;
    }

    *ino_out = cur_ino;
    return 0;
}

static int ext2_walk_path(const struct ext2_fs *fs, const char *relpath, uint32_t *ino_out) {
    if (!relpath || relpath[0] == '\0') {
        *ino_out = EXT2_ROOT_INO;
        return 0;
    }
    return ext2_walk_from_u(fs, EXT2_ROOT_INO, relpath, EXT2_LINK_DEPTH, ino_out);
}

static int ext2_resolve_parent(const struct ext2_fs *fs, const char *relpath,
                               uint32_t *parent_ino_out, char *leaf_out) {
    if (!relpath || relpath[0] == '\0') {
        return -EINVAL;
    }

    const char *last_slash = NULL;
    for (const char *q = relpath; *q; q++) {
        if (*q == '/') {
            last_slash = q;
        }
    }

    const char *leaf = last_slash ? (last_slash + 1) : relpath;
    size_t leaf_len = strlen(leaf);
    if (leaf_len == 0 || leaf_len >= NAME_MAX ||
        strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        return -EINVAL;
    }
    memcpy(leaf_out, leaf, leaf_len + 1);

    if (!last_slash) {
        *parent_ino_out = EXT2_ROOT_INO;
        return 0;
    }

    size_t plen = (size_t)(last_slash - relpath);
    if (plen >= PATH_MAX) {
        return -EINVAL;
    }
    char pbuf[PATH_MAX];
    memcpy(pbuf, relpath, plen);
    pbuf[plen] = '\0';

    uint32_t parent_ino = 0;
    int rc = ext2_walk_path(fs, pbuf, &parent_ino);
    if (rc < 0) {
        return rc;
    }

    struct ext2_inode pdi;
    rc = ext2_read_inode_u(fs, parent_ino, &pdi);
    if (rc < 0) {
        return rc;
    }
    if ((pdi.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        return -ENOTDIR;
    }

    *parent_ino_out = parent_ino;
    return 0;
}

static struct inode *ext2_make_vfs_inode(struct vfs_mount *mnt, struct ext2_fs *fs,
                                         uint32_t ino, const struct ext2_inode *di,
                                         const char *relpath) {
    struct inode *in = (struct inode *)kzalloc(sizeof(*in));
    if (!in) {
        return NULL;
    }

    in->ino       = ino;
    in->type      = ext2_mode_to_vfs_type(di->i_mode);
    in->size      = di->i_size;
    in->nlink     = di->i_links_count;
    in->refcnt    = 1;
    in->ephemeral = true;
    in->mount     = mnt;
    in->fs_priv   = fs;
    /* what the disk says the file was given: its permission bits, and the
     * second of its last change (the filesystem has no finer time) */
    in->mode      = (uint32_t)di->i_mode & 07777U;
    in->mtime_ns  = (uint64_t)di->i_mtime * 1000000000UL;
    in->uid       = di->i_uid;
    in->gid       = di->i_gid;

    const char *base = "disk";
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

/* --- VFS operations --- */

static int ext2_lookup_l(struct vfs_mount *mnt, const char *relpath, struct inode **out) {

    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    if (!fs || !fs->mounted) {
        return -EIO;
    }

    uint32_t ino = 0;
    int rc = ext2_walk_path(fs, relpath, &ino);
    if (rc < 0) {
        return rc;
    }

    struct ext2_inode di;
    rc = ext2_read_inode_u(fs, ino, &di);
    if (rc < 0) {
        return rc;
    }

    struct inode *in = ext2_make_vfs_inode(mnt, fs, ino, &di, relpath);
    if (!in) {
        return -ENOMEM;
    }
    *out = in;
    return 0;
}

static int ext2_create_l(struct vfs_mount *mnt, const char *relpath, uint32_t type,
                         uint32_t mode, struct inode **out) {

    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    if (!fs || !fs->mounted) {
        return -EIO;
    }
    if (type != FT_FILE && type != FT_DIR && type != FT_FIFO) {
        return -EINVAL;
    }

    uint32_t parent_ino = 0;
    char leaf[NAME_MAX];
    int rc = ext2_resolve_parent(fs, relpath, &parent_ino, leaf);
    if (rc < 0) {
        return rc;
    }

    struct ext2_inode parent_di;
    rc = ext2_read_inode_u(fs, parent_ino, &parent_di);
    if (rc < 0) {
        return rc;
    }

    uint32_t existing = 0;
    if (ext2_dir_find_u(fs, &parent_di, leaf, strlen(leaf), &existing) == 0) {
        return -EEXIST;
    }

    bool is_dir = (type == FT_DIR);
    uint32_t new_ino = ext2_alloc_inode_u(fs, is_dir);
    if (new_ino == 0) {
        return -ENOSPC;
    }

    struct ext2_inode new_di;
    memset(&new_di, 0, sizeof(new_di));
    /* what the file was given: its bits, as asked for less the umask, and
     * now for the times the filesystem keeps, to the second */
    uint32_t bits = mode & 07777U;
    uint32_t now = (uint32_t)timer_walltime_s();
    /* the one who makes it owns it: the disk keeps sixteen bits of an id,
     * and the calls that change an identity give none above that */
    uint32_t fsuid, fsgid;
    bool root;
    fs_caller_identity(&fsuid, &fsgid, &root);
    new_di.i_uid = (uint16_t)fsuid;
    new_di.i_gid = (uint16_t)fsgid;
    new_di.i_atime = now;
    new_di.i_ctime = now;
    new_di.i_mtime = now;

    if (is_dir) {
        uint32_t dir_blk = ext2_alloc_block_u(fs);
        if (dir_blk == 0) {
            ext2_free_inode_u(fs, new_ino, true);
            return -ENOSPC;
        }

        uint8_t ft = fs->has_filetype ? EXT2_FT_DIR : EXT2_FT_UNKNOWN;
        memset(dir_buf, 0, fs->block_size);

        struct ext2_dirent *dot = (struct ext2_dirent *)dir_buf;
        dot->inode     = new_ino;
        dot->rec_len   = 12U;
        dot->name_len  = 1U;
        dot->file_type = ft;
        dot->name[0]   = '.';

        struct ext2_dirent *dotdot = (struct ext2_dirent *)(dir_buf + 12U);
        dotdot->inode     = parent_ino;
        dotdot->rec_len   = (uint16_t)(fs->block_size - 12U);
        dotdot->name_len  = 2U;
        dotdot->file_type = ft;
        dotdot->name[0]   = '.';
        dotdot->name[1]   = '.';

        rc = ext2_meta_write_u(fs, dir_blk, dir_buf);
        if (rc < 0) {
            ext2_free_block_u(fs, dir_blk);
            ext2_free_inode_u(fs, new_ino, true);
            return rc;
        }

        new_di.i_mode        = (uint16_t)(EXT2_S_IFDIR | bits);
        new_di.i_links_count = 2U;
        new_di.i_size        = fs->block_size;
        new_di.i_blocks      = fs->sectors_per_block;
        new_di.i_block[0]    = dir_blk;
    } else if (type == FT_FIFO) {
        /* a named pipe: an inode with nothing to it but its kind */
        new_di.i_mode        = (uint16_t)(EXT2_S_IFIFO | bits);
        new_di.i_links_count = 1U;
        new_di.i_size        = 0;
        new_di.i_blocks      = 0;
    } else {
        new_di.i_mode        = (uint16_t)(EXT2_S_IFREG | bits);
        new_di.i_links_count = 1U;
        new_di.i_size        = 0;
        new_di.i_blocks      = 0;
    }

    rc = ext2_write_inode_u(fs, new_ino, &new_di, true);
    if (rc < 0) {
        ext2_free_all_blocks_u(fs, &new_di);
        ext2_free_inode_u(fs, new_ino, is_dir);
        return rc;
    }

    /* Re-read parent inode cleanly before inserting entry */
    rc = ext2_read_inode_u(fs, parent_ino, &parent_di);
    if (rc < 0) {
        ext2_free_all_blocks_u(fs, &new_di);
        ext2_free_inode_u(fs, new_ino, is_dir);
        return rc;
    }

    rc = ext2_dir_add_u(fs, parent_ino, &parent_di, leaf, new_ino,
                      ext2_dir_type_of(&new_di));
    if (rc < 0) {
        ext2_free_all_blocks_u(fs, &new_di);
        ext2_free_inode_u(fs, new_ino, is_dir);
        return rc;
    }

    if (is_dir) {
        rc = ext2_read_inode_u(fs, parent_ino, &parent_di);
        if (rc == 0) {
            parent_di.i_links_count++;
            ext2_write_inode_u(fs, parent_ino, &parent_di, false);
        }
    }

    if (out) {
        struct inode *in = ext2_make_vfs_inode(mnt, fs, new_ino, &new_di, relpath);
        if (!in) {
            return -ENOMEM;
        }
        *out = in;
    }
    return 0;
}

/* A link at RELPATH, naming TARGET: an inode of the kind of a link, with the
 * target in it where it is short and in one block of its own where it is
 * not, and a directory entry of the link's kind.  (ext2_io_lock held.) */
static int ext2_symlink_l(struct vfs_mount *mnt, const char *relpath, const char *target,
                          struct inode **out) {
    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    if (!fs || !fs->mounted) {
        return -EIO;
    }
    size_t tlen = strlen(target);
    if (tlen == 0 || tlen >= PATH_MAX || tlen >= fs->block_size) {
        return -ENAMETOOLONG;
    }

    uint32_t parent_ino = 0;
    char leaf[NAME_MAX];
    int rc = ext2_resolve_parent(fs, relpath, &parent_ino, leaf);
    if (rc < 0) {
        return rc;
    }

    struct ext2_inode parent_di;
    rc = ext2_read_inode_u(fs, parent_ino, &parent_di);
    if (rc < 0) {
        return rc;
    }

    uint32_t existing = 0;
    if (ext2_dir_find_u(fs, &parent_di, leaf, strlen(leaf), &existing) == 0) {
        return -EEXIST;
    }

    uint32_t new_ino = ext2_alloc_inode_u(fs, false);
    if (new_ino == 0) {
        return -ENOSPC;
    }

    struct ext2_inode new_di;
    memset(&new_di, 0, sizeof(new_di));
    uint32_t now = (uint32_t)timer_walltime_s();
    new_di.i_mode = (uint16_t)(EXT2_S_IFLNK | 0777U);
    new_di.i_atime = now;
    new_di.i_ctime = now;
    new_di.i_mtime = now;
    new_di.i_links_count = 1U;
    new_di.i_size = (uint32_t)tlen;

    if (tlen < EXT2_LINK_IN_INODE) {
        memcpy(new_di.i_block, target, tlen);
    } else {
        uint32_t blk = ext2_alloc_block_u(fs);
        if (blk == 0) {
            ext2_free_inode_u(fs, new_ino, false);
            return -ENOSPC;
        }
        memset(dir_buf, 0, fs->block_size);
        memcpy(dir_buf, target, tlen);
        rc = ext2_write_block_u(fs, blk, dir_buf);
        if (rc < 0) {
            ext2_free_block_u(fs, blk);
            ext2_free_inode_u(fs, new_ino, false);
            return rc;
        }
        new_di.i_block[0] = blk;
        new_di.i_blocks = fs->sectors_per_block;
    }

    rc = ext2_write_inode_u(fs, new_ino, &new_di, true);
    if (rc < 0) {
        ext2_free_all_blocks_u(fs, &new_di);
        ext2_free_inode_u(fs, new_ino, false);
        return rc;
    }

    rc = ext2_read_inode_u(fs, parent_ino, &parent_di);
    if (rc == 0) {
        rc = ext2_dir_add_u(fs, parent_ino, &parent_di, leaf, new_ino, ext2_dir_type_of(&new_di));
    }
    if (rc < 0) {
        ext2_free_all_blocks_u(fs, &new_di);
        ext2_free_inode_u(fs, new_ino, false);
        return rc;
    }

    if (out) {
        struct inode *in = ext2_make_vfs_inode(mnt, fs, new_ino, &new_di, relpath);
        if (!in) {
            return -ENOMEM;
        }
        *out = in;
    }
    return 0;
}

/* The blocks, the number and the pages of the inode INO go: it is nobody's.
 * A directory when IS_DIR.  DI is the inode as the disk has it, read there
 * when NULL.  (ext2_io_lock held.) */
static int ext2_inode_free_u(struct vfs_mount *mnt, uint32_t ino,
                             struct ext2_inode *di, bool is_dir) {
    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    struct ext2_inode read;
    if (!di) {
        int rc = ext2_read_inode_u(fs, ino, &read);
        if (rc < 0) {
            return rc;
        }
        di = &read;
    }
    ext2_free_all_blocks_u(fs, di);
    /* the block of its extended attributes goes with the inode: another
     * system put it there, and no file names it any more */
    if (di->i_file_acl != 0U) {
        ext2_free_block_u(fs, di->i_file_acl);
    }
    memset(di, 0, sizeof(*di));
    int rc = ext2_write_inode_u(fs, ino, di, false);
    if (rc < 0) {
        return rc;
    }
    ext2_free_inode_u(fs, ino, is_dir);
    struct pc_key key = { mnt, ino };
    pagecache_invalidate(key);
    return 0;
}

/* link(2): the file whose kernel inode is SRC is named NEWREL from now on as
 * well: a directory entry more, and one more in the count of the inode's
 * names.  A directory is not linked, as in Linux: its names are the entries
 * that make it a directory, and nothing else keeps the count.  The entry goes
 * in first, and the count after it: cut in between, the disk tells one name
 * too few, which fsck knows to count again.  (ext2_io_lock held.) */
static int ext2_link_l(struct vfs_mount *mnt, struct inode *src, const char *newrel) {
    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    if (!fs || !fs->mounted) {
        return -EIO;
    }

    uint32_t src_ino = src->ino;
    if (src_ino == EXT2_ROOT_INO) {
        return -EPERM;
    }
    struct ext2_inode src_di;
    int rc = ext2_read_inode_u(fs, src_ino, &src_di);
    if (rc < 0) {
        return rc;
    }
    if ((src_di.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR) {
        return -EPERM;
    }
    if (src_di.i_links_count == 0U) {
        return -ENOENT; /* let go of every name, and still held by something */
    }
    if (src_di.i_links_count == 0xFFFFU) {
        return -EMLINK; /* the disk has no more room in its count */
    }

    uint32_t new_parent = 0;
    char new_leaf[NAME_MAX];
    rc = ext2_resolve_parent(fs, newrel, &new_parent, new_leaf);
    if (rc < 0) {
        return rc;
    }
    struct ext2_inode new_pdi;
    rc = ext2_read_inode_u(fs, new_parent, &new_pdi);
    if (rc < 0) {
        return rc;
    }

    uint32_t existing = 0;
    if (ext2_dir_find_u(fs, &new_pdi, new_leaf, strlen(new_leaf), &existing) == 0) {
        return -EEXIST;
    }

    uint32_t now = (uint32_t)timer_walltime_s();
    rc = ext2_dir_add_u(fs, new_parent, &new_pdi, new_leaf, src_ino, ext2_dir_type_of(&src_di));
    if (rc < 0) {
        return rc;
    }

    src_di.i_links_count++;
    src_di.i_ctime = now;
    rc = ext2_write_inode_u(fs, src_ino, &src_di, false);
    if (rc < 0) {
        return rc;
    }
    new_pdi.i_mtime = now;
    new_pdi.i_ctime = now;
    return ext2_write_inode_u(fs, new_parent, &new_pdi, false);
}

/* A name of the inode INO, a directory when IS_DIR, which DI is as the disk
 * has it, is gone: an unlink, or a rename over the name.  A file that another
 * name names still keeps its inode, its blocks and its number, with one name
 * fewer.  With the last of its names it goes as it always did: an open
 * descriptor, a mapping or a working directory may hold the inode, and then
 * its blocks and its number wait for the last of them: till then it is a file
 * deleted on the disk, with no name, and it reads and writes on.  A directory
 * has no name beside the ones that make it one, and goes.  (ext2_io_lock
 * held.) */
static int ext2_inode_let_go_u(struct vfs_mount *mnt, uint32_t ino,
                               struct ext2_inode *di, bool is_dir) {
    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    if (!is_dir && di->i_links_count > 1U) {
        di->i_links_count--;
        di->i_ctime = (uint32_t)timer_walltime_s();
        return ext2_write_inode_u(fs, ino, di, false);
    }
    if (fs_mount_inodes_detached(mnt, ino) > 0) {
        di->i_links_count = 0;
        di->i_dtime = (uint32_t)timer_walltime_s();
        return ext2_write_inode_u(fs, ino, di, false);
    }
    return ext2_inode_free_u(mnt, ino, di, is_dir);
}

static int ext2_unlink_l(struct vfs_mount *mnt, const char *relpath) {

    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    if (!fs || !fs->mounted) {
        return -EIO;
    }

    uint32_t parent_ino = 0;
    char leaf[NAME_MAX];
    int rc = ext2_resolve_parent(fs, relpath, &parent_ino, leaf);
    if (rc < 0) {
        return rc;
    }

    struct ext2_inode parent_di;
    rc = ext2_read_inode_u(fs, parent_ino, &parent_di);
    if (rc < 0) {
        return rc;
    }

    uint32_t target_ino = 0;
    rc = ext2_dir_find_u(fs, &parent_di, leaf, strlen(leaf), &target_ino);
    if (rc < 0) {
        return rc;
    }
    if (target_ino == EXT2_ROOT_INO) {
        return -EPERM;
    }

    struct ext2_inode target_di;
    rc = ext2_read_inode_u(fs, target_ino, &target_di);
    if (rc < 0) {
        return rc;
    }

    bool is_dir = ((target_di.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
    if (is_dir && !ext2_dir_is_empty_u(fs, &target_di)) {
        return -ENOTEMPTY;
    }

    rc = ext2_dir_remove_u(fs, parent_ino, &parent_di, leaf);
    if (rc < 0) {
        return rc;
    }

    if (is_dir) {
        if (ext2_read_inode_u(fs, parent_ino, &parent_di) == 0) {
            if (parent_di.i_links_count > 0) {
                parent_di.i_links_count--;
            }
            ext2_write_inode_u(fs, parent_ino, &parent_di, false);
        }
    }

    return ext2_inode_let_go_u(mnt, target_ino, &target_di, is_dir);
}

/* rename(2): the file or directory OLDREL names is named NEWREL from now on,
 * in place of what NEWREL named.  What was under the new name is let go as
 * an unlink lets go a file: an empty directory too, and a directory only
 * over a directory, a file only over a file.  A directory that changes
 * parent keeps ".." right, and each parent's count.  The old entry is taken
 * out after the new one is in, so a look in between finds the inode twice
 * and never not at all.  When there is no room for the new name in its
 * directory, the rename fails with what was under that name already gone. */
static int ext2_rename_l(struct vfs_mount *mnt, const char *oldrel, const char *newrel) {
    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    if (!fs || !fs->mounted) {
        return -EIO;
    }

    uint32_t old_parent = 0;
    uint32_t new_parent = 0;
    char old_leaf[NAME_MAX];
    char new_leaf[NAME_MAX];
    int rc = ext2_resolve_parent(fs, oldrel, &old_parent, old_leaf);
    if (rc < 0) {
        return rc;
    }
    rc = ext2_resolve_parent(fs, newrel, &new_parent, new_leaf);
    if (rc < 0) {
        return rc;
    }

    struct ext2_inode old_pdi;
    rc = ext2_read_inode_u(fs, old_parent, &old_pdi);
    if (rc < 0) {
        return rc;
    }
    uint32_t src_ino = 0;
    rc = ext2_dir_find_u(fs, &old_pdi, old_leaf, strlen(old_leaf), &src_ino);
    if (rc < 0) {
        return rc;
    }
    if (src_ino == EXT2_ROOT_INO) {
        return -EBUSY;
    }
    struct ext2_inode src_di;
    rc = ext2_read_inode_u(fs, src_ino, &src_di);
    if (rc < 0) {
        return rc;
    }
    bool src_dir = ((src_di.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
    bool same_parent = (old_parent == new_parent);
    if (same_parent && strcmp(old_leaf, new_leaf) == 0) {
        return 0; /* the same entry: nothing to do */
    }

    /* The new name's parent: the old one's inode when both names are in one
     * directory, so that what one change makes the other sees */
    struct ext2_inode new_pdi;
    struct ext2_inode *npdi = &old_pdi;
    if (!same_parent) {
        rc = ext2_read_inode_u(fs, new_parent, &new_pdi);
        if (rc < 0) {
            return rc;
        }
        npdi = &new_pdi;
    }
    if (src_dir && ext2_dir_is_under_u(fs, new_parent, src_ino)) {
        return -EINVAL; /* a directory does not go under itself */
    }

    uint32_t dst_ino = 0;
    if (ext2_dir_find_u(fs, npdi, new_leaf, strlen(new_leaf), &dst_ino) == 0) {
        struct ext2_inode dst_di;
        rc = ext2_read_inode_u(fs, dst_ino, &dst_di);
        if (rc < 0) {
            return rc;
        }
        bool dst_dir = ((dst_di.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
        if (dst_dir && !src_dir) {
            return -EISDIR;
        }
        if (!dst_dir && src_dir) {
            return -ENOTDIR;
        }
        if (dst_dir && !ext2_dir_is_empty_u(fs, &dst_di)) {
            return -ENOTEMPTY;
        }
        rc = ext2_dir_remove_u(fs, new_parent, npdi, new_leaf);
        if (rc < 0) {
            return rc;
        }
        if (dst_dir && npdi->i_links_count > 0) {
            npdi->i_links_count--; /* its ".." named the parent */
        }
        rc = ext2_inode_let_go_u(mnt, dst_ino, &dst_di, dst_dir);
        if (rc < 0) {
            return rc;
        }
    }

    uint32_t now = (uint32_t)timer_walltime_s();
    rc = ext2_dir_add_u(fs, new_parent, npdi, new_leaf, src_ino,
                        ext2_dir_type_of(&src_di));
    if (rc < 0) {
        return rc;
    }
    rc = ext2_dir_remove_u(fs, old_parent, &old_pdi, old_leaf);
    if (rc < 0) {
        return rc;
    }
    if (src_dir && !same_parent) {
        rc = ext2_dir_set_dotdot_u(fs, &src_di, new_parent);
        if (rc < 0) {
            return rc;
        }
        if (old_pdi.i_links_count > 0) {
            old_pdi.i_links_count--;
        }
        npdi->i_links_count++; /* the directory's ".." names it now */
    }

    src_di.i_ctime = now;
    old_pdi.i_mtime = now;
    old_pdi.i_ctime = now;
    npdi->i_mtime = now;
    npdi->i_ctime = now;
    rc = ext2_write_inode_u(fs, src_ino, &src_di, false);
    if (rc < 0) {
        return rc;
    }
    rc = ext2_write_inode_u(fs, old_parent, &old_pdi, false);
    if (rc < 0) {
        return rc;
    }
    if (same_parent) {
        return 0; /* the one parent's inode is written */
    }
    return ext2_write_inode_u(fs, new_parent, &new_pdi, false);
}

/* Page-cache fill callback: read one 4 KiB page of file data (blocks beyond
 * EOF / holes are zero-filled).  Called with no page-cache lock held, so
 * ext2_io_lock is acquired here without inverting against pc_lock. */
static int ext2_fill_page(struct vfs_mount *mnt, uint32_t ino, uint32_t pgidx,
                          void *page_va) {
    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    if (!fs || !fs->mounted) {
        return -EIO;
    }
    acquire_sleep(&ext2_io_lock);
    struct ext2_inode di;
    int rc = ext2_read_inode_u(fs, ino, &di);
    if (rc < 0) {
        release_sleep(&ext2_io_lock);
        return rc;
    }

    /* A page that lies whole beyond the end of the file is not the file's.  A
     * reader that asks for one saw the file's size before a cut came, and is
     * told: the zeros of a page the file no longer has are not put in the
     * cache as its page.  (They were, and a mapping made when the file was
     * whole read them.)  A write is given the page of zeros, and makes from it
     * the file's page. */
    if (di.i_size <= (uint64_t)pgidx * PAGE_SIZE) {
        release_sleep(&ext2_io_lock);
        return PC_PAGE_GONE;
    }

    memset(page_va, 0, PAGE_SIZE);
    uint32_t blocks_per_page = PAGE_SIZE / fs->block_size;
    int err = 0;
    for (uint32_t i = 0; i < blocks_per_page; i++) {
        uint32_t lblock = pgidx * blocks_per_page + i;
        uint32_t pblk = ext2_get_block_u(fs, &di, lblock);
        if (pblk == 0) {
            continue; /* hole reads as zeros */
        }
        if (is_fresh(fs, pblk)) {
            /* Given to the file and not written back: the data is in the page
             * cache, and the disk holds what an earlier file left. */
            continue;
        }
        rc = ext2_read_block_u(fs, pblk, (uint8_t *)page_va + i * fs->block_size);
        if (rc < 0) {
            err = rc;
            break;
        }
    }
    /* What lies past the end of the file on the page reads as zeros, as it
     * does on Linux: a block may hold what an earlier, longer file left */
    if (err == 0) {
        uint64_t page_end = ((uint64_t)pgidx + 1U) * PAGE_SIZE;
        if (di.i_size < page_end) {
            uint32_t from = di.i_size > pgidx * PAGE_SIZE
                                ? (uint32_t)(di.i_size - pgidx * PAGE_SIZE) : 0U;
            memset((uint8_t *)page_va + from, 0, PAGE_SIZE - from);
        }
    }
    release_sleep(&ext2_io_lock);
    return err;
}

/* Page-cache writeback callback: write one dirty 4 KiB page through the
 * block map.  The page cache holds no lock when it calls, and the page it
 * hands over holds nothing of the file's: between its taking the page and
 * this, the file may have been cut, or let go of its name and its number
 * given to another file.  A file is cut and let go of under ext2_io_lock, so
 * under it the page is asked for again, and is written only if it is still
 * the file's page.  (A writeback that did not ask wrote an old page of a
 * file cut to nothing back into it, and made it two pages of a hole.)  The
 * file's size is not touched: a write says it a moment after it makes its
 * page dirty, and the page may be flushed in that moment.  Nor are a file's
 * first twelve blocks, which a write keeps in its own copy of the inode till
 * it is done: a page flushed in between has no block on the disk yet, and is
 * left dirty (-EAGAIN) for the flush after the write. */
static int ext2_writeback_page(struct vfs_mount *mnt, uint32_t ino, uint32_t pgidx,
                               void *page_va) {
    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    if (!fs || !fs->mounted) {
        return -EIO;
    }
    struct pc_key key = { mnt, ino };
    acquire_sleep(&ext2_io_lock);
    if (!pagecache_page_is_current(key, pgidx, page_va)) {
        release_sleep(&ext2_io_lock);
        return 0;
    }
    struct ext2_inode di;
    int rc = ext2_read_inode_u(fs, ino, &di);
    if (rc < 0) {
        release_sleep(&ext2_io_lock);
        return rc;
    }

    uint32_t blocks_per_page = PAGE_SIZE / fs->block_size;
    int err = 0;
    bool placed = false; /* a block of the page is on the disk */
    for (uint32_t i = 0; i < blocks_per_page; i++) {
        uint32_t lblock = pgidx * blocks_per_page + i;
        uint32_t pblk = ext2_get_block_u(fs, &di, lblock);
        if (pblk == 0) {
            continue; /* never allocated: leave as a hole */
        }
        placed = true;
        rc = ext2_write_block_u(fs, pblk, (const uint8_t *)page_va + i * fs->block_size);
        if (rc < 0) {
            err = rc;
            break;
        }
        set_fresh(fs, pblk, false); /* the disk has the file's bytes now */
    }

    release_sleep(&ext2_io_lock);
    if (err == 0 && !placed) {
        return -EAGAIN;
    }
    return err;
}

static ssize_t ext2_read(struct inode *in, uint32_t off, void *dst, size_t len) {
    if (!in || !in->fs_priv || in->type != FT_FILE) {
        return -EINVAL;
    }
    struct ext2_fs *fs = (struct ext2_fs *)in->fs_priv;
    acquire_sleep(&ext2_io_lock);
    struct ext2_inode di;
    int rc = ext2_read_inode_u(fs, in->ino, &di);
    release_sleep(&ext2_io_lock);
    if (rc < 0) {
        return rc;
    }
    in->size = di.i_size;

    if (off >= di.i_size || len == 0) {
        return 0;
    }
    if (len > (size_t)(di.i_size - off)) {
        len = (size_t)(di.i_size - off);
    }

    /* Reads are served from the unified page cache (fill on miss) */
    struct pc_key key = { in->mount, in->ino };
    uint8_t *d = (uint8_t *)dst;
    size_t done = 0;
    while (done < len) {
        uint32_t pos = off + (uint32_t)done;
        uint32_t pgidx = pos / PAGE_SIZE;
        uint32_t poff = pos % PAGE_SIZE;
        size_t chunk = PAGE_SIZE - poff;
        if (chunk > len - done) {
            chunk = len - done;
        }

        /* A page the file has no longer is the end of what is to be read.
         * (A cut cannot come while a read goes on: both hold fs_lock.  The
         * page cache answers so to any caller, and this is what it means.) */
        bool gone = false;
        void *pg = pagecache_get_page(key, pgidx, true, &gone);
        if (!pg) {
            if (gone) {
                return (ssize_t)done;
            }
            return done > 0 ? (ssize_t)done : -EIO;
        }
        memcpy(d + done, (uint8_t *)pg + poff, chunk);
        pagecache_put_page(pg);
        done += chunk;
    }

    return (ssize_t)done;
}

static ssize_t ext2_write(struct inode *in, uint32_t off, const void *src, size_t len) {
    if (!in || !in->fs_priv || in->type != FT_FILE) {
        return -EINVAL;
    }
    struct ext2_fs *fs = (struct ext2_fs *)in->fs_priv;

    acquire_sleep(&ext2_io_lock);
    struct ext2_inode di;
    int rc = ext2_read_inode_u(fs, in->ino, &di);
    if (rc < 0) {
        release_sleep(&ext2_io_lock);
        return rc;
    }
    if ((di.i_mode & EXT2_S_IFMT) != EXT2_S_IFREG) {
        release_sleep(&ext2_io_lock);
        return -EISDIR;
    }
    if (len == 0) {
        release_sleep(&ext2_io_lock);
        return 0;
    }

    /* Metadata (block allocation + inode) is written through eagerly so the
     * on-disk structure stays e2fsck-clean even without a flush; data bytes
     * go into dirty page-cache pages and are written back by the flush
     * paths (close/fsync/msync/~2s tick/poweroff). */
    struct pc_key key = { in->mount, in->ino };
    const uint8_t *s = (const uint8_t *)src;
    size_t done = 0;
    uint32_t blocks_per_page = PAGE_SIZE / fs->block_size;
    while (done < len) {
        uint32_t pos = off + (uint32_t)done;
        uint32_t lblock = pos / fs->block_size;
        uint32_t boff = pos % fs->block_size;
        size_t chunk = fs->block_size - boff;
        if (chunk > len - done) {
            chunk = len - done;
        }

        bool newly_alloc = false;
        uint32_t pblk = ext2_get_or_alloc_block_u(fs, &di, lblock, &newly_alloc);
        if (pblk == 0) {
            break;
        }
        uint32_t bstart = lblock % blocks_per_page * fs->block_size;

        /* Page-cache update happens with the io lock released (the page cache
         * takes ext2_io_lock itself on a fill miss). */
        release_sleep(&ext2_io_lock);

        /* A hole filled with a block of the file's own: the page goes into the
         * cache as zeros, and is not handed out as the file's until the bytes
         * are in it. */
        void *pg = newly_alloc ? pagecache_get_page_to_write(key, pos / PAGE_SIZE)
                               : pagecache_get_page(key, pos / PAGE_SIZE, true, NULL);
        if (!pg) {
            return done > 0 ? (ssize_t)done : -ENOMEM;
        }
        if (newly_alloc) {
            /* Fresh block: old content must not leak through the unwritten
             * part (same semantics as the previous zeroed io_buf path) */
            memset((uint8_t *)pg + bstart, 0, fs->block_size);
        }
        memcpy((uint8_t *)pg + (pos % PAGE_SIZE), s + done, chunk);
        pagecache_mark_dirty(pg);
        if (newly_alloc) {
            pagecache_filled(pg);
        }
        pagecache_put_page(pg);

        acquire_sleep(&ext2_io_lock);
        done += chunk;
    }

    if (done == 0) {
        release_sleep(&ext2_io_lock);
        return -ENOSPC;
    }

    if (off + (uint32_t)done > di.i_size) {
        di.i_size = off + (uint32_t)done;
    }
    /* a write is a change: the file's time of last modification is now */
    di.i_mtime = (uint32_t)timer_walltime_s();
    in->mtime_ns = timer_walltime_ns();
    rc = ext2_write_inode_u(fs, in->ino, &di, false);
    release_sleep(&ext2_io_lock);
    if (rc < 0) {
        return rc;
    }
    in->size = di.i_size;
    return (ssize_t)done;
}

static int ext2_truncate_l(struct inode *in, uint32_t size) {

    if (!in || !in->fs_priv || in->type != FT_FILE) {
        return -EINVAL;
    }
    struct ext2_fs *fs = (struct ext2_fs *)in->fs_priv;

    struct ext2_inode di;
    int rc = ext2_read_inode_u(fs, in->ino, &di);
    if (rc < 0) {
        return rc;
    }
    if ((di.i_mode & EXT2_S_IFMT) != EXT2_S_IFREG) {
        return -EISDIR;
    }

    struct pc_key key = { in->mount, in->ino };
    if (size == 0) {
        ext2_free_all_blocks_u(fs, &di);
        di.i_size   = 0;
        di.i_blocks = 0;
        /* Drop cached pages: dirty data beyond the new EOF is discarded */
        pagecache_invalidate(key);
    } else if (size < di.i_size) {
        /* What lies past the new end goes: the blocks after the one the new
         * end lies in, and in that one, from the end on.  (It was only the
         * size that changed: the blocks and the pages stayed, and a file made
         * longer again read what it had before.)  The disk's tail is zeros
         * first, whatever the cache has: a page filled in the meantime has
         * them, and the page in the cache is written back over it. */
        uint32_t last = (size - 1U) / fs->block_size;
        uint32_t off = size % fs->block_size;
        if (off != 0) {
            uint32_t pblk = ext2_get_block_u(fs, &di, last);
            if (pblk != 0 && ext2_read_block_u(fs, pblk, bmap_buf) == 0) {
                memset(bmap_buf + off, 0, fs->block_size - off);
                ext2_write_block_u(fs, pblk, bmap_buf);
            }
        }
        ext2_free_blocks_from_u(fs, &di, (uint64_t)last + 1U);
        pagecache_zero_from(key, size);
        di.i_size = size;
    } else {
        di.i_size = size;
    }
    di.i_mtime = (uint32_t)timer_walltime_s();

    rc = ext2_write_inode_u(fs, in->ino, &di, false);
    if (rc < 0) {
        return rc;
    }
    in->size = di.i_size;
    return 0;
}

/* Keep a file's permission bits, and the time of its last change, in its
 * inode on the disk: what chmod and utime come to on a mounted filesystem */
static int ext2_chmod_l(struct inode *in, uint32_t mode) {
    struct ext2_fs *fs = (struct ext2_fs *)in->fs_priv;
    struct ext2_inode di;
    int rc = ext2_read_inode_u(fs, in->ino, &di);
    if (rc < 0) {
        return rc;
    }
    di.i_mode = (uint16_t)((di.i_mode & (uint16_t)~07777U) | (uint16_t)(mode & 07777U));
    return ext2_write_inode_u(fs, in->ino, &di, false);
}

/* chown: the owner of the file on the disk, and its group; a change of the
 * owner takes the set-user-id bit away and one of the group the set-group-id
 * bit, as Linux does, so that a file made a way in is not made another's */
static int ext2_chown_l(struct inode *in, uint32_t uid, uint32_t gid) {
    struct ext2_fs *fs = (struct ext2_fs *)in->fs_priv;
    struct ext2_inode di;
    int rc = ext2_read_inode_u(fs, in->ino, &di);
    if (rc < 0) {
        return rc;
    }
    if (uid != (uint32_t)-1 && (uint32_t)di.i_uid != uid) {
        di.i_mode = (uint16_t)(di.i_mode & (uint16_t)~06000U);
    }
    if (gid != (uint32_t)-1 && (uint32_t)di.i_gid != gid) {
        di.i_mode = (uint16_t)(di.i_mode & (uint16_t)~02000U);
    }
    if (uid != (uint32_t)-1) {
        di.i_uid = (uint16_t)uid;
    }
    if (gid != (uint32_t)-1) {
        di.i_gid = (uint16_t)gid;
    }
    rc = ext2_write_inode_u(fs, in->ino, &di, false);
    if (rc < 0) {
        return rc;
    }
    if (uid != (uint32_t)-1) {
        in->uid = uid;
    }
    if (gid != (uint32_t)-1) {
        in->gid = gid;
    }
    in->mode = (uint32_t)di.i_mode & 07777U;
    return 0;
}

static int ext2_utime_l(struct inode *in, uint64_t mtime_ns) {
    struct ext2_fs *fs = (struct ext2_fs *)in->fs_priv;
    struct ext2_inode di;
    int rc = ext2_read_inode_u(fs, in->ino, &di);
    if (rc < 0) {
        return rc;
    }
    di.i_mtime = (uint32_t)(mtime_ns / 1000000000UL);
    return ext2_write_inode_u(fs, in->ino, &di, false);
}

static int ext2_readdir_l(struct inode *dir, uint32_t index, struct malix_dirent *de_out) {

    if (!dir || !dir->fs_priv || dir->type != FT_DIR) {
        return -ENOTDIR;
    }
    struct ext2_fs *fs = (struct ext2_fs *)dir->fs_priv;

    struct ext2_inode dir_di;
    int rc = ext2_read_inode_u(fs, dir->ino, &dir_di);
    if (rc < 0) {
        return rc;
    }

    uint32_t num_blocks = (dir_di.i_size + fs->block_size - 1U) / fs->block_size;
    uint32_t cur = 0;

    for (uint32_t lb = 0; lb < num_blocks; lb++) {
        uint32_t pblk = ext2_get_block_u(fs, &dir_di, lb);
        if (pblk == 0) {
            continue;
        }
        rc = ext2_meta_read_u(fs, pblk, dir_buf);
        if (rc < 0) {
            return rc;
        }

        uint32_t off = 0;
        while (off + 8U <= fs->block_size) {
            const struct ext2_dirent *de = (const struct ext2_dirent *)(dir_buf + off);
            if (de->rec_len < 8U || (de->rec_len & 3U) != 0U ||
                off + de->rec_len > fs->block_size) {
                break;
            }

            if (de->inode != 0 && off + 8U + de->name_len <= fs->block_size) {
                bool is_dot    = (de->name_len == 1U && de->name[0] == '.');
                bool is_dotdot = (de->name_len == 2U && de->name[0] == '.' && de->name[1] == '.');
                if (!is_dot && !is_dotdot) {
                    if (cur == index) {
                        struct ext2_inode child_di;
                        memset(&child_di, 0, sizeof(child_di));
                        ext2_read_inode_u(fs, de->inode, &child_di);

                        de_out->ino  = de->inode;
                        de_out->type = ext2_mode_to_vfs_type(child_di.i_mode);
                        de_out->size = child_di.i_size;

                        size_t copy_len = de->name_len;
                        if (copy_len >= NAME_MAX) {
                            copy_len = NAME_MAX - 1U;
                        }
                        memcpy(de_out->name, de->name, copy_len);
                        de_out->name[copy_len] = '\0';
                        return 1;
                    }
                    cur++;
                }
            }
            off += de->rec_len;
        }
    }

    return 0;
}

static int ext2_stat_l(struct inode *in, struct malix_stat *st) {

    if (!in || !in->fs_priv || !st) {
        return -EINVAL;
    }
    struct ext2_fs *fs = (struct ext2_fs *)in->fs_priv;

    struct ext2_inode di;
    int rc = ext2_read_inode_u(fs, in->ino, &di);
    if (rc < 0) {
        return rc;
    }
    in->size  = di.i_size;
    in->nlink = di.i_links_count;

    st->ino  = in->ino;
    st->type = ext2_mode_to_vfs_type(di.i_mode);
    st->size = di.i_size;
    return 0;
}

static void ext2_release(struct inode *in) {
    if (!in) {
        return;
    }
    if (in->unlinked) {
        /* the last to hold a file let go of its name: what it holds goes now */
        acquire_sleep(&ext2_io_lock);
        ext2_inode_free_u(in->mount, in->ino, NULL, in->type == FT_DIR);
        release_sleep(&ext2_io_lock);
    }
    /* in->fs_priv points to static ext2_state; do not free it */
    kfree(in);
}

/* What an inode let go of its name still holds goes now, though it is held:
 * the machine is stopping */
static void ext2_discard(struct inode *in) {
    if (!in) {
        return;
    }
    acquire_sleep(&ext2_io_lock);
    ext2_inode_free_u(in->mount, in->ino, NULL, in->type == FT_DIR);
    release_sleep(&ext2_io_lock);
}


/* Public VFS entry points: each takes ext2_io_lock for its whole body so the
 * static scratch buffers are protected across call sites, including the
 * page-cache fill/writeback callbacks. */

static int ext2_lookup(struct vfs_mount *mnt, const char *relpath, struct inode **out) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_lookup_l(mnt, relpath, out);
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_create(struct vfs_mount *mnt, const char *relpath, uint32_t type,
                       uint32_t mode, struct inode **out) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_create_l(mnt, relpath, type, mode, out);
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_chmod(struct inode *in, uint32_t mode) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_chmod_l(in, mode);
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_utime(struct inode *in, uint64_t mtime_ns) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_utime_l(in, mtime_ns);
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_chown(struct inode *in, uint32_t uid, uint32_t gid) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_chown_l(in, uid, gid);
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_symlink(struct vfs_mount *mnt, const char *relpath, const char *target,
                        struct inode **out) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_symlink_l(mnt, relpath, target, out);
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_link(struct vfs_mount *mnt, struct inode *src, const char *newrel) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_link_l(mnt, src, newrel);
    release_sleep(&ext2_io_lock);
    return rc;
}

/* What the link IN, of this filesystem, names, in BUF with its end as far as
 * BUFSZ holds it: how many characters that is.  The inode is read from the
 * disk, as every one of a mount is made for its lookup. */
static ssize_t ext2_readlink(struct vfs_mount *mnt, struct inode *in, char *buf, size_t bufsz) {
    struct ext2_fs *fs = (struct ext2_fs *)mnt->fs_data;
    if (!fs || !fs->mounted || in->type != FT_LNK) {
        return -EINVAL;
    }
    acquire_sleep(&ext2_io_lock);
    struct ext2_inode di;
    int rc = ext2_read_inode_u(fs, in->ino, &di);
    if (rc == 0) {
        rc = ext2_link_target_u(fs, &di, buf, bufsz);
    }
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_unlink(struct vfs_mount *mnt, const char *relpath) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_unlink_l(mnt, relpath);
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_rename(struct vfs_mount *mnt, const char *oldrel, const char *newrel) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_rename_l(mnt, oldrel, newrel);
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_truncate(struct inode *in, uint32_t size) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_truncate_l(in, size);
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_readdir(struct inode *dir, uint32_t index, struct malix_dirent *de_out) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_readdir_l(dir, index, de_out);
    release_sleep(&ext2_io_lock);
    return rc;
}

static int ext2_stat(struct inode *in, struct malix_stat *st) {
    acquire_sleep(&ext2_io_lock);
    int rc = ext2_stat_l(in, st);
    release_sleep(&ext2_io_lock);
    return rc;
}

static const struct vfs_ops ext2_ops = {
    .name     = "ext2",
    .lookup   = ext2_lookup,
    .create   = ext2_create,
    .symlink  = ext2_symlink,
    .readlink = ext2_readlink,
    .unlink   = ext2_unlink,
    .rename   = ext2_rename,
    .link     = ext2_link,
    .read     = ext2_read,
    .write    = ext2_write,
    .truncate = ext2_truncate,
    .readdir  = ext2_readdir,
    .stat     = ext2_stat,
    .chmod    = ext2_chmod,
    .utime    = ext2_utime,
    .chown    = ext2_chown,
    .release  = ext2_release,
    .discard  = ext2_discard,
};

/* Pick the block device whose superblock (byte offset 1024 into the device)
 * carries the ext2 magic.  Partitioned disks are searched first (a Linux
 * type 0x83 partition wins over a magic-detected one), then whole disks
 * (the legacy raw-ext2 layout of every pre-existing test disk). */
static struct blkdev *ext2_pick_device(void) {
    /* Boot-time only; static to keep the 1 KiB superblock off the stack. */
    static uint8_t sb_buf[BLKDEV_SECTOR_SIZE * 2];

    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < blkdev_count(); i++) {
            struct blkdev *dev = blkdev_get(i);
            bool candidate = false;
            if (pass == 0 && dev->parent != NULL) {
                candidate = (dev->part_type == 0x83);
            } else if (pass == 1 && dev->parent == NULL &&
                       blkdev_first_child(dev) == NULL) {
                candidate = true; /* unpartitioned whole disk */
            }
            if (!candidate) {
                continue;
            }
            if (dev->capacity_sectors < 4u) {
                continue;
            }
            if (blkdev_read(dev, 2, 2, sb_buf) < 0) {
                continue;
            }
            const struct ext2_superblock *sb =
                (const struct ext2_superblock *)sb_buf;
            if (sb->s_magic == EXT2_SUPER_MAGIC) {
                return dev;
            }
        }
    }
    return NULL;
}

/* The filesystem of DEV, read and mounted at WHERE: false where the disk has
 * none this kernel reads, and nothing kept of the trying. */
static bool ext2_mount(struct blkdev *dev, const char *where) {
    memset(&ext2_state, 0, sizeof(ext2_state));
    ext2_state.dev = dev;

    if (blkdev_read(dev, 2, 2, &ext2_state.sb) < 0) {
        kprintf("[ext2] %s: failed to read superblock\n", dev->name);
        return false;
    }

    if (ext2_state.sb.s_magic != EXT2_SUPER_MAGIC) {
        kprintf("[ext2] invalid superblock magic 0x%04x (expected 0x%04x)\n",
                ext2_state.sb.s_magic, EXT2_SUPER_MAGIC);
        return false;
    }

    if (ext2_state.sb.s_log_block_size > 2U) {
        kprintf("[ext2] unsupported block size shift %u\n", ext2_state.sb.s_log_block_size);
        return false;
    }

    ext2_state.block_size        = 1024U << ext2_state.sb.s_log_block_size;
    ext2_state.sectors_per_block = ext2_state.block_size / BLKDEV_SECTOR_SIZE;
    ext2_state.ptrs_per_block    = ext2_state.block_size / (uint32_t)sizeof(uint32_t);
    ext2_state.inode_size        = (ext2_state.sb.s_rev_level >= 1U &&
                                    ext2_state.sb.s_inode_size >= 128U)
                                       ? ext2_state.sb.s_inode_size
                                       : 128U;
    ext2_state.first_ino         = (ext2_state.sb.s_rev_level >= 1U &&
                                    ext2_state.sb.s_first_ino >= 11U)
                                       ? ext2_state.sb.s_first_ino
                                       : 11U;
    ext2_state.bgdt_block        = ext2_state.sb.s_first_data_block + 1U;
    ext2_state.has_filetype      = (ext2_state.sb.s_rev_level >= 1U) &&
                                   ((ext2_state.sb.s_feature_incompat &
                                     EXT2_FEATURE_INCOMPAT_FILETYPE) != 0U);

    uint32_t data_blocks = ext2_state.sb.s_blocks_count - ext2_state.sb.s_first_data_block;
    ext2_state.num_groups = (data_blocks + ext2_state.sb.s_blocks_per_group - 1U) /
                            ext2_state.sb.s_blocks_per_group;

    if (ext2_state.num_groups == 0 || ext2_state.sb.s_inodes_per_group == 0) {
        kprintf("[ext2] invalid filesystem geometry\n");
        return false;
    }

    /* The bits are had now, before any file is written, and kept: a page
     * taken while the system runs would be a page the free count loses */
    ext2_state.fresh_bits = kzalloc((ext2_state.sb.s_blocks_count + 7U) / 8U);
    if (!ext2_state.fresh_bits) {
        kprintf("[ext2] no room for the bits of the blocks just given: "
                "a page of such a block is read from the disk as it is\n");
    }

    /* The pages that keep the metadata are had now, for the same reason, and
     * all of them or none */
    ext2_meta_kept = true;
    memset(ext2_meta, 0, sizeof(ext2_meta));
    for (uint32_t s = 0; s < EXT2_META_SETS; s++) {
        for (uint32_t w = 0; w < EXT2_META_WAYS; w++) {
            ext2_meta[s][w].page = palloc_zero();
            if (!ext2_meta[s][w].page) {
                ext2_meta_kept = false;
            }
        }
    }
    if (!ext2_meta_kept) {
        for (uint32_t s = 0; s < EXT2_META_SETS; s++) {
            for (uint32_t w = 0; w < EXT2_META_WAYS; w++) {
                if (ext2_meta[s][w].page) {
                    pfree(ext2_meta[s][w].page);
                    ext2_meta[s][w].page = NULL;
                }
            }
        }
        kprintf("[ext2] no room to keep the metadata of the disk in memory: "
                "it is read as it is\n");
    }

    ext2_state.mounted = true;

    int rc = vfs_register_mount(where, &ext2_ops, &ext2_state);
    if (rc < 0) {
        ext2_state.mounted = false;
        kprintf("[ext2] failed to mount %s (%d)\n", where, rc);
        return false;
    }

    /* Route file reads/writes and mmap through the unified page cache */
    struct vfs_mount *mnt = vfs_get_mount(where);
    if (mnt) {
        pagecache_set_fill(mnt, ext2_fill_page);
        pagecache_set_flush(mnt, ext2_writeback_page);
    }

    kprintf("[ext2] mounted %s from %s (%u blocks x %u B, %u inodes, inode_size=%u)\n",
            where, dev->name,
            ext2_state.sb.s_blocks_count,
            ext2_state.block_size,
            ext2_state.sb.s_inodes_count,
            ext2_state.inode_size);
    return true;
}

void ext2_init(void) {
    sleeplock_init(&ext2_io_lock, "ext2_io_lock");

    /* The root the command line names, root=<disk>, is the filesystem of that
     * disk at /: what the disk keeps is then what is booted from, and what is
     * made is kept.  Where that disk has none to read, it is said, and the
     * first disk with one is /disk, as when no root is named. */
    char rootdev[NAME_MAX];
    if (cmdline_value("root=", rootdev, sizeof(rootdev))) {
        struct blkdev *dev = blkdev_find(rootdev);
        if (dev && ext2_mount(dev, "/")) {
            return;
        }
        kprintf("[ext2] root=%s: %s\n", rootdev,
                dev ? "no filesystem of the kind this kernel reads on it" : "no disk of that name");
    }

    struct blkdev *dev = ext2_pick_device();
    if (!dev) {
        kprintf("[ext2] no block device with an ext2 filesystem\n");
        return;
    }
    ext2_mount(dev, "/disk");
}

/* The root on the disk turned out to be none to boot from, and its mount at /
 * is gone: the disk is at /disk, as when no root was named. */
void ext2_root_fallback(void) {
    if (!ext2_state.mounted) {
        return;
    }
    if (vfs_register_mount("/disk", &ext2_ops, &ext2_state) == 0) {
        struct vfs_mount *mnt = vfs_get_mount("/disk");
        if (mnt) {
            pagecache_set_fill(mnt, ext2_fill_page);
            pagecache_set_flush(mnt, ext2_writeback_page);
        }
        kprintf("[ext2] mounted /disk from %s\n", ext2_state.dev->name);
    }
}
