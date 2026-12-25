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
    /* the page of the pool this page is, and 1: 0 when it is not one */
    uint16_t        pool_entry;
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

/* --- The pages kept --- */

/* A page of a file on the disk is not thrown away when the last that holds it
 * lets go: clean, it goes into the pool, and the next that reads the file
 * finds it there without the disk.  The pool is a number of pages, a
 * sixteenth of the memory the kernel manages, had when the first filesystem
 * on a disk is mounted and never free from then on, so that the free pages are
 * as many after a command as before it.  A page of the pool keeps one page of
 * a file, and stands in a line of the kept, the one let go of first at the
 * head.  A kept page looked for comes back into the cache as a page of it, on
 * its own page, and let go of clean, it goes back to the pool at the end of
 * the line.  Cut away with its file, or let go of with its name, a page stays
 * the pool's, spare.  With no page of the pool spare, the first of the kept
 * gives its place.  Where no page was to be had, nothing is kept, and a page
 * is freed as it was. */
#define PC_POOL_SHARE 16U
#define PC_POOL_MIN   512U
#define PC_POOL_MAX   8192U
#define PC_KEPT_HASH  256U

enum { PC_KEPT_SPARE, PC_KEPT_KEPT, PC_KEPT_LOANED };

/* One page of the pool.  An index into the table of them is kept with 1
 * added, that 0 may be none. */
struct pc_kept {
    struct pc_key  key;      /* the file whose page it keeps, when it keeps one */
    uint32_t       pgidx;
    void          *page;     /* what it keeps, or a spare page: nothing while the cache has the page */
    uint16_t       prev;     /* the one before it in the line of the kept */
    uint16_t       next;     /* the one after it there, or the next spare */
    uint16_t       hnext;    /* the next of its bucket among the kept */
    uint8_t        state;
};

static struct pc_kept *pc_kept;               /* the pages of the pool, had once */
static uint32_t        pc_kept_n;             /* how many of them were had */
static uint16_t        pc_kept_hash[PC_KEPT_HASH];  /* the first of each bucket among the kept */
static uint16_t        pc_kept_first, pc_kept_last;  /* the ends of the line of the kept */
static uint16_t        pc_kept_spare;         /* the spares, a list by next */
static bool            pc_pool_taken;

/* The pages of the pool are had once, when the first filesystem on a disk
 * comes to the cache: at its mount, before anything runs that could be asked
 * what the free pages are */
static void pool_take(void) {
    if (pc_pool_taken) {
        return;
    }
    pc_pool_taken = true;
    uint64_t want = mm_frame_count() / PC_POOL_SHARE;
    if (want < PC_POOL_MIN) {
        want = PC_POOL_MIN;
    }
    if (want > PC_POOL_MAX) {
        want = PC_POOL_MAX;
    }
    pc_kept = (struct pc_kept *)kzalloc((size_t)want * sizeof(struct pc_kept));
    if (pc_kept) {
        for (; pc_kept_n < want; pc_kept_n++) {
            struct pc_kept *k = &pc_kept[pc_kept_n];
            k->page = palloc();
            if (!k->page) {
                break;
            }
            k->state = PC_KEPT_SPARE;
            k->next  = pc_kept_spare;
            pc_kept_spare = (uint16_t)(pc_kept_n + 1U);
        }
    }
    if (pc_kept_n == 0U) {
        kfree(pc_kept);
        pc_kept = NULL;
        kprintf("[pagecache] no page was to be had to keep what is read of the disk: "
                "it is read again\n");
    } else {
        kprintf("[pagecache] %u pages of %u KiB keep what is read of the disk\n",
                pc_kept_n, (uint32_t)(PAGE_SIZE / 1024U));
    }
}

static uint32_t kept_bucket(struct pc_key key, uint32_t pgidx) {
    return ((uint32_t)(uintptr_t)key.mount * 31U + key.ino * 2654435761U +
            pgidx * 2246822519U) & (PC_KEPT_HASH - 1U);
}

/* The page of the pool that keeps the page PGIDX of the file KEY, NULL when
 * none does */
static struct pc_kept *kept_find_locked(struct pc_key key, uint32_t pgidx) {
    if (!pc_kept) {
        return NULL;
    }
    for (uint16_t i = pc_kept_hash[kept_bucket(key, pgidx)]; i; i = pc_kept[i - 1U].hnext) {
        struct pc_kept *k = &pc_kept[i - 1U];
        if (k->key.mount == key.mount && k->key.ino == key.ino && k->pgidx == pgidx) {
            return k;
        }
    }
    return NULL;
}

/* I, a page of the pool, comes into the bucket of the kept and to the end of
 * their line */
static void kept_link_locked(uint16_t i) {
    struct pc_kept *k = &pc_kept[i - 1U];
    uint32_t b = kept_bucket(k->key, k->pgidx);
    k->hnext = pc_kept_hash[b];
    pc_kept_hash[b] = i;
    k->next = 0;
    k->prev = pc_kept_last;
    if (pc_kept_last) {
        pc_kept[pc_kept_last - 1U].next = i;
    } else {
        pc_kept_first = i;
    }
    pc_kept_last = i;
    k->state = PC_KEPT_KEPT;
}

/* I goes out of the bucket and of the line.  What it is from now on is the
 * caller's to say. */
static void kept_unlink_locked(uint16_t i) {
    struct pc_kept *k = &pc_kept[i - 1U];
    uint16_t *pp = &pc_kept_hash[kept_bucket(k->key, k->pgidx)];
    while (*pp && *pp != i) {
        pp = &pc_kept[*pp - 1U].hnext;
    }
    if (*pp) {
        *pp = k->hnext;
    }
    if (k->prev) {
        pc_kept[k->prev - 1U].next = k->next;
    } else {
        pc_kept_first = k->next;
    }
    if (k->next) {
        pc_kept[k->next - 1U].prev = k->prev;
    } else {
        pc_kept_last = k->prev;
    }
}

/* I keeps nothing from now on: its page is a spare */
static void kept_set_spare_locked(uint16_t i) {
    struct pc_kept *k = &pc_kept[i - 1U];
    k->key.mount = NULL;
    k->state = PC_KEPT_SPARE;
    k->next  = pc_kept_spare;
    pc_kept_spare = i;
}

/* A page of the pool for a page to be kept on: a spare, or the first of the
 * kept.  What page it gives up for the one kept, which brings its own, is
 * said in LET_GO, to be freed by the caller: not under this lock.  0 when
 * there is none. */
static uint16_t kept_take_locked(void **let_go) {
    if (pc_kept_spare) {
        uint16_t i = pc_kept_spare;
        pc_kept_spare = pc_kept[i - 1U].next;
        *let_go = pc_kept[i - 1U].page;
        return i;
    }
    if (pc_kept_first) {
        uint16_t i = pc_kept_first;
        kept_unlink_locked(i);
        *let_go = pc_kept[i - 1U].page;
        return i;
    }
    return 0;
}

/* No page of the pool keeps a page of the file KEY from its page FROM on: the
 * file was cut, or let go of its name */
static void kept_drop_locked(struct pc_key key, uint32_t from) {
    for (uint32_t i = 0; i < pc_kept_n; i++) {
        struct pc_kept *k = &pc_kept[i];
        if (k->state == PC_KEPT_KEPT && k->key.mount == key.mount &&
            k->key.ino == key.ino && k->pgidx >= from) {
            kept_unlink_locked((uint16_t)(i + 1U));
            kept_set_spare_locked((uint16_t)(i + 1U));
        }
    }
}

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
    pool_take();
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

/* Out of the hash and of the list of every page.  The page itself is not let
 * go of here. */
static void cache_unlink_locked(struct pc_page *p) {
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
}

/* Out of the cache.  The page of one of the pool stays the pool's, spare;
 * another is freed.  With the lock held, as the allocators' locks are taken
 * under it: for a page at a time. */
static void remove_locked(struct pc_page *p) {
    cache_unlink_locked(p);
    if (p->pool_entry) {
        pc_kept[p->pool_entry - 1U].page = p->page;
        kept_set_spare_locked(p->pool_entry);
    } else {
        pfree(p->page);
    }
    kfree(p);
}

/* The clean pages of the files of the disk that nothing holds, all of them or
 * one file's, go out of the cache: kept in the pool where they are read again
 * without the disk, and freed where the pool has no page for them.  Kept on
 * the page it has, which is the pool's from then on: a spare gives up its own
 * page for it, as the first of the kept gives up the page it kept.
 *
 * All that needs the lock is done here, and nothing else: the pages and the
 * records that are to be freed go back in a list of their own, on all_next,
 * each with the page to free in page (none, where the page kept is the
 * pool's), for let_go_taken after the lock.  A sweep lets go of thousands of
 * pages under four reading the disk, and it held the lock for them all:
 * under the build that watches the locks, 53 ms at its longest. */
static void take_clean_locked(struct pc_key key, bool all, struct pc_page **taken) {
    struct pc_page *p = pc_all;
    while (p) {
        struct pc_page *next = p->all_next;
        if (p->key.mount != NULL && !p->dirty && !p->dead && p->refcnt == 1U &&
            (all || (p->key.mount == key.mount && p->key.ino == key.ino))) {
            cache_unlink_locked(p);
            void *let_go = NULL;
            uint16_t i = p->pool_entry;
            if (i == 0U) {
                i = kept_take_locked(&let_go);
            }
            if (i) {
                struct pc_kept *k = &pc_kept[i - 1U];
                k->key   = p->key;
                k->pgidx = p->pgidx;
                k->page  = p->page;
                kept_link_locked(i);
                p->pool_entry = i;
            }
            p->page    = let_go;
            p->all_next = *taken;
            *taken = p;
        }
        p = next;
    }
}

/* What take_clean_locked took out, freed, with no lock of the cache held */
static void let_go_taken(struct pc_page *taken) {
    while (taken) {
        struct pc_page *next = taken->all_next;
        if (taken->page) {
            pfree(taken->page);
        }
        kfree(taken);
        taken = next;
    }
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
        /* Kept in the pool for this page of this file: had from there, on the
         * page it kept, and the disk is not asked. */
        struct pc_kept *kept = key.mount ? kept_find_locked(key, pgidx) : NULL;
        if (kept) {
            struct pc_page *p = (struct pc_page *)kzalloc(sizeof(*p));
            if (!p) {
                spin_unlock_irqrestore(&pc_lock, daif);
                return NULL;
            }
            uint16_t i = (uint16_t)(kept - pc_kept) + 1U;
            kept_unlink_locked(i);
            kept->state = PC_KEPT_LOANED;
            p->key    = key;
            p->pgidx  = pgidx;
            p->page   = kept->page;
            kept->page = NULL;
            p->refcnt = 2; /* the cache's and the caller's */
            p->pool_entry = i;
            insert_locked(p);
            spin_unlock_irqrestore(&pc_lock, daif);
            return p->page;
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

/* Take the references of a fork's copy on N pages by physical address, a
 * piece of a table of the last level at a time: each page that is the
 * cache's gets the reference of the copy's mapping and says so in KEPT, and
 * the others are left alone, for the memory to count them.  The lock is
 * taken once for the piece: taken for every page, it was most of what a
 * fork held the lock of its address space for. */
void pagecache_ref_pas(const uint64_t *pas, bool *kept, uint32_t n) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    for (uint32_t i = 0; i < n; i++) {
        size_t idx = frame_idx_of(pas[i]);
        struct pc_page *p = pc_owner[idx];
        kept[i] = p && (uint64_t)VIRT_TO_PHYS((uintptr_t)p->page) == pas[i];
        if (kept[i] && p->refcnt < UINT32_MAX - 1U) {
            p->refcnt++;
        }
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
    /* what the pool keeps for the file goes with it: its number may be
     * another file's before long */
    kept_drop_locked(key, 0);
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
    /* what the pool keeps of the file from the page the end lies in goes
     * too: its tail is the file's no longer */
    kept_drop_locked(key, end);
    spin_unlock_irqrestore(&pc_lock, daif);
}

void pagecache_evict_clean(struct pc_key key) {
    struct pc_page *taken = NULL;
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    take_clean_locked(key, false, &taken);
    spin_unlock_irqrestore(&pc_lock, daif);
    let_go_taken(taken);
}

/* Syscall-driven periodic flush: called from syscall dispatch so device I/O
 * never runs in interrupt context.  After it, the clean pages of the files of
 * the disk that nothing holds go into the pool or are freed, so that the free
 * pages are as many after a command as before it. */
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
        struct pc_page *taken = NULL;
        daif = spin_lock_irqsave(&pc_lock);
        take_clean_locked((struct pc_key){0}, true, &taken);
        spin_unlock_irqrestore(&pc_lock, daif);
        let_go_taken(taken);
        pc_last_flush_ms = timer_uptime_ms();
    }
}

uint64_t pagecache_page_count(void) {
    uint64_t daif = spin_lock_irqsave(&pc_lock);
    uint64_t n = pc_pages;
    spin_unlock_irqrestore(&pc_lock, daif);
    return n;
}
