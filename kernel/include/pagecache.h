#ifndef MALIX_PAGECACHE_H
#define MALIX_PAGECACHE_H

#include <malix/types.h>

/* Unified page cache, keyed by (mount, inode number) + 4 KiB page index.
 *
 * Pages of the in-memory ramfs (mount == NULL) are "pinned": their content has
 * no backing store, so they are never evicted and only released when the inode
 * is truncated or destroyed.  Pages of persistent filesystems (ext2) carry a
 * dirty flag and are written back by the fs-provided flush callback on
 * close/fsync/msync, on the ~2 s syscall-driven flush tick, and always before
 * PSCI poweroff/reboot.  A page of theirs that is clean and held by nobody is
 * kept, in a pool of pages had at the first mount on a disk and never free, and
 * is read again without the disk; when the pool has no page spare, the kept
 * page let go of longest ago gives its place.
 */

struct vfs_mount;

typedef int (*pc_flush_fn)(struct vfs_mount *mnt, uint32_t ino, uint32_t pgidx,
                           void *page_va);

struct pc_key {
    struct vfs_mount *mount;  /* NULL for ramfs inodes */
    uint32_t          ino;
};

void     pagecache_init(void);
void     pagecache_set_flush(struct vfs_mount *mnt, pc_flush_fn flush);

/* What a fill callback answers when the file has no such page now: a page
 * that lies whole beyond the end of a file that was cut.  Nothing goes into
 * the cache for it. */
#define PC_PAGE_GONE (-1024)

/* Get a cache page reference.  On a miss with create=true the page is
 * allocated and filled: for persistent mounts via the registered fill callback
 * (see pagecache_set_fill), for ramfs by zeroing.  create=false returns NULL
 * when the page is not cached (readers of absent ramfs pages use zeros).
 *
 * NULL comes back when the page could not be had, and GONE, which may be
 * NULL, says when it is because the file has no such page now: a caller that
 * looked at the file's size before, as a mapping's fault does, looked at the
 * file as it was before a cut, and asks again.  (The zeros such a page was
 * filled with were put into the cache as the file's page, and were read
 * through a mapping made when the file was whole.) */
void    *pagecache_get_page(struct pc_key key, uint32_t pgidx, bool create, bool *gone);
void     pagecache_put_page(void *page_va);   /* drop one reference from get */

/* The page of a file for a write that fills a hole in it with a block of the
 * file's own: the page the cache has, or one put in the cache now, as zeros,
 * where the file had none.  Such a page is marked as being made until the
 * write has copied its bytes in and says so with pagecache_filled: until then
 * it is not the file's, and a reader that meets it (pagecache_page_filling)
 * asks the file's size again. */
void    *pagecache_get_page_to_write(struct pc_key key, uint32_t pgidx);
void     pagecache_filled(void *page_va);
bool     pagecache_page_filling(void *page_va);
/* Take the references of a fork's copy on pages by physical address (every
 * user PTE mapping of a cache page holds exactly one ref): a piece of a
 * table of the last level at a time, under the lock once */
void     pagecache_ref_pas(const uint64_t *pas, bool *kept, uint32_t n);
void     pagecache_mark_dirty(void *page_va);
bool     pagecache_owns_pa(uint64_t pa);      /* reverse lookup pa -> cache */

/* Flush helpers.  All of them drop the pc lock while doing device I/O. */
int      pagecache_sync_page(void *page_va);  /* writeback one page if dirty */
int      pagecache_sync_key(struct pc_key key);
int      pagecache_sync_range(struct pc_key key, uint32_t first, uint32_t last);
int      pagecache_flush_all(void);           /* poweroff/reboot path */
/* Whether PAGE_VA is the page the cache holds now for the page PGIDX of the
 * file: false when the file was cut or let go of its name since the page was
 * handed out, and the cache has another page there, or none.  A filesystem
 * asks before it writes a page back. */
bool     pagecache_page_is_current(struct pc_key key, uint32_t pgidx, void *page_va);
/* Syscall-driven periodic flush tick (~2 s dirty age); after it the clean
 * pages of the disk's files that nothing holds are kept or freed */
void     pagecache_maybe_flush(void);

/* Invalidate (drop, freeing clean unreferenced pages and discarding dirty
 * ones) every cached page of an inode, and what the pool keeps of it: truncate
 * + unlink paths. */
void     pagecache_invalidate(struct pc_key key);
/* A file was cut to FROM bytes.  The page the new end lies in keeps what it
 * has of the file and is zeros from there to the page's end, to be written
 * back; the pages after it are not the file's any more, and go as
 * pagecache_invalidate sends them, in the cache and in the pool. */
void     pagecache_zero_from(struct pc_key key, uint32_t from);
/* Let go of the clean, cache-only (refcnt == 1) pages of a persistent inode:
 * called on close of the last file descriptor and on exec'ed-inode exit, so
 * MemFree accounting returns to the pre-operation value.  A page is kept, to
 * be read again without the disk, where the pool has a place for it, and
 * freed where it has none. */
void     pagecache_evict_clean(struct pc_key key);

uint64_t pagecache_page_count(void);

/* Page-cache fill callback: reads one 4 KiB page of file data into page_va
 * (bytes beyond EOF / holes must be zero-filled by the filesystem). */
typedef int (*pc_fill_fn)(struct vfs_mount *mnt, uint32_t ino, uint32_t pgidx,
                          void *page_va);
void     pagecache_set_fill(struct vfs_mount *mnt, pc_fill_fn fill);

#endif /* MALIX_PAGECACHE_H */
