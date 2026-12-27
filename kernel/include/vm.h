#ifndef MALIX_VM_H
#define MALIX_VM_H

#include <malix/types.h>

#include "mmu.h"
#include "spinlock.h"

/* VMA slot capacity.  A threaded glibc program maps a stack per thread and
 * grows/shrinks malloc arenas with mprotect, so the table is kmalloc'd per
 * process and doubles on demand (adjacent equal mappings are merged, which
 * keeps arena churn bounded). */
#define VMAS_MAX  2048
#define VMAS_INIT 64

struct inode;

/* VMA backing kinds */
#define VMA_BACK_NONE 0U  /* unused slot */
#define VMA_BACK_ZERO 1U  /* anonymous, lazily zero-filled (brk/mmap-anon/stack) */
#define VMA_BACK_FILE 2U  /* file-backed via the unified page cache */

/* VMA attribute flags */
#define VMA_MAP_SHARED 0x01U  /* writes hit the shared page cache page */
#define VMA_MAP_PRIVATE 0x02U /* writes break COW into a private anon page */
#define VMA_STACK 0x04U       /* grows on demand; guard page below start */
#define VMA_HEAP  0x08U       /* the brk heap: never merged with neighbours */
#define VMA_TAIL_ZERO 0x10U    /* past the file data of the mapping, pages are
                               * zeros: the BSS of a loaded segment.  A mapping
                               * a program made gives SIGBUS there, when the
                               * file has no page there (Linux) */

/* What vm_handle_fault answers for a fault it left alone on purpose: the
 * address is in a mapping of a file, but on a page the file does not have,
 * it having been cut since the mapping was made.  The thread takes SIGBUS. */
#define VM_FAULT_SIGBUS 1

/* What vm_handle_fault_locked answers where it cannot go on under the lock of
 * the space: what it needs is the disk's to answer, and is asked for outside
 * the lock (struct fault_ask, vm.c), and the fault is taken again. */
#define VM_FAULT_ASK 2

/* A VM area.  Areas are owned by their process and are only touched from that
 * process's own thread (syscall or its page faults), so no extra lock beyond
 * the scheduler's proc_lock handoff is required. */
struct vma {
    uint64_t start;    /* page aligned; 0/len==0 marks an unused slot */
    uint64_t len;      /* bytes, page aligned */
    uint32_t prot;     /* PROT_* */
    uint32_t flags;    /* VMA_MAP_* | VMA_STACK */
    uint32_t backing;  /* VMA_BACK_* */
    uint64_t file_off; /* VMA_BACK_FILE: file offset of mapping start */
    uint64_t file_len; /* VMA_BACK_FILE: bytes of file data covered (may end
                        * mid-page; the tail reads as zeros, like ELF BSS) */
    struct inode *file; /* held reference for VMA_BACK_FILE */
};

/* Ranges of files a space has to write back once its lock is let go */
#define VM_SYNC_PENDING 8

/* Shared address space (CLONE_VM): pagetable + VMA table + heap/mmap cursors.
 * The VMA table is mutated only under `lock` (concurrent mmap/munmap from
 * sibling threads); faults read it under the same lock briefly. */
struct mm {
    uint64_t          *pagetable;
    struct vma        *vmas;       /* kmalloc'd array of vma_cap slots */
    uint32_t           vma_cap;
    uint64_t           brk_start;
    uint64_t           brk_end;
    uint64_t           mmap_next;
    struct inode      *exec_inode; /* held ref on the executable (lazy ELF) */
    int                refcnt;
    struct spinlock    lock;
    /* Table pages emptied by zaps, freed after the TLB flush (mmu.c) */
    void              *parked_tbl[MM_PARKED_TABLES];
    uint32_t           nparked;
    /* What a shared file mapping wrote, and the end of the mapping or msync
     * is to send back to the file: pages FIRST to LAST of the file INO of
     * MOUNT.  The disk is not waited for under the lock of the space, a
     * spinlock: noted under it, and written once it is let go
     * (vm_sync_pending, vm.c).  More at once than there is room for, and
     * every file is written. */
    struct vfs_mount *sync_mount[VM_SYNC_PENDING];
    uint32_t          sync_ino[VM_SYNC_PENDING];
    uint32_t          sync_first[VM_SYNC_PENDING];
    uint32_t          sync_last[VM_SYNC_PENDING];
    uint32_t          nsync;
    bool              sync_all;
};

struct proc;

void      vm_init(void);
/* Find the VMA covering va (or NULL).  The mm lock must be held when the
 * result is kept across operations that can mutate the table. */
struct vma *vm_find_vma(struct proc *p, uint64_t va);
/* Ensure mm->vmas can hold at least n slots (kmalloc'd, grows up to VMAS_MAX).
 * Returns 0 or -ENOMEM.  mm->lock must be held. */
int       vm_ensure_vmas(struct mm *m, uint32_t n);

/* Create an anonymous mapping (backing VMA_BACK_ZERO) or file mapping
 * (VMA_BACK_FILE, inode ref transferred in).  Handles MAP_FIXED + hole scan.
 * Returns VA or negative errno. */
int64_t   vm_mmap(struct proc *p, uint64_t addr, uint64_t length, uint32_t prot,
                  uint32_t flags, int fd, uint64_t offset);
int64_t   vm_munmap(struct proc *p, uint64_t addr, uint64_t length);
/* Drop (sync+release for shared file pages) all pages in range, keeping VMAs */
int64_t   vm_madvise_dontneed(struct proc *p, uint64_t addr, uint64_t length);
int64_t   vm_msync(struct proc *p, uint64_t addr, uint64_t length);
/* mprotect: split VMAs as needed, update prot, rewrite live PTEs */
int64_t   vm_mprotect(struct proc *p, uint64_t addr, uint64_t length, uint32_t prot);
/* mremap: grow in place, shrink, or move (MREMAP_MAYMOVE / MREMAP_FIXED) */
int64_t   vm_mremap(struct proc *p, uint64_t old_addr, uint64_t old_len,
                    uint64_t new_len, uint32_t flags, uint64_t new_addr);
/* mincore: fill kvec[i] (one byte per page) with 1=present / 0=not.
 * Returns 0 or -ENOMEM when the range has unmapped holes. */
int       vm_mincore(struct proc *p, uint64_t addr, uint64_t length,
                     uint8_t *kvec);

/* brk support: grow/shrink the anonymous heap VMA [brk_pg_start, new_pg) */
int64_t   vm_brk_resize(struct proc *p, uint64_t old_pg, uint64_t new_pg);

/* Page fault entry (EL0 data/instruction aborts + kernel copy_*_user).
 * Returns 0 when the fault was handled, -1 when the process must die. */
int       vm_handle_fault(struct proc *p, uint64_t fault_va, bool write, bool instr);
/* Make sure va is mapped for the current process (fault it in if inside a
 * VMA).  Used by copy_*_user so signals/argv can land on a lazy stack. */
int       vm_ensure_mapped(struct proc *p, uint64_t va, bool write);

/* Release one reference on a shared address space; the pages, page tables
 * and the VMA table are released when the last reference goes away. */
void      vm_mm_release(struct mm *m);
/* Take one reference on a shared address space */
void      vm_mm_ref(struct mm *m);
/* Allocate an empty address space (refcnt 1) or NULL */
struct mm *vm_mm_create(void);

/* Dup VMAs into a fresh mm (for fork); FILE vmas take their own inode refs.
 * CALLER HOLDS parent->lock.  Returns 0 or negative errno (child must be
 * torn down by caller). */
int       vm_copy_vmas(struct mm *child, struct mm *parent);

#endif /* MALIX_VM_H */
