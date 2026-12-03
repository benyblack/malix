#include "vm.h"
#include "arch.h"
#include "fs.h"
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

static bool vma_contains(const struct vma *v, uint64_t va) {
    return v->len > 0 && va >= v->start && va < v->start + v->len;
}

struct vma *vm_find_vma(struct proc *p, uint64_t va) {
    for (int i = 0; i < MAX_VMAS; i++) {
        if (vma_contains(&p->vmas[i], va)) {
            return &p->vmas[i];
        }
    }
    return NULL;
}

static int vma_alloc_slot(struct proc *p) {
    for (int i = 0; i < MAX_VMAS; i++) {
        if (p->vmas[i].len == 0) {
            return i;
        }
    }
    return -1;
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
    for (int i = 0; i < MAX_VMAS; i++) {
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

/* Remove/shrink every VMA overlapping [start, start+len), releasing pages */
static void vma_remove_range(struct proc *p, uint64_t start, uint64_t len) {
    uint64_t end = start + len;
    for (int i = 0; i < MAX_VMAS; i++) {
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
            v->file_len = v->file_len > (left_off - vs) ? v->file_len - (left_off - vs) : 0;
            v->len = left_off - vs;
            int j = vma_alloc_slot(p);
            if (j < 0) {
                /* No slot for the right half; pages beyond `start` are already
                 * zapped, so the range is unmapped either way */
                continue;
            }
            p->vmas[j].start    = end;
            p->vmas[j].len      = ve - end;
            p->vmas[j].prot     = v->prot;
            p->vmas[j].flags    = v->flags;
            p->vmas[j].backing  = v->backing;
            p->vmas[j].file     = v->file ? fs_inode_get(v->file) : NULL;
            p->vmas[j].file_off = v->file_off + (end - vs);
            p->vmas[j].file_len = v->file_len > (end - vs) ? v->file_len - (end - vs) : 0;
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

    bool anon = (flags & MAP_ANONYMOUS) != 0;
    bool shared;
    if (flags & MAP_SHARED) {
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
    if (addr != 0 && (flags & MAP_FIXED)) {
        if ((addr & (PAGE_SIZE - 1UL)) != 0 ||
            addr < USER_VA_MIN ||
            addr + len < addr ||
            addr + len > USER_STACK_GUARD) {
            return -EINVAL;
        }
        if (addr <= USER_SIGTRAMP_VA && addr + len > USER_SIGTRAMP_VA) {
            return -EINVAL;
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
    for (int i = 0; i < MAX_VMAS; i++) {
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
    for (int i = 0; i < MAX_VMAS; i++) {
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

int64_t vm_brk_resize(struct proc *p, uint64_t old_pg, uint64_t new_pg) {
    /* Locate or create the heap VMA anchored at ALIGN_UP(brk_start) */
    uint64_t heap_start = ALIGN_UP(p->brk_start, PAGE_SIZE);
    struct vma *heap = NULL;
    if (new_pg > heap_start) {
        for (int i = 0; i < MAX_VMAS; i++) {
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
    for (int i = 0; i < MAX_VMAS; i++) {
        struct vma *v = &p->vmas[i];
        if (v->len > 0) {
            zap_range(p, v->start, v->len, v);
        }
        if (v->file) {
            fs_inode_put(v->file);
            v->file = NULL;
        }
        v->len = 0;
    }
    mmu_destroy_user_pt(p->pagetable); /* frees leftover tables + sigtramp ref */
    p->pagetable = NULL;
    memset(p->vmas, 0, sizeof(p->vmas));
}

int vm_copy_vmas(struct proc *child, struct proc *parent) {
    memcpy(child->vmas, parent->vmas, sizeof(child->vmas));
    for (int i = 0; i < MAX_VMAS; i++) {
        if (child->vmas[i].len > 0 && child->vmas[i].file) {
            child->vmas[i].file = fs_inode_get(child->vmas[i].file);
        }
    }
    return 0;
}

void vm_init(void) {
    /* Nothing yet: the shared zero page lives in mmu.c */
}
