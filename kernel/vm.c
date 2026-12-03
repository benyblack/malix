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
 * Locking: a process's VMAs are only touched from its own thread.  Shared
 * state (page cache, page refcounts) carries its own locks.  tlb_flush_all()
 * broadcasts an invalidation so concurrent CPUs never keep stale PTEs. */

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

struct vma *vm_find_vma(struct proc *p, uint64_t va) {
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        if (vma_contains(&p->vmas[i], va)) {
            return &p->vmas[i];
        }
    }
    return NULL;
}

int vm_ensure_vmas(struct proc *p, uint32_t n) {
    if (p->vmas && p->vma_cap >= n) {
        return 0;
    }
    if (n > VMAS_MAX) {
        return -ENOMEM;
    }
    uint32_t new_cap = p->vma_cap ? p->vma_cap : VMAS_INIT;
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
    if (p->vmas) {
        memcpy(nv, p->vmas, p->vma_cap * sizeof(struct vma));
        kfree(p->vmas);
    }
    p->vmas    = nv;
    p->vma_cap = new_cap;
    return 0;
}

/* Find a free slot without growing the array (callers that hold VMA pointers
 * across allocation must vm_ensure_vmas() first so the array cannot move). */
static int vma_find_free_slot(struct proc *p) {
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        if (p->vmas[i].len == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* Guarantee at least `need` free slots, growing the array only when the
 * existing capacity really is exhausted (a full-capacity table with free
 * slots must never fail here). */
static int vma_reserve(struct proc *p, uint32_t need) {
    uint32_t free_slots = 0;
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        if (p->vmas[i].len == 0 && ++free_slots >= need) {
            return 0;
        }
    }
    return vm_ensure_vmas(p, p->vma_cap + (need - free_slots));
}

static int vma_alloc_slot(struct proc *p) {
    int slot = vma_find_free_slot(p);
    if (slot >= 0) {
        return slot;
    }
    if (vm_ensure_vmas(p, p->vma_cap + 1) < 0) {
        return -1;
    }
    return vma_find_free_slot(p);
}

/* Release a mapped user page according to its kind.  Shared file pages are
 * synced back to the file first (writeback before dropping the mapping). */
static void release_mapped_page(uint64_t pa, const struct vma *vma) {
    void *kva = (void *)PHYS_TO_VIRT(pa);
    if (pagecache_owns_pa(pa)) {
        if (vma && (vma->flags & VMA_MAP_SHARED)) {
            pagecache_sync_page(kva);
        }
        pagecache_put_page(kva);
    } else if (pa == mmu_zero_page_pa()) {
        /* shared zero page: static, never freed */
    } else {
        pfree(kva);
    }
}

/* Zap (clear) the PTEs in [addr, addr+len) and release the pages */
static void zap_range(struct proc *p, uint64_t addr, uint64_t len,
                      const struct vma *vma) {
    for (uint64_t va = addr; va < addr + len; va += PAGE_SIZE) {
        uint64_t pa = mmu_zap_user_page(p->pagetable, va);
        if (pa) {
            release_mapped_page(pa, vma);
        }
    }
    tlb_flush_all();
}

static bool vma_find_overlap(struct proc *p, uint64_t start, uint64_t len, uint64_t *end_out) {
    uint64_t end = start + len;
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        if (p->vmas[i].len == 0) {
            continue;
        }
        uint64_t vs = p->vmas[i].start;
        uint64_t ve = vs + p->vmas[i].len;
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
 * the tail VMA or NULL.  Grows the array up front so `v` stays valid. */
static struct vma *vma_split(struct proc *p, struct vma *v, uint64_t split_va) {
    uint64_t v_end = v->start + v->len;
    if (split_va <= v->start || split_va >= v_end) {
        return NULL;
    }
    if (vma_reserve(p, 1) < 0) {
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

    int slot = vma_find_free_slot(p);
    if (slot < 0) {
        return NULL;
    }
    struct vma *tail = &p->vmas[slot];
    tail->start    = split_va;
    tail->len      = tail_len;
    tail->prot     = prot;
    tail->flags    = vflags;
    tail->backing  = backing;
    tail->file     = file ? fs_inode_get(file) : NULL;
    tail->file_off = file_off_tail;
    tail->file_len = file_len_tail;
    v->len         = head_len;
    if (file) {
        v->file_len = file_len_head;
    }
    return tail;
}

/* Remove/shrink every VMA overlapping [start, start+len), releasing pages */
static void vma_remove_range(struct proc *p, uint64_t start, uint64_t len) {
    uint64_t end = start + len;
    /* Reserve one slot up front for a potential middle split so the array
     * cannot be reallocated while this function holds VMA pointers */
    vma_reserve(p, 1);
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        struct vma *v = &p->vmas[i];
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
        zap_range(p, zap_from, zap_to - zap_from, v);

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
            uint64_t flen     = 0;
            v->file_len = v->file_len > (left_off - vs) ? v->file_len - (left_off - vs) : 0;
            if (file) {
                flen = v->file_len > (end - vs) ? (end - vs) : v->file_len;
            }
            v->len = left_off - vs;
            int j = vma_find_free_slot(p);
            if (j < 0) {
                /* No slot for the right half; pages beyond `start` are already
                 * zapped, so the range is unmapped either way */
                continue;
            }
            p->vmas[j].start    = end;
            p->vmas[j].len      = tail_len;
            p->vmas[j].prot     = prot;
            p->vmas[j].flags    = vflags;
            p->vmas[j].backing  = backing;
            p->vmas[j].file     = file ? fs_inode_get(file) : NULL;
            p->vmas[j].file_off = foff;
            p->vmas[j].file_len = flen;
        }
    }
}

static int64_t vma_hole_scan(struct proc *p, uint64_t len) {
    uint64_t cand = USER_MMAP_BASE;
    while (cand + len >= cand && cand + len <= USER_MMAP_LIMIT) {
        uint64_t next_end = 0;
        if (!vma_find_overlap(p, cand, len, &next_end)) {
            return (int64_t)cand;
        }
        cand = ALIGN_UP(next_end, PAGE_SIZE);
    }
    return -ENOMEM;
}

int64_t vm_mmap(struct proc *p, uint64_t addr, uint64_t length, uint32_t prot,
                uint32_t flags, int fd, uint64_t offset) {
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
        if (fd < 0 || fd >= NOFILE || !p->ofile[fd] || p->ofile[fd]->type != FT_FILE ||
            !p->ofile[fd]->inode) {
            return -EBADF;
        }
        if ((offset & (PAGE_SIZE - 1UL)) != 0) {
            return -EINVAL;
        }
        uint32_t acc = p->ofile[fd]->flags & O_ACCMODE;
        if (acc == O_WRONLY && (prot & PROT_READ)) {
            return -EPERM;
        }
        if (acc == O_RDONLY && shared && (prot & PROT_WRITE)) {
            return -EACCES;
        }
        /* The VMA owns its own inode reference (released at munmap/exit) */
        file = fs_inode_get(p->ofile[fd]->inode);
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
        if (noreplace && vma_find_overlap(p, addr, len, NULL)) {
            if (file) {
                fs_inode_put(file);
            }
            return -EEXIST;
        }
        va = addr;
        vma_remove_range(p, va, len);
    } else {
        if (addr >= USER_MMAP_BASE &&
            addr + len >= addr && addr + len <= USER_MMAP_LIMIT &&
            !vma_find_overlap(p, addr, len, NULL)) {
            va = addr; /* hint honored when free, like Linux */
        } else {
            int64_t r = vma_hole_scan(p, len);
            if (r < 0) {
                if (file) {
                    fs_inode_put(file);
                }
                return r;
            }
            va = (uint64_t)r;
        }
    }

    int slot = vma_alloc_slot(p);
    if (slot < 0) {
        if (file) {
            fs_inode_put(file);
        }
        return -ENOMEM;
    }

    struct vma *v = &p->vmas[slot];
    v->start    = va;
    v->len      = len;
    v->prot     = prot;
    v->flags    = shared ? VMA_MAP_SHARED : VMA_MAP_PRIVATE;
    v->backing  = anon ? VMA_BACK_ZERO : VMA_BACK_FILE;
    v->file     = file; /* reference transferred */
    v->file_off = file_off;
    v->file_len = file_len;
    if (va == p->mmap_next) {
        p->mmap_next = va + len;
    }
    return (int64_t)va;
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
    vma_remove_range(p, addr, len);
    if (addr >= USER_MMAP_BASE && addr + len == p->mmap_next) {
        p->mmap_next = addr;
    }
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
    if (!vm_find_vma(p, addr) && !vm_find_vma(p, addr + len - 1)) {
        return -ENOMEM;
    }
    /* Drop the pages but KEEP the VMAs: anon re-faults as zeros, private file
     * pages re-fault from the page cache, shared pages are synced first. */
    uint64_t end = addr + len;
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        struct vma *v = &p->vmas[i];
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
        zap_range(p, zap_from, zap_to - zap_from, v);
    }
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
    bool found = false;
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        struct vma *v = &p->vmas[i];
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
        struct pc_key key = { v->file->mount, v->file->ino };
        pagecache_sync_range(key, first, last);
    }
    if (!found && !vm_find_vma(p, addr)) {
        return -ENOMEM;
    }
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

    /* Split boundary VMAs so covered ranges are exactly bounded */
    for (;;) {
        struct vma *v = NULL;
        for (uint32_t i = 0; i < p->vma_cap; i++) {
            struct vma *c = &p->vmas[i];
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
        if (!vma_split(p, v, split)) {
            return -ENOMEM;
        }
    }

    /* Verify full coverage (no unmapped holes) and update prot */
    uint64_t covered = 0;
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        struct vma *v = &p->vmas[i];
        if (v->len == 0 || v->start < addr || v->start + v->len > end) {
            continue;
        }
        covered += v->len;
        v->prot = prot;
    }
    if (covered != len) {
        /* Restore original prot on any split-but-uncovered VMAs is unnecessary:
         * a hole means mprotect fails and callers treat the range as unchanged
         * (Linux leaves already-split ranges with the new prot too). */
        return -ENOMEM;
    }

    /* Rewrite live PTEs in the range */
    for (uint64_t va = addr; va < end; va += PAGE_SIZE) {
        uint64_t pte = mmu_get_user_pte(p->pagetable, va);
        if (!(pte & 1UL)) {
            continue;
        }
        uint64_t pa = pte & MMU_PTE_ADDR_MASK;
        struct vma *v = vm_find_vma(p, va);
        if (!v) {
            continue;
        }
        mmu_set_pte(p->pagetable, va, pa, mprotect_pte_flags(v, prot, pa), false);
    }
    tlb_flush_all();
    return 0;
}

/* --- mremap --- */
#define MREMAP_MAYMOVE 1U
#define MREMAP_FIXED   2U

int64_t vm_mremap(struct proc *p, uint64_t old_addr, uint64_t old_len,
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
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        struct vma *c = &p->vmas[i];
        if (c->len > 0 && c->start <= old_addr && c->start + c->len >= old_end) {
            v = c;
            break;
        }
    }
    if (!v) {
        return -EFAULT;
    }

    /* Reserve slots up front (two splits + the moved clone) so VMA pointers
     * below stay valid even when the array grows */
    if (vma_reserve(p, 3) < 0) {
        return -ENOMEM;
    }

    /* Trim the containing VMA to exactly [old_addr, old_end) */
    if (v->start < old_addr) {
        v = vma_split(p, v, old_addr);
        if (!v) {
            return -ENOMEM;
        }
    }
    if (v->start + v->len > old_end) {
        if (!vma_split(p, v, old_end)) {
            return -ENOMEM;
        }
    }
    /* `v` now covers exactly [old_addr, old_end) */
    if (new_pg == old_pg) {
        return (int64_t)old_addr;
    }

    /* Shrink: zap the tail and trim */
    if (new_pg < old_pg) {
        zap_range(p, old_addr + new_pg, old_pg - new_pg, v);
        if (v->file) {
            uint64_t trim = old_pg - new_pg;
            v->file_len = v->file_len > trim ? v->file_len - trim : 0;
        }
        v->len -= old_pg - new_pg;
        if (v->len == 0 && v->file) {
            fs_inode_put(v->file);
            v->file = NULL;
        }
        return (int64_t)old_addr;
    }

    uint64_t delta = new_pg - old_pg;

    /* Grow in place: merge the following VMA when it is a continuation of the
     * same mapping (attributes identical; happens right after the split), or
     * when the following region is entirely free */
    struct vma *next = NULL;
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        struct vma *c = &p->vmas[i];
        if (c->len > 0 && c->start == old_end) {
            next = c;
            break;
        }
    }
    bool attrs_match = next && next->prot == v->prot && next->flags == v->flags &&
                       next->backing == v->backing && next->file == v->file;
    if (attrs_match && next->file &&
        next->file_off != v->file_off + old_pg) {
        attrs_match = false;
    }
    if (attrs_match && delta <= next->len) {
        uint64_t trim = delta;
        if (next->file) {
            next->file_off += trim;
            next->file_len = next->file_len > trim ? next->file_len - trim : 0;
        }
        next->start += trim;
        next->len -= trim;
        v->len += delta;
        return (int64_t)old_addr;
    }
    if (!next && old_end + delta <= USER_STACK_GUARD &&
        !vma_find_overlap(p, old_end, delta, NULL)) {
        v->len += delta;
        return (int64_t)old_addr;
    }

    if (!(flags & MREMAP_MAYMOVE)) {
        return -ENOMEM;
    }

    /* Move to a new region preserving contents page by page */
    uint64_t dest = 0;
    if (flags & MREMAP_FIXED) {
        if (vma_find_overlap(p, new_addr, new_pg, NULL) ||
            (new_addr <= old_end && new_addr + new_pg > old_addr)) {
            return -ENOMEM;
        }
        if (new_addr <= USER_SIGTRAMP_VA && new_addr + new_pg > USER_SIGTRAMP_VA) {
            return -EINVAL;
        }
        dest = new_addr;
    } else {
        int64_t r = vma_hole_scan(p, new_pg);
        if (r < 0) {
            return r;
        }
        dest = (uint64_t)r;
    }

    /* Copy currently-mapped pages; unmapped pages re-fault lazily in the
     * cloned VMA (same backing/prot). */
    for (uint64_t va = old_addr; va < old_end; va += PAGE_SIZE) {
        uint64_t pte = mmu_get_user_pte(p->pagetable, va);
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
            zap_range(p, dest, va - old_addr, NULL);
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
        if (mmu_set_pte(p->pagetable, dest + (va - old_addr), VIRT_TO_PHYS(np),
                        pflags, false) < 0) {
            pfree(np);
            zap_range(p, dest, va - old_addr, NULL);
            return -ENOMEM;
        }
    }
    tlb_flush_all();

    /* Detach the old (exact-sized) VMA and install the moved clone */
    int slot = vma_find_free_slot(p);
    if (slot < 0) {
        zap_range(p, dest, new_pg, NULL);
        return -ENOMEM;
    }
    struct vma *nv = &p->vmas[slot];
    if (nv == v) {
        zap_range(p, dest, new_pg, NULL);
        return -ENOMEM;
    }

    /* Release v's pages; its inode reference transfers to the clone */
    zap_range(p, v->start, v->len, v);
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
    if (dest == p->mmap_next) {
        p->mmap_next = dest + new_pg;
    }
    return (int64_t)dest;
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
    uint64_t n = len >> PAGE_SHIFT;
    uint64_t covered = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t va = addr + (i << PAGE_SHIFT);
        uint64_t pte = mmu_get_user_pte(p->pagetable, va);
        kvec[i] = (pte & 1UL) ? 1 : 0;
        struct vma *v = vm_find_vma(p, va);
        if (!v) {
            return -ENOMEM; /* hole: Linux returns EAGAIN/ENOMEM mid-vector */
        }
        covered += PAGE_SIZE;
    }
    if (covered != len) {
        return -ENOMEM;
    }
    return 0;
}

int64_t vm_brk_resize(struct proc *p, uint64_t old_pg, uint64_t new_pg) {
    /* Locate or create the heap VMA anchored at ALIGN_UP(brk_start) */
    uint64_t heap_start = ALIGN_UP(p->brk_start, PAGE_SIZE);
    struct vma *heap = NULL;
    if (new_pg > heap_start) {
        for (uint32_t i = 0; i < p->vma_cap; i++) {
            struct vma *v = &p->vmas[i];
            if (v->len > 0 && v->backing == VMA_BACK_ZERO && v->start == heap_start) {
                heap = v;
                break;
            }
        }
        if (!heap) {
            if (vma_find_overlap(p, heap_start, new_pg - heap_start, NULL)) {
                return -ENOMEM;
            }
            int slot = vma_alloc_slot(p);
            if (slot < 0) {
                return -ENOMEM;
            }
            heap = &p->vmas[slot];
            heap->start    = heap_start;
            heap->len      = 0;
            heap->prot     = PROT_READ | PROT_WRITE;
            heap->flags    = VMA_MAP_PRIVATE;
            heap->backing  = VMA_BACK_ZERO;
            heap->file     = NULL;
            heap->file_off = 0;
            heap->file_len = 0;
        }
        heap->len = new_pg - heap_start;
    }

    if (new_pg < old_pg) {
        /* Shrink: release pages, trim (or drop) the heap VMA */
        zap_range(p, new_pg, old_pg - new_pg, NULL);
        if (heap) {
            heap->len = new_pg > heap_start ? new_pg - heap_start : 0;
        }
    }
    return 0;
}

/* --- Fault handling --- */

static uint32_t vma_pte_flags(const struct vma *v, bool want_rw) {
    uint32_t flags = (v->prot & PROT_EXEC) ? MMU_USER_X : 0;
    flags |= want_rw ? MMU_USER_RW : MMU_USER_RO;
    return flags;
}

/* Map a page of a file-backed VMA at va. */
static int fault_in_file_page(struct proc *p, struct vma *v, uint64_t va, bool write) {
    uint32_t pgidx_in_vma = (uint32_t)((va - v->start) >> PAGE_SHIFT);
    uint64_t page_file_start = v->file_off + ((uint64_t)pgidx_in_vma << PAGE_SHIFT);
    int64_t data_avail = (int64_t)(v->file_off + v->file_len) - (int64_t)page_file_start;

    if (data_avail >= (int64_t)PAGE_SIZE) {
        /* Full page of file data: shared page-cache page */
        struct pc_key key = { v->file->mount, v->file->ino };
        uint32_t pgidx = (uint32_t)(page_file_start >> PAGE_SHIFT);
        void *pg = pagecache_get_page(key, pgidx, true);
        if (!pg) {
            return -ENOMEM;
        }
        if (v->flags & VMA_MAP_SHARED) {
            bool rw = (v->prot & PROT_WRITE) != 0;
            if (rw) {
                /* Map-time dirty marking: a writable shared mapping counts as
                 * a future write, which is safe (writeback is idempotent). */
                pagecache_mark_dirty(pg);
            }
            mmu_set_pte(p->pagetable, va, VIRT_TO_PHYS(pg),
                        vma_pte_flags(v, rw), false);
        } else {
            /* MAP_PRIVATE: always read-only + COW; writes copy to an anon page
             * and release this reference at that point (see break_cow). */
            mmu_set_pte(p->pagetable, va, VIRT_TO_PHYS(pg), vma_pte_flags(v, false),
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
            mmu_set_pte(p->pagetable, va, VIRT_TO_PHYS(pg),
                        vma_pte_flags(v, true), false);
        } else {
            mmu_set_pte(p->pagetable, va, mmu_zero_page_pa(), vma_pte_flags(v, false),
                        false);
        }
    } else {
        /* Page straddles the file-data boundary: private copy with the tail
         * zeroed so BSS semantics hold (the cache page may contain unrelated
         * file bytes in its tail).  Writes to this anon copy of a MAP_SHARED
         * mapping are not written back (documented limitation). */
        struct pc_key key = { v->file->mount, v->file->ino };
        uint32_t pgidx = (uint32_t)(page_file_start >> PAGE_SHIFT);
        void *cached = pagecache_get_page(key, pgidx, true);
        if (!cached) {
            return -ENOMEM;
        }
        void *pg = palloc();
        if (!pg) {
            pagecache_put_page(cached);
            return -ENOMEM;
        }
        memcpy(pg, cached, PAGE_SIZE);
        memset((uint8_t *)pg + data_avail, 0, (size_t)(PAGE_SIZE - (uint64_t)data_avail));
        pagecache_put_page(cached);
        mmu_set_pte(p->pagetable, va, VIRT_TO_PHYS(pg),
                    vma_pte_flags(v, (v->prot & PROT_WRITE) != 0), false);
    }
    tlb_flush_all();
    return 0;
}

/* Break COW on a present, writable-denied PTE. */
static int break_cow(struct proc *p, struct vma *v, uint64_t va, uint64_t pte) {
    uint64_t pa = pte & MMU_PTE_ADDR_MASK;
    void *old_va = (void *)PHYS_TO_VIRT(pa);

    if (pa == mmu_zero_page_pa()) {
        /* First write to a lazily-read anonymous page: contents are zeros */
        void *pg = palloc_zero();
        if (!pg) {
            return -ENOMEM;
        }
        mmu_set_pte(p->pagetable, va, VIRT_TO_PHYS(pg), vma_pte_flags(v, true), false);
        tlb_flush_all();
        return 0;
    }

    if (pagecache_owns_pa(pa)) {
        if (v->flags & VMA_MAP_SHARED) {
            /* Shared cache page: remap writable and mark dirty */
            pagecache_mark_dirty(old_va);
            mmu_set_pte(p->pagetable, va, pa, vma_pte_flags(v, true), false);
            tlb_flush_all();
            return 0;
        }
        /* MAP_PRIVATE file page: always copy, never mutate the cache page */
        void *pg = palloc();
        if (!pg) {
            return -ENOMEM;
        }
        memcpy(pg, old_va, PAGE_SIZE);
        mmu_set_pte(p->pagetable, va, VIRT_TO_PHYS(pg), vma_pte_flags(v, true), false);
        pagecache_put_page(old_va);
        tlb_flush_all();
        return 0;
    }

    /* Plain anonymous COW page shared after fork */
    if (page_ref_get(old_va) == 1) {
        /* Sole remaining reference: upgrade back to writable in place */
        mmu_set_pte(p->pagetable, va, pa, vma_pte_flags(v, true), false);
    } else {
        void *pg = palloc();
        if (!pg) {
            return -ENOMEM;
        }
        memcpy(pg, old_va, PAGE_SIZE);
        mmu_set_pte(p->pagetable, va, VIRT_TO_PHYS(pg), vma_pte_flags(v, true), false);
        pfree(old_va);
    }
    tlb_flush_all();
    return 0;
}

int vm_handle_fault(struct proc *p, uint64_t fault_va, bool write, bool instr) {
    if (!p || !p->pagetable) {
        return -1;
    }
    uint64_t va = ALIGN_DOWN(fault_va, PAGE_SIZE);
    if (va < USER_VA_MIN || va >= USER_VA_LIMIT) {
        return -1;
    }
    if (va == USER_SIGTRAMP_VA) {
        return -1; /* always mapped by exec; faulting here is fatal */
    }

    struct vma *v = vm_find_vma(p, va);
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

    uint64_t pte = mmu_get_user_pte(p->pagetable, va);
    if (pte & 1UL) { /* present */
        if (write) {
            return break_cow(p, v, va, pte);
        }
        return -1; /* read/execute permission fault on a present page */
    }

    if (v->backing == VMA_BACK_FILE) {
        return fault_in_file_page(p, v, va, write);
    }
    if (v->backing == VMA_BACK_ZERO) {
        if (write) {
            void *pg = palloc_zero();
            if (!pg) {
                return -ENOMEM;
            }
            mmu_set_pte(p->pagetable, va, VIRT_TO_PHYS(pg), vma_pte_flags(v, true), false);
        } else {
            /* Reads map the shared zero page; a later write COW-breaks it */
            mmu_set_pte(p->pagetable, va, mmu_zero_page_pa(), vma_pte_flags(v, false),
                        false);
        }
        tlb_flush_all();
        return 0;
    }
    return -1;
}

int vm_ensure_mapped(struct proc *p, uint64_t va, bool write) {
    uint64_t page = ALIGN_DOWN(va, PAGE_SIZE);
    if (page < USER_VA_MIN || page >= USER_VA_LIMIT) {
        return -1;
    }
    if (page == USER_SIGTRAMP_VA) {
        return 0;
    }
    if (mmu_get_user_pte(p->pagetable, page) & 1UL) {
        return 0;
    }
    return vm_handle_fault(p, page, write, false);
}

void vm_destroy_mm(struct proc *p) {
    if (!p || !p->pagetable) {
        return;
    }
    /* Release pages VMA by VMA first: shared file pages must sync their dirty
     * data before the final page-cache reference is dropped. */
    for (uint32_t i = 0; i < p->vma_cap; i++) {
        struct vma *v = &p->vmas[i];
        if (v->len > 0) {
            zap_range(p, v->start, v->len, v);
        }
        if (v->file) {
            /* Drop cache-only (clean) pages so MemFree returns to its
             * pre-exec value once the last user of the binary goes away */
            if (v->file->mount) {
                struct pc_key key = { v->file->mount, v->file->ino };
                pagecache_evict_clean(key);
            }
            fs_inode_put(v->file);
            v->file = NULL;
        }
        v->len = 0;
    }
    mmu_destroy_user_pt(p->pagetable); /* frees leftover tables + sigtramp ref */
    p->pagetable = NULL;
    if (p->vmas) {
        kfree(p->vmas);
        p->vmas = NULL;
    }
    p->vma_cap = 0;
}

int vm_copy_vmas(struct proc *child, struct proc *parent) {
    if (parent->vma_cap == 0 || !parent->vmas) {
        return 0;
    }
    if (vm_ensure_vmas(child, parent->vma_cap) < 0) {
        return -ENOMEM;
    }
    memcpy(child->vmas, parent->vmas, parent->vma_cap * sizeof(struct vma));
    child->vma_cap = parent->vma_cap;
    for (uint32_t i = 0; i < child->vma_cap; i++) {
        if (child->vmas[i].len > 0 && child->vmas[i].file) {
            child->vmas[i].file = fs_inode_get(child->vmas[i].file);
        }
    }
    return 0;
}

void vm_init(void) {
    /* Nothing yet: the shared zero page lives in mmu.c */
}
