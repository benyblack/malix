#include "pagecache.h"
#include "arch.h"
#include "fs.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "spinlock.h"
#include "timer.h"

#define PC_HASH_BUCKETS 256
#define PC_HASH(key, pgidx) \
    (((uint32_t)(uintptr_t)((key).mount) * 31U + (key).ino * 2654435761U + \
      (pgidx) * 2246822519U) & (PC_HASH_BUCKETS - 1U))

/* One cached page of file data.  refcnt counts cache(1) + user page-table
 * mappings; the cache reference is only released by invalidate/evict. */
struct pc_page {
    struct pc_page *hash_next;
    struct pc_page *all_next;   /* list of every cached page */
    struct pc_key   key;
    uint32_t        pgidx;
    void           *page;       /* kernel VA of the 4 KiB page */
    bool            dirty;
    /* a write is making the page: zeros, or part of what it will hold, until
     * the write says it is whole (pagecache_get_page_to_write) */
    bool            filling;
    uint32_t        dirty_gen;  /* made one more each time the page is made dirty */
    uint32_t        tried;      /* the flush walk that tried the page last */
    /* invalidated while still mapped by a process: kept for the mappings
     * on it until the last lets go, and no longer the file's page, which
     * the cache makes anew when it is asked for */
    bool            dead;
    uint32_t        refcnt;     /* >= 1 while in the cache */
};

/* Registered per-mount flush/fill callbacks (persistent filesystems) */
struct pc_backing {
    struct vfs_mount *mnt;
    pc_flush_fn       flush;
    pc_fill_fn        fill;
};

static struct spinlock   pc_lock = SPINLOCK_INIT;
static struct pc_page   *pc_hash[PC_HASH_BUCKETS];
static struct pc_page   *pc_all;
static uint64_t          pc_pages;         /* count of cached pages */
static struct pc_backing pc_backings[4];
static struct pc_page  **pc_owner;         /* frame index -> owning pc_page */
static size_t            pc_owner_frames;
static uint64_t          pc_last_flush_ms;
static uint64_t          pc_inval_gen;     /* bumped on invalidate so unlocked fills retry */
static uint32_t          pc_walks;         /* flush walks, that a page is tried once in */

void pagecache_init(void) {
    spin_init(&pc_lock);
    memset(pc_hash, 0, sizeof(pc_hash));
    pc_all = NULL;
    pc_pages = 0;
    pc_last_flush_ms = timer_uptime_ms();
    pc_inval_gen = 0;
    /* A frame's index runs over all of the RAM the kernel manages, from its
     * own image to the last page, and the table is read for one: it has a
     * place for every frame.  Sized by the free pages, it ended short of
     * the top of RAM, and a process that used nearly all the memory had its
     * last pages looked up past the end of it */
    pc_owner_frames = mm_frame_count();
    pc_owner = (struct pc_page **)kzalloc(pc_owner_frames * sizeof(struct pc_page *));
    if (!pc_owner) {
        kpanic("pagecache_init: cannot allocate owner table");
    }
}

/* Exact frame index within the managed RAM pool (same math as mm.c) */
static size_t frame_idx_of(uint64_t pa) {
    return (size_t)((pa - mm_ram_base_pa()) >> PAGE_SHIFT);
}

void pagecache_set_flush(struct vfs_mount *mnt, pc_flush_fn flush) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    for (size_t i = 0; i < sizeof(pc_backings) / sizeof(pc_backings[0]); i++) {
        if (!pc_backings[i].mnt || pc_backings[i].mnt == mnt) {
            pc_backings[i].mnt   = mnt;
            pc_backings[i].flush = flush;
            break;
        }
    }
    spin_unlock_irqrestore(&pc_lock, daif);
}

void pagecache_set_fill(struct vfs_mount *mnt, pc_fill_fn fill) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    for (size_t i = 0; i < sizeof(pc_backings) / sizeof(pc_backings[0]); i++) {
        if (!pc_backings[i].mnt || pc_backings[i].mnt == mnt) {
            pc_backings[i].mnt  = mnt;
            pc_backings[i].fill = fill;
            break;
        }
    }
    spin_unlock_irqrestore(&pc_lock, daif);
}

static struct pc_backing *backing_of_locked(struct vfs_mount *mnt) {
    if (!mnt) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(pc_backings) / sizeof(pc_backings[0]); i++) {
        if (pc_backings[i].mnt == mnt) {
            return &pc_backings[i];
        }
    }
    return NULL;
}

/* The page the cache holds for a page of a file now.  A dead page is not
 * looked up: a file written again after a truncate gets a page of its own,
 * and what was written into it does not leave with the mappings of the
 * page that was there before. */
static struct pc_page *find_locked(struct pc_key key, uint32_t pgidx) {
    struct pc_page *p = pc_hash[PC_HASH(key, pgidx)];
    while (p) {
        if (!p->dead && p->pgidx == pgidx && p->key.mount == key.mount && p->key.ino == key.ino) {
            return p;
        }
        p = p->hash_next;
    }
    return NULL;
}

static void insert_locked(struct pc_page *p) {
    uint32_t b = PC_HASH(p->key, p->pgidx);
    p->hash_next = pc_hash[b];
    pc_hash[b] = p;
    p->all_next = pc_all;
    pc_all = p;
    pc_pages++;
    pc_owner[frame_idx_of(VIRT_TO_PHYS((uintptr_t)p->page))] = p;
}

static void remove_locked(struct pc_page *p) {
    uint32_t b = PC_HASH(p->key, p->pgidx);
    struct pc_page **pp = &pc_hash[b];
    while (*pp && *pp != p) {
        pp = &(*pp)->hash_next;
    }
    if (*pp) {
        *pp = p->hash_next;
    }
    pp = &pc_all;
    while (*pp && *pp != p) {
        pp = &(*pp)->all_next;
    }
    if (*pp) {
        *pp = p->all_next;
    }
    pc_pages--;
    pc_owner[frame_idx_of(VIRT_TO_PHYS((uintptr_t)p->page))] = NULL;
    pfree(p->page);
    kfree(p);
}

static struct pc_page *lookup_by_va_locked(void *page_va);

static void *get_page(struct pc_key key, uint32_t pgidx, bool create, bool for_write,
                      bool *gone);

void *pagecache_get_page(struct pc_key key, uint32_t pgidx, bool create, bool *gone) {
    if (gone) {
        *gone = false;
    }
    return get_page(key, pgidx, create, false, gone);
}

void *pagecache_get_page_to_write(struct pc_key key, uint32_t pgidx) {
    return get_page(key, pgidx, true, true, NULL);
}

static void *get_page(struct pc_key key, uint32_t pgidx, bool create, bool for_write,
                      bool *gone) {
    for (;;) {
        uint64_t daif = spin_lock_irqsave(&pc_lock);
        struct pc_page *p = find_locked(key, pgidx);
        if (p) {
            p->refcnt++;
            spin_unlock_irqrestore(&pc_lock, daif);
            return p->page;
        }
        if (!create) {
            spin_unlock_irqrestore(&pc_lock, daif);
            return NULL;
        }
        struct pc_backing *bk = backing_of_locked(key.mount);
        pc_fill_fn fill = bk ? bk->fill : NULL;
        uint64_t gen = pc_inval_gen;
        spin_unlock_irqrestore(&pc_lock, daif);

        /* Run fill with pc_lock released so pc_lock stays a leaf lock below
         * filesystem locks: ext2_truncate and ext2_unlink invalidate under
         * ext2_io_lock, and holding pc_lock across ext2_fill_page inverted
         * that order and deadlocked on SMP. */
        void *page = palloc_zero();
        if (!page) {
            return NULL;
        }
        p = (struct pc_page *)kzalloc(sizeof(*p));
        if (!p) {
            pfree(page);
            return NULL;
        }
        int rc = fill ? fill(key.mount, key.ino, pgidx, page) : 0;
        if (rc < 0 && !(for_write && rc == PC_PAGE_GONE)) {
            /* A page of a file that has none here is had by a write alone,
             * which makes the file's page: any other caller is told. */
            pfree(page);
            kfree(p);
            if (gone) {
                *gone = rc == PC_PAGE_GONE;
            }
            return NULL;
        }

        daif = spin_lock_irqsave(&pc_lock);
        struct pc_page *existing = find_locked(key, pgidx);
        if (existing) {
            existing->refcnt++;
            spin_unlock_irqrestore(&pc_lock, daif);
            pfree(page);
            kfree(p);
            return existing->page;
        }
        if (fill && pc_inval_gen != gen) {
            /* A truncate or unlink invalidated pages while we read from disk:
             * discard what may be stale data and refill. */
            spin_unlock_irqrestore(&pc_lock, daif);
            pfree(page);
            kfree(p);
            continue;
        }
        p->key    = key;
        p->pgidx  = pgidx;
        p->page   = page;
        p->refcnt = 2; /* cache reference + caller reference */
        p->filling = for_write; /* put in by a write: not the file's until it is whole */
        insert_locked(p);
        spin_unlock_irqrestore(&pc_lock, daif);
        return p->page;
    }
}

void pagecache_filled(void *page_va) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    struct pc_page *p = lookup_by_va_locked(page_va);
    if (p) {
        p->filling = false;
    }
    spin_unlock_irqrestore(&pc_lock, daif);
}

bool pagecache_page_filling(void *page_va) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    struct pc_page *p = lookup_by_va_locked(page_va);
    bool filling = p && p->filling;
    spin_unlock_irqrestore(&pc_lock, daif);
    return filling;
}

static struct pc_page *lookup_by_va_locked(void *page_va) {
    size_t idx = frame_idx_of(VIRT_TO_PHYS((uintptr_t)page_va & PAGE_MASK));
    struct pc_page *p = pc_owner[idx];
    if (p && (uintptr_t)p->page != ((uintptr_t)page_va & PAGE_MASK)) {
        p = NULL;
    }
    return p;
}

void pagecache_put_page(void *page_va) {
    if (!page_va) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    struct pc_page *p = lookup_by_va_locked(page_va);
    if (!p) {
        spin_unlock_irqrestore(&pc_lock, daif);
        kpanic("pagecache_put_page: unknown page 0x%lx", (uintptr_t)page_va);
    }
    if (p->refcnt <= 1) {
        spin_unlock_irqrestore(&pc_lock, daif);
        kpanic("pagecache_put_page: ref underflow pgidx %lu", (uint64_t)p->pgidx);
    }
    p->refcnt--;
    /* Invalidate raced with a live mapping: last mapper frees the entry */
    if (p->dead && p->refcnt == 1) {
        remove_locked(p);
    }
    spin_unlock_irqrestore(&pc_lock, daif);
}

void pagecache_ref_pa(uint64_t pa) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    size_t idx = frame_idx_of(pa & PAGE_MASK);
    struct pc_page *p = pc_owner[idx];
    if (p && (uint64_t)VIRT_TO_PHYS((uintptr_t)p->page) == (pa & PAGE_MASK) &&
        p->refcnt < UINT32_MAX - 1U) {
        p->refcnt++;
    }
    spin_unlock_irqrestore(&pc_lock, daif);
}

void pagecache_mark_dirty(void *page_va) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    struct pc_page *p = lookup_by_va_locked(page_va);
    if (p && p->key.mount != NULL) { /* ramfs pages are their own backing store */
        p->dirty = true;
        p->dirty_gen++;
    }
    spin_unlock_irqrestore(&pc_lock, daif);
}

bool pagecache_owns_pa(uint64_t pa) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    size_t idx = frame_idx_of(pa & PAGE_MASK);
    struct pc_page *p = pc_owner[idx];
    bool owns = p && (uint64_t)VIRT_TO_PHYS((uintptr_t)p->page) == (pa & PAGE_MASK);
    spin_unlock_irqrestore(&pc_lock, daif);
    return owns;
}

/* Write back a page whose reference the caller already holds.  Never frees.
 * The page is clean after it only if the flush wrote it, and nothing wrote
 * into it while it did: a page written into again stays dirty for the next
 * flush.  A filesystem that answers -EAGAIN has nothing to write the page
 * into yet: the page stays dirty, and the caller is told nothing went
 * wrong. */
static int flush_refed(struct pc_page *p) {
    struct pc_backing *bk;
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    bk = backing_of_locked(p->key.mount);
    if (!bk || !bk->flush || !p->dirty) {
        p->refcnt--;
        spin_unlock_irqrestore(&pc_lock, daif);
        return 0;
    }
    uint32_t gen = p->dirty_gen;
    spin_unlock_irqrestore(&pc_lock, daif);

    int rc = bk->flush(p->key.mount, p->key.ino, p->pgidx, p->page);

    daif = spin_lock_irqsave(&pc_lock);
    if (rc == 0 && p->dirty_gen == gen) {
        p->dirty = false;
    }
    p->refcnt--;
    spin_unlock_irqrestore(&pc_lock, daif);
    return rc == -EAGAIN ? 0 : rc;
}

/* Repeat-select-first-dirty walker: each iteration takes a reference to one
 * dirty matching page under the lock, then flushes it with the lock released
 * (device I/O must not run under pc_lock).  A page is tried once in a walk:
 * one that stays dirty (written into again while it was flushed, or with
 * nothing to be written into yet) is left for the next walk.  A failed flush
 * breaks the loop to avoid spinning forever. */
static int flush_walk(struct pc_key key, uint32_t first, uint32_t last, bool all_keys) {
    int err = 0;
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    uint32_t walk = ++pc_walks;
    spin_unlock_irqrestore(&pc_lock, daif);
    for (;;) {
        daif = spin_lock_irqsave(&pc_lock);
        struct pc_page *victim = NULL;
        for (struct pc_page *p = pc_all; p; p = p->all_next) {
            bool key_ok = p->tried != walk &&
                          (all_keys ||
                           (p->key.mount == key.mount && p->key.ino == key.ino));
            if (key_ok && p->dirty && !p->dead &&
                p->pgidx >= first && p->pgidx <= last &&
                p->refcnt < UINT32_MAX - 1U) {
                victim = p;
                p->refcnt++;
                p->tried = walk;
                break;
            }
        }
        spin_unlock_irqrestore(&pc_lock, daif);
        if (!victim) {
            return err;
        }
        int rc = flush_refed(victim);
        if (rc < 0) {
            err = rc;
            return err;
        }
    }
}

int pagecache_sync_page(void *page_va) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    struct pc_page *p = lookup_by_va_locked(page_va);
    if (!p) {
        spin_unlock_irqrestore(&pc_lock, daif);
        return -EINVAL;
    }
    bool dirty = p->dirty && !p->dead && p->key.mount != NULL;
    if (dirty && p->refcnt < UINT32_MAX - 1U) {
        p->refcnt++;
    } else {
        dirty = false;
    }
    spin_unlock_irqrestore(&pc_lock, daif);
    if (!dirty) {
        return 0;
    }
    return flush_refed(p);
}

int pagecache_sync_key(struct pc_key key) {
    return flush_walk(key, 0, UINT32_MAX, false);
}

int pagecache_sync_range(struct pc_key key, uint32_t first, uint32_t last) {
    return flush_walk(key, first, last, false);
}

int pagecache_flush_all(void) {
    int err = flush_walk((struct pc_key){0}, 0, UINT32_MAX, true);
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    pc_last_flush_ms = timer_uptime_ms();
    spin_unlock_irqrestore(&pc_lock, daif);
    return err;
}

void pagecache_invalidate(struct pc_key key) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    pc_inval_gen++;
    struct pc_page *p = pc_all;
    while (p) {
        struct pc_page *next = p->all_next;
        if (p->key.mount == key.mount && p->key.ino == key.ino) {
            if (p->refcnt == 1) {
                remove_locked(p);
            } else {
                /* Still mapped by some process: mark dead.  Dirty data is
                 * discarded (truncate semantics); the final put_page frees. */
                p->dead = true;
                p->dirty = false;
            }
        }
        p = next;
    }
    spin_unlock_irqrestore(&pc_lock, daif);
}

bool pagecache_page_is_current(struct pc_key key, uint32_t pgidx, void *page_va) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    struct pc_page *p = lookup_by_va_locked(page_va);
    bool current = p && !p->dead && p->pgidx == pgidx &&
                   p->key.mount == key.mount && p->key.ino == key.ino;
    spin_unlock_irqrestore(&pc_lock, daif);
    return current;
}

void pagecache_zero_from(struct pc_key key, uint32_t from) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    pc_inval_gen++;
    uint32_t end = from / PAGE_SIZE;   /* the page the end lies in */
    uint32_t off = from % PAGE_SIZE;
    uint32_t gone_from = off != 0 ? end + 1U : end; /* the first page past the file */
    struct pc_page *p = pc_all;
    while (p) {
        struct pc_page *next = p->all_next;
        if (!p->dead && p->key.mount == key.mount && p->key.ino == key.ino) {
            if (off != 0 && p->pgidx == end) {
                memset((uint8_t *)p->page + off, 0, PAGE_SIZE - off);
                p->dirty = true;
                p->dirty_gen++; /* a flush that took the page before wrote other bytes */
            } else if (p->pgidx >= gone_from) {
                if (p->refcnt == 1) {
                    remove_locked(p);
                } else {
                    /* Still mapped by some process: mark dead.  Dirty data is
                     * discarded (truncate semantics); the final put_page frees. */
                    p->dead = true;
                    p->dirty = false;
                }
            }
        }
        p = next;
    }
    spin_unlock_irqrestore(&pc_lock, daif);
}

void pagecache_evict_clean(struct pc_key key) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    struct pc_page *p = pc_all;
    while (p) {
        struct pc_page *next = p->all_next;
        if (p->key.mount == key.mount && p->key.ino == key.ino &&
            !p->dirty && !p->dead && p->refcnt == 1 && p->key.mount != NULL) {
            /* Persistent-fs pages only: ramfs pages are pinned (no backing). */
            remove_locked(p);
        }
        p = next;
    }
    spin_unlock_irqrestore(&pc_lock, daif);
}

/* Syscall-driven periodic flush: called from syscall dispatch so device I/O
 * never runs in interrupt context.  Also drops clean cache-only pages of
 * persistent files so MemFree accounting is stable between test checkpoints. */
void pagecache_maybe_flush(void) {
    uint64_t now = timer_uptime_ms();
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    bool due = (now - pc_last_flush_ms) >= 2000UL;
    if (due) {
        pc_last_flush_ms = now;
    }
    spin_unlock_irqrestore(&pc_lock, daif);
    if (due) {
        pagecache_flush_all();
        daif = spin_lock_irqsave(&pc_lock);
        struct pc_page *p = pc_all;
        while (p) {
            struct pc_page *next = p->all_next;
            if (p->key.mount != NULL && !p->dirty && !p->dead && p->refcnt == 1) {
                remove_locked(p);
            }
            p = next;
        }
        spin_unlock_irqrestore(&pc_lock, daif);
        pc_last_flush_ms = timer_uptime_ms();
    }
}

uint64_t pagecache_page_count(void) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    uint64_t n = pc_pages;
    spin_unlock_irqrestore(&pc_lock, daif);
    return n;
}
