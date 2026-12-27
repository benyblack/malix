#include "vm.h"
#include "arch.h"
#include "fs.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "mmu.h"
#include "pagecache.h"
#include "proc.h"

/* Demand-paged virtual memory.
 *
 * VMAs only describe address ranges; no page tables are touched until the
 * first fault.  Faults on anonymous (VMA_BACK_ZERO) ranges map the shared
 * read-only zero page for reads and a fresh page for writes; faults on file
 * (VMA_BACK_FILE) ranges map page-cache pages read-only and break COW into a
 * private anon copy on write (MAP_PRIVATE) or map the cache page writable and
 * mark it dirty (MAP_SHARED).
 *
 * Locking: each address space (struct mm, shared across CLONE_VM threads) has
 * a spinlock guarding the VMA table structure, the brk/mmap cursors and the
 * refcount.  The mm lock is held across fault handling and VMA-table
 * mutations (all leaf operations are spinlock-only: page cache, page
 * refcounts); tlb_flush_all() broadcasts an invalidation so concurrent CPUs
 * never keep stale PTEs. */

/* Linux mmap flag bits the kernel accepts and ignores */
#define MMAP_IGNORE_FLAGS (0x100U |   /* MAP_GROWSDOWN */  \
                           0x800U |   /* MAP_DENYWRITE */  \
                           0x1000U |  /* MAP_EXECUTABLE */ \
                           0x2000U |  /* MAP_LOCKED */     \
                           0x4000U |  /* MAP_NORESERVE */  \
                           0x8000U |  /* MAP_POPULATE */   \
                           0x10000U | /* MAP_NONBLOCK */   \
                           0x20000U)  /* MAP_STACK */
#define MAP_FIXED_NOREPLACE 0x100000U

static bool vma_contains(const struct vma *v, uint64_t va) {
    return v->len > 0 && va >= v->start && va < v->start + v->len;
}

/* Find the VMA covering va; mm->lock must be held */
struct vma *vm_find_vma(struct proc *p, uint64_t va) {
    struct mm *m = p->mm;
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        if (vma_contains(&m->vmas[i], va)) {
            return &m->vmas[i];
        }
    }
    return NULL;
}

int vm_ensure_vmas(struct mm *m, uint32_t n) {
    if (m->vmas && m->vma_cap >= n) {
        return 0;
    }
    if (n > VMAS_MAX) {
        return -ENOMEM;
    }
    uint32_t new_cap = m->vma_cap ? m->vma_cap : VMAS_INIT;
    while (new_cap < n) {
        new_cap *= 2;
    }
    if (new_cap > VMAS_MAX) {
        new_cap = VMAS_MAX;
    }
    struct vma *nv = (struct vma *)kmalloc(new_cap * sizeof(struct vma));
    if (!nv) {
        return -ENOMEM;
    }
    memset(nv, 0, new_cap * sizeof(struct vma));
    if (m->vmas) {
        memcpy(nv, m->vmas, m->vma_cap * sizeof(struct vma));
        kfree(m->vmas);
    }
    m->vmas    = nv;
    m->vma_cap = new_cap;
    return 0;
}

/* Find a free slot without growing the array (callers that hold VMA pointers
 * across allocation must vm_ensure_vmas() first so the array cannot move).
 * mm->lock held. */
static int vma_find_free_slot(struct mm *m) {
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        if (m->vmas[i].len == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* Guarantee at least `need` free slots, growing the array only when the
 * existing capacity really is exhausted (a full-capacity table with free
 * slots must never fail here).  mm->lock held. */
static int vma_reserve(struct mm *m, uint32_t need) {
    uint32_t free_slots = 0;
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        if (m->vmas[i].len == 0 && ++free_slots >= need) {
            return 0;
        }
    }
    return vm_ensure_vmas(m, m->vma_cap + (need - free_slots));
}

static int vma_alloc_slot(struct mm *m) {
    int slot = vma_find_free_slot(m);
    if (slot >= 0) {
        return slot;
    }
    if (vm_ensure_vmas(m, m->vma_cap + 1) < 0) {
        return -1;
    }
    return vma_find_free_slot(m);
}

/* What a shared file mapping wrote, and the end of the mapping or an msync
 * is to send back to the file.  The disk is not waited for under the lock of
 * a space, which is a spinlock: the pages are noted under the lock and
 * written once it is let go (vm_sync_pending).  mm->lock held. */
static void sync_note(struct mm *m, const struct inode *file, uint32_t first, uint32_t last) {
    if (m->sync_all) {
        return;
    }
    for (uint32_t i = 0; i < m->nsync; i++) {
        if (m->sync_mount[i] == file->mount && m->sync_ino[i] == file->ino &&
            first <= m->sync_last[i] + 1U && m->sync_first[i] <= last + 1U) {
            if (first < m->sync_first[i]) {
                m->sync_first[i] = first;
            }
            if (last > m->sync_last[i]) {
                m->sync_last[i] = last;
            }
            return;
        }
    }
    if (m->nsync == VM_SYNC_PENDING) {
        m->sync_all = true;
        return;
    }
    uint32_t i = m->nsync++;
    m->sync_mount[i] = file->mount;
    m->sync_ino[i]   = file->ino;
    m->sync_first[i] = first;
    m->sync_last[i]  = last;
}

/* The lock of the space is not held: the disk may be waited for. */
static void vm_sync_pending(struct mm *m) {
    if (m->sync_all) {
        m->sync_all = false;
        m->nsync = 0;
        pagecache_flush_all();
        return;
    }
    for (uint32_t i = 0; i < m->nsync; i++) {
        struct pc_key key = { m->sync_mount[i], m->sync_ino[i] };
        pagecache_sync_range(key, m->sync_first[i], m->sync_last[i]);
    }
    m->nsync = 0;
}

/* Release a mapped user page according to its kind.  What a shared file
 * mapping wrote into it is written back by the one that ends the mapping,
 * once the lock of the space is let go (sync_note, vm_sync_pending).
 * Exported for the address-space teardown in vm_mm_release. */
static void release_mapped_page(uint64_t pa) {
    void *kva = (void *)PHYS_TO_VIRT(pa);
    if (pagecache_owns_pa(pa)) {
        pagecache_put_page(kva);
    } else if (pa == mmu_zero_page_pa()) {
        /* shared zero page: static, never freed */
    } else {
        pfree(kva);
    }
}

/* Zap (clear) the PTEs in [addr, addr+len) and release the pages.  PTEs are
 * per-mm: the caller holds mm->lock, or owns the last reference (teardown). */
static void zap_range(struct mm *m, uint64_t addr, uint64_t len,
                      const struct vma *vma) {
    /* a shared mapping of a file: what it wrote goes back to the file */
    bool shared = vma && vma->file && (vma->flags & VMA_MAP_SHARED);
    bool any = false;
    uint64_t first_va = 0, last_va = 0;
    for (uint64_t va = addr; va < addr + len; va += PAGE_SIZE) {
        uint64_t pa = mmu_zap_user_page(m, m->pagetable, va);
        if (pa) {
            release_mapped_page(pa);
            if (shared) {
                if (!any) {
                    first_va = va;
                }
                last_va = va;
                any = true;
            }
        }
    }
    if (any) {
        uint64_t off = vma->file_off - vma->start;
        sync_note(m, vma->file, (uint32_t)((first_va + off) >> PAGE_SHIFT),
                  (uint32_t)((last_va + off) >> PAGE_SHIFT));
    }
    /* Only now may the table pages emptied above return to the allocator */
    tlb_flush_all();
    mmu_free_parked_tables(m);
}

static bool vma_find_overlap(struct mm *m, uint64_t start, uint64_t len, uint64_t *end_out) {
    uint64_t end = start + len;
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        if (m->vmas[i].len == 0) {
            continue;
        }
        uint64_t vs = m->vmas[i].start;
        uint64_t ve = vs + m->vmas[i].len;
        if (start < ve && end > vs) {
            if (end_out) {
                *end_out = ve;
            }
            return true;
        }
    }
    return false;
}

/* Split v at split_va (v->start < split_va < v_end): v keeps the head, a new
 * slot holds the tail with identical attributes (fresh inode ref).  Returns
 * the tail VMA or NULL.  Grows the array up front so `v` stays valid.
 * mm->lock held. */
static struct vma *vma_split(struct mm *m, struct vma *v, uint64_t split_va) {
    uint64_t v_end = v->start + v->len;
    if (split_va <= v->start || split_va >= v_end) {
        return NULL;
    }
    if (vma_reserve(m, 1) < 0) {
        return NULL;
    }
    /* Snapshot attributes; allocate the tail slot (array cannot move now) */
    uint32_t prot    = v->prot;
    uint32_t vflags  = v->flags;
    uint32_t backing = v->backing;
    struct inode *file = v->file;
    uint64_t head_len  = split_va - v->start;
    uint64_t tail_len  = v_end - split_va;
    uint64_t file_off_tail = file ? v->file_off + head_len : 0;
    uint64_t file_len_tail = 0;
    uint64_t file_len_head = 0;
    if (file) {
        file_len_tail = v->file_len > head_len ? v->file_len - head_len : 0;
        file_len_head = v->file_len - file_len_tail;
    }

    int slot = vma_find_free_slot(m);
    if (slot < 0) {
        return NULL;
    }
    struct vma *tail = &m->vmas[slot];
    tail->start    = split_va;
    tail->len      = tail_len;
    tail->prot     = prot;
    tail->flags    = vflags;
    tail->backing  = backing;
    tail->file     = file ? fs_inode_hold(file) : NULL;
    tail->file_off = file_off_tail;
    tail->file_len = file_len_tail;
    v->len         = head_len;
    if (file) {
        v->file_len = file_len_head;
    }
    return tail;
}

/* Merge the VMA ending at `addr` into the one starting at `addr` when they
 * are the same kind of mapping.  glibc grows and shrinks its malloc arenas
 * with mprotect, which splits a mapping each time; without merging the VMA
 * table would fill up for good.  Special regions (stack, brk heap) carry
 * their own flag and never merge.  mm->lock held. */
static void vma_merge_at(struct mm *m, uint64_t addr) {
    struct vma *left = NULL, *right = NULL;
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        struct vma *v = &m->vmas[i];
        if (v->len == 0) {
            continue;
        }
        if (v->start + v->len == addr) {
            left = v;
        } else if (v->start == addr) {
            right = v;
        }
    }
    if (!left || !right) {
        return;
    }
    if (left->prot != right->prot || left->flags != right->flags ||
        left->backing != right->backing || left->file != right->file) {
        return;
    }
    uint64_t llen = left->len;
    uint64_t lfl  = left->file_len;
    uint64_t rfl  = right->file_len;
    if (left->file) {
        /* Same inode at contiguous offsets; the data window must be
         * contiguous too (a tail beyond EOF may only be followed by more
         * of the same) */
        if (left->file_off + llen != right->file_off) {
            return;
        }
        if (lfl < llen && rfl != 0) {
            return;
        }
        left->file_len = (lfl >= llen) ? llen + rfl : lfl;
    }
    left->len = llen + right->len;
    /* Both slots hold their own inode reference: the right one goes away */
    if (right->file) {
        fs_inode_put(right->file);
    }
    right->file = NULL;
    right->len  = 0;
}

/* Remove/shrink every VMA overlapping [start, start+len), releasing pages.
 * mm->lock held. */
static void vma_remove_range(struct mm *m, uint64_t start, uint64_t len) {
    uint64_t end = start + len;
    /* Reserve one slot up front for a potential middle split so the array
     * cannot be reallocated while this function holds VMA pointers */
    vma_reserve(m, 1);
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        struct vma *v = &m->vmas[i];
        if (v->len == 0) {
            continue;
        }
        uint64_t vs = v->start;
        uint64_t ve = vs + v->len;
        if (end <= vs || start >= ve) {
            continue;
        }

        /* Zap only the pages that fall inside the removal window */
        uint64_t zap_from = start > vs ? start : vs;
        uint64_t zap_to   = end < ve ? end : ve;
        zap_range(m, zap_from, zap_to - zap_from, v);
        /* A file of the disk let go of here lets its pages go as at a close:
         * a clean page that nothing holds any more leaves the cache now and
         * does not wait for the periodic flush.  A library unloaded before
         * its process ends goes this way, and left its first pages behind
         * until the flush came. */
        if (v->file && v->file->mount) {
            struct pc_key key = { v->file->mount, v->file->ino };
            pagecache_evict_clean(key);
        }

        uint64_t left_off = start > vs ? start : vs;  /* split point (page aligned) */

        if (start <= vs && end >= ve) {
            if (v->file) {
                fs_inode_put(v->file);
            }
            v->len = 0;
            v->file = NULL;
        } else if (start <= vs && end < ve) {
            /* Keep right part */
            v->file_off += end - vs;
            v->file_len = v->file_len > (end - vs) ? v->file_len - (end - vs) : 0;
            v->start = end;
            v->len   = ve - end;
        } else if (start > vs && end >= ve) {
            /* Keep left part */
            v->file_len = v->file_len > (start - vs) ? v->file_len - (start - vs) : 0;
            v->len = start - vs;
        } else {
            /* Split middle: keep left half, clone right half into a new slot */
            uint32_t prot    = v->prot;
            uint32_t vflags  = v->flags;
            uint32_t backing = v->backing;
            struct inode *file = v->file;
            uint64_t tail_len = ve - end;
            uint64_t foff     = file ? v->file_off + (end - vs) : 0;
            uint64_t flen0    = v->file_len;
            uint64_t flen     = flen0 > (end - vs) ? flen0 - (end - vs) : 0;
            v->file_len = flen0 > (left_off - vs) ? flen0 - (left_off - vs) : 0;
            v->len = left_off - vs;
            int j = vma_find_free_slot(m);
            if (j < 0) {
                /* No slot for the right half; pages beyond `start` are already
                 * zapped, so the range is unmapped either way */
                continue;
            }
            m->vmas[j].start    = end;
            m->vmas[j].len      = tail_len;
            m->vmas[j].prot     = prot;
            m->vmas[j].flags    = vflags;
            m->vmas[j].backing  = backing;
            m->vmas[j].file     = file ? fs_inode_hold(file) : NULL;
            m->vmas[j].file_off = foff;
            m->vmas[j].file_len = flen;
        }
    }
}

/* mm->lock held */
static int64_t vma_hole_scan(struct mm *m, uint64_t len) {
    uint64_t cand = USER_MMAP_BASE;
    while (cand + len >= cand && cand + len <= USER_MMAP_LIMIT) {
        uint64_t next_end = 0;
        if (!vma_find_overlap(m, cand, len, &next_end)) {
            return (int64_t)cand;
        }
        cand = ALIGN_UP(next_end, PAGE_SIZE);
    }
    return -ENOMEM;
}

/* mm->lock held */
static int64_t vm_mmap_locked(struct mm *m, struct fdtable *ft, uint64_t addr,
                              uint64_t length, uint32_t prot, uint32_t flags,
                              int fd, uint64_t offset) {
    if (length == 0 || length > (USER_MMAP_LIMIT - USER_MMAP_BASE)) {
        return -EINVAL;
    }
    uint64_t len = ALIGN_UP(length, PAGE_SIZE);
    if (len == 0 || len > (USER_MMAP_LIMIT - USER_MMAP_BASE)) {
        return -ENOMEM;
    }

    /* Mask to R|W|X (PROT_BTI/PROT_MTE bits ignored) */
    prot &= (PROT_READ | PROT_WRITE | PROT_EXEC);
    /* Accept and ignore advisory/compat bits */
    flags &= ~(uint32_t)MMAP_IGNORE_FLAGS;

    bool anon = (flags & MAP_ANONYMOUS) != 0;
    bool noreplace = (flags & MAP_FIXED_NOREPLACE) != 0;
    bool fixed = (flags & MAP_FIXED) != 0;
    bool shared;
    if (flags & MAP_SHARED) {
        if (anon) {
            /* MAP_SHARED anonymous is not supported yet */
            return -EINVAL;
        }
        shared = true;
    } else if (flags & MAP_PRIVATE) {
        shared = false;
    } else {
        return -EINVAL;
    }

    struct inode *file = NULL;
    uint64_t file_off = 0;
    uint64_t file_len = 0;

    if (!anon) {
        if (fd < 0 || fd >= NOFILE || !ft->ofile[fd] || ft->ofile[fd]->type != FT_FILE ||
            !ft->ofile[fd]->inode) {
            return -EBADF;
        }
        if ((offset & (PAGE_SIZE - 1UL)) != 0) {
            return -EINVAL;
        }
        uint32_t acc = ft->ofile[fd]->flags & O_ACCMODE;
        if (acc == O_WRONLY && (prot & PROT_READ)) {
            return -EPERM;
        }
        if (acc == O_RDONLY && shared && (prot & PROT_WRITE)) {
            return -EACCES;
        }
        /* The VMA owns its own inode reference (released at munmap/exit) */
        /* held as the table of descriptors holds it: the lock of a space is
         * held here, under which the lock of the files is not taken */
        file = fs_inode_hold(ft->ofile[fd]->inode);
        file_off = offset;
        /* Snapshot of readable file data; the tail beyond EOF reads as zeros */
        uint64_t avail = file->size > offset ? (uint64_t)file->size - offset : 0;
        file_len = len < avail ? len : avail;
    }

    uint64_t va = 0;
    if (addr != 0 && fixed) {
        if ((addr & (PAGE_SIZE - 1UL)) != 0 ||
            addr < USER_VA_MIN ||
            addr + len < addr ||
            addr + len > USER_STACK_GUARD) {
            if (file) {
                fs_inode_put(file);
            }
            return -EINVAL;
        }
        if (addr <= USER_SIGTRAMP_VA && addr + len > USER_SIGTRAMP_VA) {
            if (file) {
                fs_inode_put(file);
            }
            return -EINVAL;
        }
        if (noreplace && vma_find_overlap(m, addr, len, NULL)) {
            if (file) {
                fs_inode_put(file);
            }
            return -EEXIST;
        }
        va = addr;
        vma_remove_range(m, va, len);
    } else {
        if (addr >= USER_MMAP_BASE &&
            addr + len >= addr && addr + len <= USER_MMAP_LIMIT &&
            !vma_find_overlap(m, addr, len, NULL)) {
            va = addr; /* hint honored when free, like Linux */
        } else {
            int64_t r = vma_hole_scan(m, len);
            if (r < 0) {
                if (file) {
                    fs_inode_put(file);
                }
                return r;
            }
            va = (uint64_t)r;
        }
    }

    int slot = vma_alloc_slot(m);
    if (slot < 0) {
        if (file) {
            fs_inode_put(file);
        }
        return -ENOMEM;
    }

    struct vma *v = &m->vmas[slot];
    v->start    = va;
    v->len      = len;
    v->prot     = prot;
    v->flags    = shared ? VMA_MAP_SHARED : VMA_MAP_PRIVATE;
    v->backing  = anon ? VMA_BACK_ZERO : VMA_BACK_FILE;
    v->file     = file; /* reference transferred */
    v->file_off = file_off;
    v->file_len = file_len;
    if (va == m->mmap_next) {
        m->mmap_next = va + len;
    }
    vma_merge_at(m, va);
    vma_merge_at(m, va + len);
    return (int64_t)va;
}

int64_t vm_mmap(struct proc *p, uint64_t addr, uint64_t length, uint32_t prot,
                uint32_t flags, int fd, uint64_t offset) {
    struct mm *m = p->mm;
    uint64_t daif = spin_lock_irqsave(&m->lock);
    int64_t r = vm_mmap_locked(m, p->fdtab, addr, length, prot, flags, fd, offset);
    spin_unlock_irqrestore(&m->lock, daif);
    vm_sync_pending(m);
    return r;
}

int64_t vm_munmap(struct proc *p, uint64_t addr, uint64_t length) {
    if ((addr & (PAGE_SIZE - 1UL)) != 0 || length == 0 ||
        addr < USER_VA_MIN || addr >= USER_VA_LIMIT) {
        return -EINVAL;
    }
    uint64_t len = ALIGN_UP(length, PAGE_SIZE);
    if (len == 0 || addr + len < addr || addr + len > USER_VA_LIMIT) {
        return -EINVAL;
    }
    if (addr <= USER_SIGTRAMP_VA && addr + len > USER_SIGTRAMP_VA) {
        return -EINVAL;
    }
    struct mm *m = p->mm;
    uint64_t daif = spin_lock_irqsave(&m->lock);
    vma_remove_range(m, addr, len);
    if (addr >= USER_MMAP_BASE && addr + len == m->mmap_next) {
        m->mmap_next = addr;
    }
    spin_unlock_irqrestore(&m->lock, daif);
    vm_sync_pending(m);
    return 0;
}

int64_t vm_madvise_dontneed(struct proc *p, uint64_t addr, uint64_t length) {
    if ((addr & (PAGE_SIZE - 1UL)) != 0 || length == 0 ||
        addr < USER_VA_MIN || addr >= USER_VA_LIMIT) {
        return -EINVAL;
    }
    uint64_t len = ALIGN_UP(length, PAGE_SIZE);
    if (addr + len < addr || addr + len > USER_VA_LIMIT) {
        return -EINVAL;
    }
    struct mm *m = p->mm;
    uint64_t daif = spin_lock_irqsave(&m->lock);
    if (!vm_find_vma(p, addr) && !vm_find_vma(p, addr + len - 1)) {
        spin_unlock_irqrestore(&m->lock, daif);
        return -ENOMEM;
    }
    /* Drop the pages but KEEP the VMAs: anon re-faults as zeros, private file
     * pages re-fault from the page cache, shared pages are synced first. */
    uint64_t end = addr + len;
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        struct vma *v = &m->vmas[i];
        if (v->len == 0) {
            continue;
        }
        uint64_t vs = v->start;
        uint64_t ve = vs + v->len;
        if (end <= vs || addr >= ve) {
            continue;
        }
        uint64_t zap_from = addr > vs ? addr : vs;
        uint64_t zap_to   = end < ve ? end : ve;
        zap_range(m, zap_from, zap_to - zap_from, v);
    }
    spin_unlock_irqrestore(&m->lock, daif);
    vm_sync_pending(m);
    return 0;
}

int64_t vm_msync(struct proc *p, uint64_t addr, uint64_t length) {
    if ((addr & (PAGE_SIZE - 1UL)) != 0 || length == 0 ||
        addr < USER_VA_MIN || addr >= USER_VA_LIMIT) {
        return -EINVAL;
    }
    uint64_t len = ALIGN_UP(length, PAGE_SIZE);
    if (addr + len < addr || addr + len > USER_VA_LIMIT) {
        return -EINVAL;
    }
    struct mm *m = p->mm;
    uint64_t daif = spin_lock_irqsave(&m->lock);
    bool found = false;
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        struct vma *v = &m->vmas[i];
        if (v->len == 0 || v->backing != VMA_BACK_FILE ||
            !(v->flags & VMA_MAP_SHARED)) {
            continue;
        }
        uint64_t vs = v->start;
        uint64_t ve = vs + v->len;
        if (addr >= ve || addr + len <= vs) {
            continue;
        }
        found = true;
        uint64_t ov_from = addr > vs ? addr : vs;
        uint64_t ov_to   = (addr + len) < ve ? (addr + len) : ve;
        uint32_t first   = (uint32_t)((ov_from - v->start + v->file_off) >> PAGE_SHIFT);
        uint32_t last    = (uint32_t)((ov_to - 1 - v->start + v->file_off) >> PAGE_SHIFT);
        /* written once the lock of the space is let go */
        sync_note(m, v->file, first, last);
    }
    if (!found && !vm_find_vma(p, addr)) {
        spin_unlock_irqrestore(&m->lock, daif);
        return -ENOMEM;
    }
    spin_unlock_irqrestore(&m->lock, daif);
    vm_sync_pending(m);
    return 0;
}

/* --- mprotect --- */

/* PTE flags for a page under new protection `prot` of VMA v.  Private file
 * pages stay RO (COW on write); anonymous pages upgrade in place only when
 * they have a single reference; PROT_NONE yields an access-denied PTE. */
static uint32_t mprotect_pte_flags(const struct vma *v, uint32_t prot, uint64_t pa) {
    uint32_t flags = 0;
    if (prot & PROT_EXEC) {
        flags |= MMU_USER_X;
    }
    bool want_w = (prot & PROT_WRITE) != 0;
    bool writable;
    if (!(prot & (PROT_READ | PROT_WRITE | PROT_EXEC))) {
        return 0; /* PROT_NONE: AP = no access */
    }
    if (v->backing == VMA_BACK_FILE) {
        writable = want_w && (v->flags & VMA_MAP_SHARED);
    } else {
        writable = want_w;
        if (writable && pa != mmu_zero_page_pa() &&
            page_ref_get((void *)PHYS_TO_VIRT(pa)) > 1) {
            writable = false; /* COW-shared anon page stays RO */
        }
    }
    flags |= writable ? MMU_USER_RW : MMU_USER_RO;
    return flags;
}

int64_t vm_mprotect(struct proc *p, uint64_t addr, uint64_t length, uint32_t prot) {
    if ((addr & (PAGE_SIZE - 1UL)) != 0 || length == 0 ||
        addr < USER_VA_MIN || addr >= USER_VA_LIMIT) {
        return -EINVAL;
    }
    uint64_t len = ALIGN_UP(length, PAGE_SIZE);
    uint64_t end = addr + len;
    if (len == 0 || end < addr || end > USER_VA_LIMIT) {
        return -EINVAL;
    }
    if (addr <= USER_SIGTRAMP_VA && end > USER_SIGTRAMP_VA) {
        return -EINVAL;
    }
    prot &= (PROT_READ | PROT_WRITE | PROT_EXEC);

    struct mm *m = p->mm;
    uint64_t daif = spin_lock_irqsave(&m->lock);

    /* Split boundary VMAs so covered ranges are exactly bounded */
    for (;;) {
        struct vma *v = NULL;
        for (uint32_t i = 0; i < m->vma_cap; i++) {
            struct vma *c = &m->vmas[i];
            if (c->len == 0 || c->start >= end || c->start + c->len <= addr) {
                continue;
            }
            if ((c->start < addr && c->start + c->len > addr) ||
                (c->start < end && c->start + c->len > end)) {
                v = c;
                break;
            }
        }
        if (!v) {
            break;
        }
        uint64_t split = (v->start < addr && v->start + v->len > addr) ? addr : end;
        if (!vma_split(m, v, split)) {
            spin_unlock_irqrestore(&m->lock, daif);
            return -ENOMEM;
        }
    }

    /* Verify full coverage (no unmapped holes) and update prot */
    uint64_t covered = 0;
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        struct vma *v = &m->vmas[i];
        if (v->len == 0 || v->start < addr || v->start + v->len > end) {
            continue;
        }
        covered += v->len;
        v->prot = prot;
    }
    if (covered != len) {
        spin_unlock_irqrestore(&m->lock, daif);
        return -ENOMEM;
    }

    /* Rewrite live PTEs in the range */
    for (uint64_t va = addr; va < end; va += PAGE_SIZE) {
        uint64_t pte = mmu_get_user_pte(m->pagetable, va);
        if (!(pte & 1UL)) {
            continue;
        }
        uint64_t pa = pte & MMU_PTE_ADDR_MASK;
        struct vma *v = vm_find_vma(p, va);
        if (!v) {
            continue;
        }
        mmu_set_pte(m->pagetable, va, pa, mprotect_pte_flags(v, prot, pa), false);
    }
    vma_merge_at(m, addr);
    vma_merge_at(m, end);
    tlb_flush_all();
    spin_unlock_irqrestore(&m->lock, daif);
    return 0;
}

/* --- mremap --- */
#define MREMAP_MAYMOVE 1U
#define MREMAP_FIXED   2U

/* mm->lock held */
static int64_t vm_mremap_locked(struct mm *m, uint64_t old_addr, uint64_t old_len,
                                uint64_t new_len, uint32_t flags, uint64_t new_addr) {
    if ((old_addr & (PAGE_SIZE - 1UL)) != 0 || old_len == 0 || new_len == 0 ||
        old_addr < USER_VA_MIN || old_addr >= USER_VA_LIMIT) {
        return -EINVAL;
    }
    uint64_t old_pg = ALIGN_UP(old_len, PAGE_SIZE);
    uint64_t new_pg = ALIGN_UP(new_len, PAGE_SIZE);
    uint64_t old_end = old_addr + old_pg;
    if (old_end <= old_addr || old_end > USER_VA_LIMIT) {
        return -EINVAL;
    }
    if ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE)) {
        return -EINVAL;
    }
    if ((flags & MREMAP_FIXED) &&
        ((new_addr & (PAGE_SIZE - 1UL)) != 0 || new_addr < USER_VA_MIN ||
         new_addr >= USER_VA_LIMIT)) {
        return -EINVAL;
    }

    /* Locate a single VMA fully covering [old_addr, old_end) */
    struct vma *v = NULL;
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        struct vma *c = &m->vmas[i];
        if (c->len > 0 && c->start <= old_addr && c->start + c->len >= old_end) {
            v = c;
            break;
        }
    }
    if (!v) {
        return -EFAULT;
    }

    if (new_pg == old_pg) {
        return (int64_t)old_addr; /* same size: the range stays as it is */
    }

    /* Reserve slots up front (two splits + the moved clone) so VMA pointers
     * below stay valid even when the array grows */
    if (vma_reserve(m, 3) < 0) {
        return -ENOMEM;
    }

    /* Trim the containing VMA down to exactly [old_addr, old_end).  Whatever
     * follows at old_end -- a tail of the VMA just split off, or a foreign
     * mapping -- may hold live pages of a different allocation: adjacent
     * equal mappings are merged into one VMA, so "same VMA" does not mean
     * "same allocation".  Nothing beyond old_end is ever absorbed below. */
    if (v->start < old_addr) {
        v = vma_split(m, v, old_addr);
        if (!v) {
            return -ENOMEM;
        }
    }
    if (v->start + v->len > old_end) {
        if (!vma_split(m, v, old_end)) {
            return -ENOMEM;
        }
    }

    /* Shrink: zap the tail and trim */
    if (new_pg < old_pg) {
        zap_range(m, old_addr + new_pg, old_pg - new_pg, v);
        if (v->file) {
            uint64_t trim = old_pg - new_pg;
            v->file_len = v->file_len > trim ? v->file_len - trim : 0;
        }
        v->len -= old_pg - new_pg;
        if (v->len == 0 && v->file) {
            fs_inode_put(v->file);
            v->file = NULL;
        }
        vma_merge_at(m, old_addr);
        vma_merge_at(m, old_addr + new_pg);
        return (int64_t)old_addr;
    }

    uint64_t delta = new_pg - old_pg;

    /* Grow in place, and only into free address space.  Like Linux, which
     * expands a mapping only at the very end of its VMA and otherwise moves
     * the pages: the range was trimmed to [old_addr, old_end) above, so any
     * VMA found at old_end owns pages that must not change hands. */
    if (old_end + delta >= old_end &&
        old_end + delta <= USER_STACK_GUARD &&
        !vma_find_overlap(m, old_end, delta, NULL)) {
        v->len += delta;
        vma_merge_at(m, old_addr);
        vma_merge_at(m, old_end + delta);
        return (int64_t)old_addr;
    }

    if (!(flags & MREMAP_MAYMOVE)) {
        return -ENOMEM;
    }

    /* Move to a new region preserving contents page by page */
    uint64_t dest = 0;
    if (flags & MREMAP_FIXED) {
        if (vma_find_overlap(m, new_addr, new_pg, NULL) ||
            (new_addr <= old_end && new_addr + new_pg > old_addr)) {
            return -ENOMEM;
        }
        if (new_addr <= USER_SIGTRAMP_VA && new_addr + new_pg > USER_SIGTRAMP_VA) {
            return -EINVAL;
        }
        dest = new_addr;
    } else {
        int64_t r = vma_hole_scan(m, new_pg);
        if (r < 0) {
            return r;
        }
        dest = (uint64_t)r;
    }

    /* Copy currently-mapped pages; unmapped pages re-fault lazily in the
     * cloned VMA (same backing/prot). */
    for (uint64_t va = old_addr; va < old_end; va += PAGE_SIZE) {
        uint64_t pte = mmu_get_user_pte(m->pagetable, va);
        if (!(pte & 1UL)) {
            continue;
        }
        uint64_t pa = pte & MMU_PTE_ADDR_MASK;
        if (pa == mmu_zero_page_pa()) {
            continue; /* dest pages read as zeros until written */
        }
        void *np = palloc();
        if (!np) {
            /* Unwind: zap the pages we already moved */
            zap_range(m, dest, va - old_addr, NULL);
            return -ENOMEM;
        }
        memcpy(np, (const void *)PHYS_TO_VIRT(pa), PAGE_SIZE);
        bool shared = (v->flags & VMA_MAP_SHARED) != 0;
        uint32_t pflags = (v->prot & PROT_EXEC) ? MMU_USER_X : 0;
        pflags |= (v->prot & PROT_WRITE) ? MMU_USER_RW : MMU_USER_RO;
        if (pagecache_owns_pa(pa) && !shared) {
            /* private file page: the copy owns no cache ref; make it plain
             * writable so it behaves like an anon page from now on */
            pflags |= MMU_USER_RW;
        }
        if (mmu_set_pte(m->pagetable, dest + (va - old_addr), VIRT_TO_PHYS(np),
                        pflags, false) < 0) {
            pfree(np);
            zap_range(m, dest, va - old_addr, NULL);
            return -ENOMEM;
        }
    }
    tlb_flush_all();

    /* Detach the old (exact-sized) VMA and install the moved clone */
    int slot = vma_find_free_slot(m);
    if (slot < 0) {
        zap_range(m, dest, new_pg, NULL);
        return -ENOMEM;
    }
    struct vma *nv = &m->vmas[slot];
    if (nv == v) {
        zap_range(m, dest, new_pg, NULL);
        return -ENOMEM;
    }

    /* Release v's pages; its inode reference transfers to the clone */
    zap_range(m, v->start, v->len, v);
    nv->start    = dest;
    nv->len      = new_pg;
    nv->prot     = v->prot;
    nv->flags    = v->flags;
    nv->backing  = v->backing;
    nv->file     = v->file;
    nv->file_off = v->file_off;
    nv->file_len = v->file_len;
    v->len       = 0;
    v->file      = NULL;
    if (dest == m->mmap_next) {
        m->mmap_next = dest + new_pg;
    }
    vma_merge_at(m, dest);
    vma_merge_at(m, dest + new_pg);
    return (int64_t)dest;
}

int64_t vm_mremap(struct proc *p, uint64_t old_addr, uint64_t old_len,
                  uint64_t new_len, uint32_t flags, uint64_t new_addr) {
    struct mm *m = p->mm;
    uint64_t daif = spin_lock_irqsave(&m->lock);
    int64_t r = vm_mremap_locked(m, old_addr, old_len, new_len, flags, new_addr);
    spin_unlock_irqrestore(&m->lock, daif);
    vm_sync_pending(m);
    return r;
}

/* --- mincore --- */

int vm_mincore(struct proc *p, uint64_t addr, uint64_t length, uint8_t *kvec) {
    if ((addr & (PAGE_SIZE - 1UL)) != 0 || length == 0 ||
        addr < USER_VA_MIN || addr >= USER_VA_LIMIT) {
        return -EINVAL;
    }
    uint64_t len = ALIGN_UP(length, PAGE_SIZE);
    uint64_t end = addr + len;
    if (end < addr || end > USER_VA_LIMIT) {
        return -EINVAL;
    }
    struct mm *m = p->mm;
    uint64_t daif = spin_lock_irqsave(&m->lock);
    uint64_t n = len >> PAGE_SHIFT;
    uint64_t covered = 0;
    int rc = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t va = addr + (i << PAGE_SHIFT);
        uint64_t pte = mmu_get_user_pte(m->pagetable, va);
        kvec[i] = (pte & 1UL) ? 1 : 0;
        struct vma *v = vm_find_vma(p, va);
        if (!v) {
            rc = -ENOMEM; /* hole: Linux returns EAGAIN/ENOMEM mid-vector */
            break;
        }
        covered += PAGE_SIZE;
    }
    spin_unlock_irqrestore(&m->lock, daif);
    if (rc == 0 && covered != len) {
        return -ENOMEM;
    }
    return rc;
}

int64_t vm_brk_resize(struct proc *p, uint64_t old_pg, uint64_t new_pg) {
    (void)old_pg;
    struct mm *m = p->mm;
    uint64_t daif = spin_lock_irqsave(&m->lock);
    /* Locate or create the heap VMA anchored at ALIGN_UP(brk_start) */
    uint64_t heap_start = ALIGN_UP(m->brk_start, PAGE_SIZE);
    struct vma *heap = NULL;
    if (new_pg > heap_start) {
        for (uint32_t i = 0; i < m->vma_cap; i++) {
            struct vma *v = &m->vmas[i];
            /* The flag, not just the address: a merged anonymous mapping
             * could otherwise pass for the heap once brk was trimmed back */
            if (v->len > 0 && (v->flags & VMA_HEAP) &&
                v->backing == VMA_BACK_ZERO && v->start == heap_start) {
                heap = v;
                break;
            }
        }
        if (!heap) {
            if (vma_find_overlap(m, heap_start, new_pg - heap_start, NULL)) {
                spin_unlock_irqrestore(&m->lock, daif);
                return -ENOMEM;
            }
            int slot = vma_alloc_slot(m);
            if (slot < 0) {
                spin_unlock_irqrestore(&m->lock, daif);
                return -ENOMEM;
            }
            heap = &m->vmas[slot];
            heap->start    = heap_start;
            heap->len      = 0;
            heap->prot     = PROT_READ | PROT_WRITE;
            heap->flags    = VMA_MAP_PRIVATE | VMA_HEAP;
            heap->backing  = VMA_BACK_ZERO;
            heap->file     = NULL;
            heap->file_off = 0;
            heap->file_len = 0;
        } else {
            /* Growing an existing heap VMA: refuse to collide with other
             * mappings (mmap'd arenas above brk), like Linux ENOMEM. */
            bool hit = false;
            for (uint32_t k = 0; k < m->vma_cap; k++) {
                struct vma *c = &m->vmas[k];
                if (c->len > 0 && c != heap &&
                    new_pg > c->start && heap_start < c->start + c->len) {
                    hit = true;
                    break;
                }
            }
            if (hit) {
                spin_unlock_irqrestore(&m->lock, daif);
                return -ENOMEM;
            }
        }
        heap->len = new_pg - heap_start;
    }

    if (new_pg < old_pg) {
        /* Shrink: release pages, trim (or drop) the heap VMA */
        zap_range(m, new_pg, old_pg - new_pg, NULL);
        if (heap) {
            heap->len = new_pg > heap_start ? new_pg - heap_start : 0;
        }
    }
    spin_unlock_irqrestore(&m->lock, daif);
    return 0;
}

/* --- Fault handling --- */

static uint32_t vma_pte_flags(const struct vma *v, bool want_rw) {
    uint32_t flags = (v->prot & PROT_EXEC) ? MMU_USER_X : 0;
    flags |= want_rw ? MMU_USER_RW : MMU_USER_RO;
    return flags;
}

/* The size of a file now.  An inode of a filesystem on a disk is made for
 * each lookup and keeps the size of that moment, so the filesystem is
 * asked; the inode of a file in RAM is the file's own. */
static uint64_t file_size_now(struct inode *in) {
    if (in->mount && in->mount->ops && in->mount->ops->stat) {
        struct malix_stat st;
        if (in->mount->ops->stat(in, &st) == 0) {
            return st.size;
        }
    }
    return in->size;
}

/* What a fault under the lock of a space cannot do there, and asks of the
 * one taking the fault outside the lock (vm_take_fault): the page of a file,
 * which may be the disk's to answer, and the size of the file, which the
 * filesystem is asked for under its lock that sleeps. */
struct fault_ask {
    bool          page;      /* the page KEY.PGIDX of the file, to be had of the cache */
    struct pc_key key;
    uint32_t      pgidx;
    struct inode *file;      /* held (a reference) since the ask, let go of outside */
    bool          sized;     /* the size of SIZE_FILE was read, outside the lock: */
    uint64_t      size_now;
    struct inode *size_file; /* held (a reference) while the fault goes on */
};

/* The fault asks for the page of FILE at KEY.PGIDX, or for the size of FILE
 * alone.  mm->lock held: the inode is held without the lock of the files. */
static int fault_ask_for(struct fault_ask *ask, struct pc_key key, uint32_t pgidx,
                         struct inode *file, bool page) {
    ask->page  = page;
    ask->key   = key;
    ask->pgidx = pgidx;
    ask->file  = fs_inode_hold(file);
    return VM_FAULT_ASK;
}

/* Map a page of a file-backed VMA at va.  mm->lock held.
 *
 * A page is the file's or it is not.  The mapping covers as much of the
 * file as it did when it was made (file_len), and the file may have been
 * cut since: a page it no longer has is not mapped, and the fault is
 * SIGBUS, as on Linux.  (It was a page of zeros.)  Past file_len, a loaded
 * segment keeps zeros for its BSS (VMA_TAIL_ZERO), and a mapping a program
 * made has the file's page, or SIGBUS where the file has none. */
static int fault_in_file_page(struct mm *m, struct vma *v, uint64_t va, bool write,
                              struct fault_ask *ask) {
    uint32_t pgidx_in_vma = (uint32_t)((va - v->start) >> PAGE_SHIFT);
    uint64_t page_file_start = v->file_off + ((uint64_t)pgidx_in_vma << PAGE_SHIFT);
    /* how much of the mapping's file data is on the page, as it was made */
    int64_t data_avail = (int64_t)(v->file_off + v->file_len) - (int64_t)page_file_start;
    struct pc_key key = { v->file->mount, v->file->ino };
    uint32_t pgidx = (uint32_t)(page_file_start >> PAGE_SHIFT);

    if (data_avail <= 0 && (v->flags & VMA_TAIL_ZERO)) {
        /* past the file data of a loaded segment: anonymous zero page (BSS) */
        if (write) {
            void *anon = palloc_zero();
            if (!anon) {
                return -ENOMEM;
            }
            mmu_set_pte(m->pagetable, va, VIRT_TO_PHYS(anon),
                        vma_pte_flags(v, true), false);
        } else {
            mmu_set_pte(m->pagetable, va, mmu_zero_page_pa(), vma_pte_flags(v, false),
                        false);
        }
        tlb_flush_all();
        return 0;
    }

    /* A page that the mapping's data covers whole and that the cache has is
     * the file's, or one a write is making (asked of below): what a truncate
     * or an unlink took out of a file is not in the cache.  So the file is
     * not asked here, and the faults of a program's own pages cost what they
     * did. */
    /* the size of the file as it was read outside the lock, for this file */
    bool sized = ask->sized && ask->size_file == v->file;
    void *pg = NULL;
    int64_t have = (int64_t)PAGE_SIZE;
    if (data_avail >= (int64_t)PAGE_SIZE) {
        pg = pagecache_get_page(key, pgidx, false, NULL);
    }
    if (!pg) {
        if (sized) {
            /* how much of the file is on the page now */
            have = (int64_t)ask->size_now - (int64_t)page_file_start;
            if (have <= 0) {
                return VM_FAULT_SIGBUS;
            }
            if (data_avail > 0 && data_avail < have) {
                have = data_avail; /* the BSS of the segment starts on this page */
            }
            /* in the cache since the page was had of it outside the lock */
            pg = pagecache_get_page(key, pgidx, false, NULL);
        }
        if (!pg) {
            /* The page is had of the page cache outside the lock of the
             * space, where the disk may be asked, and the size of the file is
             * read there too: the fault is taken again then (vm_take_fault).
             * A page taken out of the cache meanwhile is asked for again. */
            return fault_ask_for(ask, key, pgidx, v->file, true);
        }
    }
    /* A write is making the page and has not said the file's new size: the
     * page is not the file's yet.  What the file has now is asked, and a page
     * past that is not mapped. */
    if (pagecache_page_filling(pg)) {
        if (!sized) {
            pagecache_put_page(pg);
            return fault_ask_for(ask, key, pgidx, v->file, false);
        }
        if ((int64_t)ask->size_now <= (int64_t)page_file_start) {
            pagecache_put_page(pg);
            return VM_FAULT_SIGBUS;
        }
    }
    if (have >= (int64_t)PAGE_SIZE) {
        /* Full page of file data: shared page-cache page */
        if (v->flags & VMA_MAP_SHARED) {
            bool rw = (v->prot & PROT_WRITE) != 0;
            if (rw) {
                /* Map-time dirty marking: a writable shared mapping counts as
                 * a future write, which is safe (writeback is idempotent). */
                pagecache_mark_dirty(pg);
            }
            mmu_set_pte(m->pagetable, va, VIRT_TO_PHYS(pg),
                        vma_pte_flags(v, rw), false);
        } else {
            /* MAP_PRIVATE: always read-only + COW; writes copy to an anon page
             * and release this reference at that point (see break_cow). */
            mmu_set_pte(m->pagetable, va, VIRT_TO_PHYS(pg), vma_pte_flags(v, false),
                        (v->prot & PROT_WRITE) != 0);
        }
        /* The PTE now owns the reference taken by pagecache_get_page; it is
         * released by mmu_zap_user_page/mmu_destroy_user_pt at unmap/exit. */
    } else if (data_avail <= 0) {
        /* Entirely beyond file data: anonymous zero page (BSS-style tail) */
        if (write) {
            void *pg = palloc_zero();
            if (!pg) {
                return -ENOMEM;
            }
            mmu_set_pte(m->pagetable, va, VIRT_TO_PHYS(pg),
                        vma_pte_flags(v, true), false);
        } else {
            mmu_set_pte(m->pagetable, va, mmu_zero_page_pa(), vma_pte_flags(v, false),
                        false);
        }
    } else {
        /* The page straddles the end of the file data: private copy with the
         * tail zeroed so BSS semantics hold (the cache page may hold the
         * file's next bytes in its tail).  Writes to this anon copy of a
         * MAP_SHARED mapping are not written back (documented limitation). */
        void *copy = palloc();
        if (!copy) {
            pagecache_put_page(pg);
            return -ENOMEM;
        }
        memcpy(copy, pg, PAGE_SIZE);
        memset((uint8_t *)copy + have, 0, (size_t)(PAGE_SIZE - (uint64_t)have));
        pagecache_put_page(pg);
        mmu_set_pte(m->pagetable, va, VIRT_TO_PHYS(copy),
                    vma_pte_flags(v, (v->prot & PROT_WRITE) != 0), false);
    }
    tlb_flush_all();
    return 0;
}

/* Break COW on a present, writable-denied PTE.  mm->lock held. */
static int break_cow(struct mm *m, struct vma *v, uint64_t va, uint64_t pte) {
    uint64_t pa = pte & MMU_PTE_ADDR_MASK;
    void *old_va = (void *)PHYS_TO_VIRT(pa);

    if (pa == mmu_zero_page_pa()) {
        /* First write to a lazily-read anonymous page: contents are zeros */
        void *pg = palloc_zero();
        if (!pg) {
            return -ENOMEM;
        }
        mmu_set_pte(m->pagetable, va, VIRT_TO_PHYS(pg), vma_pte_flags(v, true), false);
        tlb_flush_all();
        return 0;
    }

    if (pagecache_owns_pa(pa)) {
        if (v->flags & VMA_MAP_SHARED) {
            /* Shared cache page: remap writable and mark dirty */
            pagecache_mark_dirty(old_va);
            mmu_set_pte(m->pagetable, va, pa, vma_pte_flags(v, true), false);
            tlb_flush_all();
            return 0;
        }
        /* MAP_PRIVATE file page: always copy, never mutate the cache page */
        void *pg = palloc();
        if (!pg) {
            return -ENOMEM;
        }
        memcpy(pg, old_va, PAGE_SIZE);
        mmu_set_pte(m->pagetable, va, VIRT_TO_PHYS(pg), vma_pte_flags(v, true), false);
        pagecache_put_page(old_va);
        tlb_flush_all();
        return 0;
    }

    /* Plain anonymous COW page shared after fork */
    if (page_ref_get(old_va) == 1) {
        /* Sole remaining reference: upgrade back to writable in place */
        mmu_set_pte(m->pagetable, va, pa, vma_pte_flags(v, true), false);
    } else {
        void *pg = palloc();
        if (!pg) {
            return -ENOMEM;
        }
        memcpy(pg, old_va, PAGE_SIZE);
        mmu_set_pte(m->pagetable, va, VIRT_TO_PHYS(pg), vma_pte_flags(v, true), false);
        pfree(old_va);
    }
    tlb_flush_all();
    return 0;
}

/* mm->lock held */
static int vm_handle_fault_locked(struct mm *m, uint64_t fault_va, bool write,
                                  bool instr, struct fault_ask *ask) {
    if (!m || !m->pagetable) {
        return -1;
    }
    uint64_t va = ALIGN_DOWN(fault_va, PAGE_SIZE);
    if (va < USER_VA_MIN || va >= USER_VA_LIMIT) {
        return -1;
    }
    if (va == USER_SIGTRAMP_VA) {
        return -1; /* always mapped by exec; faulting here is fatal */
    }

    struct vma *v = NULL;
    for (uint32_t i = 0; i < m->vma_cap; i++) {
        if (vma_contains(&m->vmas[i], va)) {
            v = &m->vmas[i];
            break;
        }
    }
    if (!v) {
        return -1; /* includes the stack guard page */
    }
    if (write && !(v->prot & PROT_WRITE)) {
        return -1;
    }
    if (instr && !(v->prot & PROT_EXEC)) {
        return -1;
    }
    if (!write && !instr && !(v->prot & PROT_READ)) {
        return -1; /* PROT_NONE region: any access is fatal (like Linux) */
    }

    uint64_t pte = mmu_get_user_pte(m->pagetable, va);
    if (pte & 1UL) { /* present */
        if (write) {
            return break_cow(m, v, va, pte);
        }
        /* Read/execute fault on a present page: sibling threads (CLONE_VM)
         * fault on the same lazily-mapped page at the same time, and whoever
         * loses the race for mm->lock finds the PTE already valid.  The VMA
         * check above passed, so retry the access when the mapping permits
         * it (Linux "spurious fault"); anything else is a real fault. */
        if (mmu_pte_permits(pte, instr)) {
            return 0;
        }
        kprintf("[vm] fatal: present pte is unusable va=%lx pte=%lx\n", va, pte);
        return -1;
    }

    if (v->backing == VMA_BACK_FILE) {
        return fault_in_file_page(m, v, va, write, ask);
    }
    if (v->backing == VMA_BACK_ZERO) {
        if (write) {
            void *pg = palloc_zero();
            if (!pg) {
                return -ENOMEM;
            }
            mmu_set_pte(m->pagetable, va, VIRT_TO_PHYS(pg), vma_pte_flags(v, true), false);
        } else {
            /* Reads map the shared zero page; a later write COW-breaks it */
            mmu_set_pte(m->pagetable, va, mmu_zero_page_pa(), vma_pte_flags(v, false),
                        false);
        }
        tlb_flush_all();
        return 0;
    }
    return -1;
}

/* A fault of P at FAULT_VA: taken under the lock of its space, and where
 * that asks for what is the disk's to answer, answered outside the lock and
 * taken again.  The lock of a space is a spinlock: a page read from the disk
 * under it kept the interrupts off of that CPU for as long as the disk
 * answered, and of every one that came to that space or to the disk. */
#define VM_FAULT_PASSES 32

static int vm_take_fault(struct proc *p, uint64_t fault_va, bool write, bool instr) {
    struct mm *m = p->mm;
    struct fault_ask ask;
    memset(&ask, 0, sizeof(ask));
    int rc = -ENOMEM;
    for (int pass = 0; pass < VM_FAULT_PASSES; pass++) {
        uint64_t daif = spin_lock_irqsave(&m->lock);
        rc = vm_handle_fault_locked(m, fault_va, write, instr, &ask);
        spin_unlock_irqrestore(&m->lock, daif);
        if (rc != VM_FAULT_ASK) {
            break;
        }
        /* Outside the lock of the space.  The size of the file is asked of
         * the filesystem, and the page of the page cache, which may ask the
         * disk; all through locks that sleep.  The reference on the file,
         * taken under the lock with the ask, keeps the inode for it: the
         * mapping that held it may have been let go of meanwhile. */
        if (ask.sized && ask.size_file != ask.file) {
            fs_inode_put(ask.size_file); /* it is another file that is asked of now */
            ask.sized = false;
        }
        ask.size_now = file_size_now(ask.file);
        if (ask.sized) {
            fs_inode_put(ask.file);
        } else {
            ask.size_file = ask.file;
            ask.sized = true;
        }
        if (ask.page) {
            /* Only a page the file has is had of the cache, as the fault
             * under the lock asked the file's size first: a page kept from
             * before a cut is not the file's, though the cache still has
             * it. */
            if (ask.size_now > ((uint64_t)ask.pgidx << PAGE_SHIFT)) {
                void *pg = pagecache_get_page(ask.key, ask.pgidx, true, NULL);
                if (pg) {
                    pagecache_put_page(pg);
                }
            }
            ask.page = false;
        }
    }
    if (ask.sized) {
        fs_inode_put(ask.size_file);
    }
    if (rc == VM_FAULT_ASK) {
        rc = -ENOMEM; /* asked that many times, and the page was never the file's to map */
    }
    return rc;
}

int vm_handle_fault(struct proc *p, uint64_t fault_va, bool write, bool instr) {
    if (!p || !p->mm) {
        return -1;
    }
    return vm_take_fault(p, fault_va, write, instr);
}

int vm_ensure_mapped(struct proc *p, uint64_t va, bool write) {
    if (!p || !p->mm) {
        return -1;
    }
    uint64_t page = ALIGN_DOWN(va, PAGE_SIZE);
    if (page < USER_VA_MIN || page >= USER_VA_LIMIT) {
        return -1;
    }
    if (page == USER_SIGTRAMP_VA) {
        return 0;
    }
    struct mm *m = p->mm;
    uint64_t daif = spin_lock_irqsave(&m->lock);
    bool mapped = (mmu_get_user_pte(m->pagetable, page) & 1UL) != 0UL;
    spin_unlock_irqrestore(&m->lock, daif);
    if (mapped) {
        return 0;
    }
    int rc = vm_take_fault(p, page, write, false);
    /* The kernel reached for the page itself, for a syscall or a futex: the
     * address is not one it can use, which is all the caller is told */
    return rc == VM_FAULT_SIGBUS ? -1 : rc;
}

/* --- shared mm lifecycle --- */

struct mm *vm_mm_create(void) {
    struct mm *m = (struct mm *)kzalloc(sizeof(*m));
    if (!m) {
        return NULL;
    }
    spin_init(&m->lock);
    m->refcnt = 1;
    return m;
}

void vm_mm_ref(struct mm *m) {
    if (!m) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&m->lock);
    m->refcnt++;
    spin_unlock_irqrestore(&m->lock, daif);
}

void vm_mm_release(struct mm *m) {
    if (!m) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&m->lock);
    int rc = --m->refcnt;
    uint64_t *pt = NULL;
    struct vma *vmas = NULL;
    struct inode *exec_in = NULL;
    uint32_t vcap = m->vma_cap;
    if (rc == 0) {
        pt = m->pagetable;
        vmas = m->vmas;
        exec_in = m->exec_inode;
        m->pagetable = NULL;
        m->vmas = NULL;
        m->vma_cap = 0;
        m->exec_inode = NULL;
    }
    spin_unlock_irqrestore(&m->lock, daif);
    if (rc > 0) {
        return;
    }
    /* Last reference: release pages VMA by VMA, then the page tables */
    if (pt) {
        for (uint32_t i = 0; i < vcap; i++) {
            struct vma *v = &vmas[i];
            if (v->len > 0) {
                /* a shared mapping of a file: what it wrote goes back to the file */
                bool shared = v->file && (v->flags & VMA_MAP_SHARED);
                uint64_t first_va = 0, last_va = 0;
                bool any = false;
                for (uint64_t va = v->start; va < v->start + v->len; va += PAGE_SIZE) {
                    uint64_t pa = mmu_zap_user_page(m, pt, va);
                    if (pa) {
                        release_mapped_page(pa);
                        if (shared) {
                            if (!any) {
                                first_va = va;
                            }
                            last_va = va;
                            any = true;
                        }
                    }
                }
                if (any) {
                    uint64_t off = v->file_off - v->start;
                    sync_note(m, v->file, (uint32_t)((first_va + off) >> PAGE_SHIFT),
                              (uint32_t)((last_va + off) >> PAGE_SHIFT));
                }
            }
            if (v->file) {
                /* Evict the clean cache-only pages of this mapping now so
                 * teardown does not wait for the periodic flush (MemFree
                 * returns to its pre-exec value promptly) */
                if (v->file->mount) {
                    struct pc_key key = { v->file->mount, v->file->ino };
                    pagecache_evict_clean(key);
                }
                fs_inode_put(v->file);
                v->file = NULL;
            }
        }
        tlb_flush_all();
        mmu_free_parked_tables(m);
        mmu_destroy_user_pt(pt);
        if (vmas) {
            kfree(vmas);
        }
    }
    if (exec_in) {
        struct pc_key key = { exec_in->mount, exec_in->ino };
        fs_inode_put(exec_in);
        pagecache_evict_clean(key);
    }
    vm_sync_pending(m);
    kfree(m);
}

/* Caller must hold parent->lock (proc_clone serializes the whole fork copy:
 * pagetable + VMAs) so a sibling thread cannot break COW or install PTEs
 * mid-copy. */
int vm_copy_vmas(struct mm *child, struct mm *parent) {
    if (parent->vma_cap == 0 || !parent->vmas) {
        return 0;
    }
    if (vm_ensure_vmas(child, parent->vma_cap) < 0) {
        return -ENOMEM;
    }
    memcpy(child->vmas, parent->vmas, parent->vma_cap * sizeof(struct vma));
    child->vma_cap = parent->vma_cap;
    /* A reference on the inode of every file mapped, each held as the copy
     * is: the fork holds the lock of the parent's space here, under which
     * the lock of the files is not taken, and the parent's mappings hold
     * theirs while its space is locked. */
    for (uint32_t i = 0; i < child->vma_cap; i++) {
        if (child->vmas[i].len > 0 && child->vmas[i].file) {
            child->vmas[i].file = fs_inode_hold(child->vmas[i].file);
        }
    }
    return 0;
}

void vm_init(void) {
    /* Nothing yet: the shared zero page lives in mmu.c */
}
