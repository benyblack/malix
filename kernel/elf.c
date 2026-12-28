#include "elf.h"
#include "arch.h"
#include "fs.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "mmu.h"
#include "pagecache.h"
#include "proc.h"
#include "syscall.h"
#include "timer.h"
#include "vm.h"

#define ELF_MAGIC0      0x7FU
#define ELF_MAGIC1      'E'
#define ELF_MAGIC2      'L'
#define ELF_MAGIC3      'F'
#define ELFCLASS64      2U
#define ELFDATA2LSB     1U
/* What an executable of Malix's has in the byte of its ELF header for the
 * OS's ABI: nowhere else does a program say which system it is for.  A file
 * without it is a Linux program's */
#define ELFOSABI_MALIX   255U
#define ET_EXEC         2U
#define ET_DYN          3U
#define EM_AARCH64      183U
#define PT_LOAD         1U
#define PT_DYNAMIC      2U
#define PT_INTERP       3U

#define PF_X            1U
#define PF_W            2U
#define PF_R            4U

/* Linux ELF auxiliary vector types */
#define AT_NULL         0UL
#define AT_PHDR         3UL
#define AT_PHENT        4UL
#define AT_PHNUM        5UL
#define AT_PAGESZ       6UL
#define AT_BASE         7UL
#define AT_FLAGS        8UL
#define AT_ENTRY        9UL
#define AT_UID          11UL
#define AT_EUID         12UL
#define AT_GID          13UL
#define AT_EGID         14UL
#define AT_HWCAP        16UL
#define AT_CLKTCK       17UL
#define AT_SECURE       23UL
#define AT_RANDOM       25UL
#define AT_HWCAP2       26UL
#define AT_EXECFN       31UL
#define AT_MINSIGSTKSZ  51UL

struct elf64_ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct elf64_phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

/* Fixed load address of PT_INTERP interpreters (ld-linux).  64 KiB aligned,
 * below USER_MMAP_BASE, above the main executable + its brk growth window. */
#define INTERP_BASE     0x3F000000UL

/* execve argument limits (kernel-side argv/envp live on the heap) */
#define EXEC_MAX_ENTRIES 4096
#define EXEC_MAX_ENVS    128
#define EXEC_MAX_STRS    (64UL * 1024UL)
#define SHEBANG_DEPTH    4

/* Kernel default environment used when a Linux-ABI binary is exec'd through
 * the Malix exec syscall (which carries no envp). */
static const char *const default_env[] = {
    "PATH=/disk/bin:/disk/usr/bin:/bin",
    "LD_LIBRARY_PATH=/disk/lib/aarch64-linux-gnu:/disk/usr/lib/aarch64-linux-gnu",
    "HOME=/",
    "TERM=vt100",
};
#define DEFAULT_ENVC 4

static int write_to_pt(uint64_t *pt, uint64_t va, const void *src, size_t len) {
    const uint8_t *s = (const uint8_t *)src;
    size_t done = 0;
    while (done < len) {
        uint64_t pa = mmu_lookup_pa(pt, va + done);
        if (!pa) {
            return -EFAULT;
        }
        size_t chunk = PAGE_SIZE - ((va + done) & (PAGE_SIZE - 1UL));
        if (chunk > len - done) {
            chunk = len - done;
        }
        memcpy((void *)PHYS_TO_VIRT(pa), s + done, chunk);
        done += chunk;
    }
    return 0;
}

static const char *path_basename(const char *path) {
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' && p[1] != '\0') {
            base = p + 1;
        }
    }
    return base;
}

/* --- kernel-side argv/envp handling --- */

/* A heap-owned string vector built for one exec attempt */
struct exec_vec {
    char **v; /* v[0..c-1] strings, v[c] == NULL */
    int    c;
};

static void exec_vec_free(struct exec_vec *ev) {
    if (ev->v) {
        for (int i = 0; i < ev->c; i++) {
            if (ev->v[i]) {
                kfree(ev->v[i]);
            }
        }
        kfree(ev->v);
    }
    ev->v = NULL;
    ev->c = 0;
}

/* Copy a NUL-terminated user pointer array (execve argv/envp) to the heap.
 * Caps: EXEC_MAX_ENTRIES pointers and EXEC_MAX_STRS string bytes. */
static int exec_vec_from_user(struct proc *p, uint64_t arr_va, struct exec_vec *out) {
    memset(out, 0, sizeof(*out));
    if (arr_va == 0) {
        return 0;
    }
    size_t bytes = 0;
    int    count = 0;
    /* First pass: validate and count (strings must fit the caps) */
    for (;;) {
        if (count >= EXEC_MAX_ENTRIES) {
            return -E2BIG;
        }
        uint64_t ptr = 0;
        if (copy_from_user(p, &ptr, arr_va + (uint64_t)count * 8UL, sizeof(ptr)) < 0) {
            return -EFAULT;
        }
        if (ptr == 0) {
            break;
        }
        size_t len = 0;
        for (;;) {
            if (len + 1 > EXEC_MAX_STRS - bytes) {
                return -E2BIG;
            }
            char ch = 0;
            if (copy_from_user(p, &ch, ptr + len, 1) < 0) {
                return -EFAULT;
            }
            len++;
            if (ch == '\0') {
                break;
            }
        }
        bytes += len;
        count++;
    }
    char **v = (char **)kmalloc(((size_t)count + 1) * sizeof(char *));
    if (!v) {
        return -ENOMEM;
    }
    memset(v, 0, ((size_t)count + 1) * sizeof(char *));
    out->v = v;
    out->c = 0;
    for (int i = 0; i < count; i++) {
        uint64_t ptr = 0;
        if (copy_from_user(p, &ptr, arr_va + (uint64_t)i * 8UL, sizeof(ptr)) < 0) {
            exec_vec_free(out);
            return -EFAULT;
        }
        char *s = (char *)kmalloc(EXEC_MAX_STRS + 1);
        if (!s) {
            exec_vec_free(out);
            return -ENOMEM;
        }
        if (copy_str_from_user(p, s, ptr, EXEC_MAX_STRS + 1) < 0) {
            kfree(s);
            exec_vec_free(out);
            return -EFAULT;
        }
        v[i] = s;
        out->c = i + 1;
    }
    return 0;
}

/* Duplicate a kernel argv/envp (char *const []) into a heap vector */
static int exec_vec_from_kernel(char *const *arr, int count, struct exec_vec *out) {
    memset(out, 0, sizeof(*out));
    if (!arr || count <= 0) {
        return 0;
    }
    char **v = (char **)kmalloc(((size_t)count + 1) * sizeof(char *));
    if (!v) {
        return -ENOMEM;
    }
    memset(v, 0, ((size_t)count + 1) * sizeof(char *));
    out->v = v;
    for (int i = 0; i < count; i++) {
        size_t len = strlen(arr[i]) + 1;
        v[i] = (char *)kmalloc(len);
        if (!v[i]) {
            out->c = i;
            exec_vec_free(out);
            return -ENOMEM;
        }
        memcpy(v[i], arr[i], len);
        out->c = i + 1;
    }
    return 0;
}

/* Slots in the loader's VMA table: the executable's and the interpreter's
 * PT_LOADs (64 phdrs each at most) plus the stack.  The new mm starts with
 * this capacity and grows on demand (see VMAS_MAX). */
#define EXEC_VMAS_MAX 160

/* Release the file references held by a partially-built VMA table */
static void tmp_vmas_release(struct vma *vmas) {
    for (int i = 0; i < EXEC_VMAS_MAX; i++) {
        if (vmas[i].len > 0 && vmas[i].file) {
            fs_inode_put(vmas[i].file);
            vmas[i].file = NULL;
        }
        vmas[i].len = 0;
    }
    kfree(vmas);
}

static int read_ehdr(struct inode *in, struct elf64_ehdr *eh) {
    if (fs_read_inode(in, 0, eh, sizeof(*eh)) != (ssize_t)sizeof(*eh)) {
        return -ENOEXEC;
    }
    if (eh->e_ident[0] != ELF_MAGIC0 || eh->e_ident[1] != ELF_MAGIC1 ||
        eh->e_ident[2] != ELF_MAGIC2 || eh->e_ident[3] != ELF_MAGIC3 ||
        eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB ||
        (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) ||
        eh->e_machine != EM_AARCH64) {
        return -ENOEXEC;
    }
    if (eh->e_phnum == 0 || eh->e_phnum > 64 || eh->e_phentsize < sizeof(struct elf64_phdr)) {
        return -ENOEXEC;
    }
    return 0;
}

/* Append one PT_LOAD of `in` to the temp VMA table at `base + p_vaddr`.
 * Returns 0, -ENOEXEC on a malformed segment, or -ENOMEM when out of slots. */
static int add_load_vma(struct vma *tmp, int *count, struct inode *in,
                        const struct elf64_phdr *ph, uint64_t base) {
    uint64_t seg_va = ph->p_vaddr + base;
    if (seg_va < USER_VA_MIN ||
        seg_va + ph->p_memsz < seg_va ||
        seg_va + ph->p_memsz > USER_STACK_GUARD ||
        ph->p_filesz > ph->p_memsz) {
        return -ENOEXEC;
    }
    /* AArch64 Linux guarantees p_vaddr % PAGE_SIZE == p_offset % PAGE_SIZE */
    if ((ph->p_vaddr & (PAGE_SIZE - 1UL)) != (ph->p_offset & (PAGE_SIZE - 1UL))) {
        return -ENOEXEC;
    }
    if (*count + 1 > EXEC_VMAS_MAX) {
        return -ENOMEM;
    }
    uint64_t va_start = ALIGN_DOWN(seg_va, PAGE_SIZE);
    uint64_t va_end   = ALIGN_UP(seg_va + ph->p_memsz, PAGE_SIZE);
    uint32_t prot = PROT_READ;
    if (ph->p_flags & PF_W) {
        prot |= PROT_WRITE;
    }
    if (ph->p_flags & PF_X) {
        prot |= PROT_EXEC;
    }

    struct vma *vp = &tmp[(*count)++];
    vp->start    = va_start;
    vp->len      = va_end - va_start;
    vp->prot     = prot;
    vp->flags    = VMA_MAP_PRIVATE | VMA_TAIL_ZERO;
    vp->backing  = VMA_BACK_FILE;
    vp->file     = fs_inode_get(in);
    vp->file_off = ALIGN_DOWN(ph->p_offset, PAGE_SIZE);
    /* File bytes covered by this mapping, including the head bytes of the
     * first page if p_vaddr is unaligned (the tail beyond p_filesz reads
     * as zeros, giving BSS semantics) */
    vp->file_len = ph->p_filesz + (seg_va - va_start);
    return 0;
}

/* Load an ELF's PT_LOAD segments into the temp VMA table at `base`.
 * Used for the main executable and interpreters. */
static int load_segments(struct inode *in, const struct elf64_ehdr *eh, uint64_t base,
                         uint64_t *max_vaddr_out, uint64_t *phdr_va_out,
                         struct vma *tmp, int *count) {
    struct elf64_phdr *phdrs = (struct elf64_phdr *)kmalloc(
        (size_t)eh->e_phnum * sizeof(struct elf64_phdr));
    if (!phdrs) {
        return -ENOMEM;
    }
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        uint64_t off = eh->e_phoff + (uint64_t)i * eh->e_phentsize;
        if (fs_read_inode(in, (uint32_t)off, &phdrs[i], sizeof(phdrs[i])) !=
            (ssize_t)sizeof(phdrs[i])) {
            kfree(phdrs);
            return -ENOEXEC;
        }
    }

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = &phdrs[i];
        switch (ph->p_type) {
        case PT_LOAD:
            if (ph->p_memsz == 0) {
                break;
            }
            {
                int rc = add_load_vma(tmp, count, in, ph, base);
                if (rc < 0) {
                    kfree(phdrs);
                    return rc;
                }
                uint64_t seg_end = ph->p_vaddr + base + ph->p_memsz;
                if (seg_end > *max_vaddr_out) {
                    *max_vaddr_out = seg_end;
                }
                if (*phdr_va_out == 0 && ph->p_offset <= eh->e_phoff &&
                    eh->e_phoff < ph->p_offset + ph->p_filesz) {
                    *phdr_va_out = ph->p_vaddr + base + (eh->e_phoff - ph->p_offset);
                }
            }
            break;
        default:
            break;
        }
    }
    kfree(phdrs);
    return 0;
}

/* Parse a "#!/interp [arg]\n" shebang header (buf holds the file head). */
static int parse_shebang(const uint8_t *buf, size_t buflen, char *interp,
                         size_t interp_sz, char *arg, size_t arg_sz) {
    if (buflen < 2 || buf[0] != '#' || buf[1] != '!') {
        return -ENOEXEC;
    }
    size_t i = 2;
    while (i < buflen && (buf[i] == ' ' || buf[i] == '\t')) {
        i++;
    }
    size_t n = 0;
    while (i < buflen && buf[i] != ' ' && buf[i] != '\t' && buf[i] != '\n' &&
           buf[i] != '\r' && buf[i] != '\0') {
        if (n + 1 >= interp_sz) {
            return -ENOEXEC;
        }
        interp[n++] = (char)buf[i++];
    }
    interp[n] = '\0';
    if (n == 0) {
        return -ENOEXEC;
    }
    while (i < buflen && (buf[i] == ' ' || buf[i] == '\t')) {
        i++;
    }
    size_t a = 0;
    while (i < buflen && buf[i] != '\n' && buf[i] != '\r' && buf[i] != '\0') {
        if (a + 1 >= arg_sz) {
            return -ENOEXEC;
        }
        arg[a++] = (char)buf[i++];
    }
    arg[a] = '\0';
    return 0;
}

/* Finalize an exec: commit the new address space + trap frame.  `new_vmas`
 * (EXEC_VMAS_MAX-sized kmalloc'd table with all refs held) becomes the basis of a
 * FRESH mm (exec drops CLONE_VM sharing); the old mm is released here. */
static void elf_commit(struct proc *p, const char *path, uint64_t *new_pt,
                       struct vma *new_vmas, uint64_t entry_va, uint64_t init_x0,
                       uint64_t init_x1, uint64_t sp, uint64_t max_elf_vaddr,
                       bool linux_abi) {
    /* execve from a sub-thread: other threads die, this one adopts the
     * leader identity (Linux de_thread + leader-adoption semantics) */
    proc_exec_becomes_leader();

    struct mm *old_mm = p->mm;
    struct mm *new_mm = vm_mm_create();
    if (!new_mm) {
        kpanic("elf_commit: out of mm memory");
    }

    /* Sync dirty pages of shared file mappings before the old mm dies */
    if (old_mm && old_mm->vmas) {
        uint64_t daif = spin_lock_irqsave(&old_mm->lock);
        for (uint32_t i = 0; i < old_mm->vma_cap; i++) {
            struct vma *ov = &old_mm->vmas[i];
            if (ov->len > 0 && ov->file && ov->file->mount &&
                (ov->flags & VMA_MAP_SHARED)) {
                struct pc_key okey = { ov->file->mount, ov->file->ino };
                pagecache_sync_key(okey);
            }
        }
        spin_unlock_irqrestore(&old_mm->lock, daif);
    }

    new_mm->pagetable = new_pt;
    new_mm->vmas      = new_vmas;
    new_mm->vma_cap   = EXEC_VMAS_MAX;
    new_mm->refcnt    = 1;
    new_mm->brk_start = ALIGN_UP(max_elf_vaddr, PAGE_SIZE);
    new_mm->brk_end   = new_mm->brk_start;
    new_mm->mmap_next = USER_MMAP_BASE;
    p->abi = linux_abi ? ABI_LINUX : ABI_MALIX;
    p->clear_child_tid = 0;
    p->robust_head = 0;
    p->robust_len  = 0;
    p->sig_alt_sp   = 0;
    p->sig_alt_size = 0;
    p->sig_alt_flags = 0;
    p->sig_on_alt = false;
    p->sig_in_sigsuspend = false;
    p->sig_saved_blocked = 0;
    p->sig_blocked  = 0;
    p->sig_pending  = 0;
    if (p == p->leader) {
        p->sig_pending_grp = 0;
    }

    /* Close-on-exec fds close only once the new image is committed */
    proc_close_cloexec_fds(p);

    {
        /* Unshare first: if our sighand is still shared (thread-group
         * siblings not yet reaped), exec must reset dispositions on a
         * PRIVATE copy, never in place under a live sharer. */
        struct sighand *sh = p->sighand;
        struct sighand *nsh = sighand_create();
        if (!nsh) {
            kpanic("elf_commit: out of sighand memory");
        }
        uint64_t daif = spin_lock_irqsave(&sh->lock);
        memcpy(nsh->sig_handlers, sh->sig_handlers, sizeof(nsh->sig_handlers));
        memcpy(nsh->sig_act_flags, sh->sig_act_flags, sizeof(nsh->sig_act_flags));
        memcpy(nsh->sig_sa_mask, sh->sig_sa_mask, sizeof(nsh->sig_sa_mask));
        spin_unlock_irqrestore(&sh->lock, daif);
        p->sighand = nsh;
        sighand_release(sh); /* drops our ref; frees at zero */

        daif = spin_lock_irqsave(&p->sighand->lock);
        for (int s = 0; s < NSIG; s++) {
            if (p->sighand->sig_handlers[s] != (uint64_t)(uintptr_t)SIG_IGN) {
                p->sighand->sig_handlers[s] = (uint64_t)(uintptr_t)SIG_DFL;
            }
            p->sighand->sig_act_flags[s] = 0;
            p->sighand->sig_sa_mask[s]   = 0;
        }
        spin_unlock_irqrestore(&p->sighand->lock, daif);
    }

    p->mm = new_mm;
    if (p == proc_current()) {
        proc_sync_cpu_pt(p, new_pt);
    }

    /* Release the old address space: a shared (CLONE_VM) mm only loses our
     * reference — the vfork parent keeps using it.  Its PTE page references
     * are dropped first so the old image's cache pages fall back to
     * cache-only (evictable). */
    if (old_mm) {
        if (old_mm->refcnt > 1) {
            if (old_mm->vmas) {
                uint64_t daif = spin_lock_irqsave(&old_mm->lock);
                for (uint32_t i = 0; i < old_mm->vma_cap; i++) {
                    struct vma *ov = &old_mm->vmas[i];
                    if (ov->len > 0 && ov->file && ov->file->mount) {
                        struct pc_key okey = { ov->file->mount, ov->file->ino };
                        pagecache_evict_clean(okey);
                    }
                }
                spin_unlock_irqrestore(&old_mm->lock, daif);
            }
            vm_mm_release(old_mm);
        } else {
            struct vma *old_vmas = old_mm->vmas;
            uint32_t old_vcap = old_mm->vma_cap;
            if (old_vmas) {
                for (uint32_t i = 0; i < old_vcap; i++) {
                    struct vma *ov = &old_vmas[i];
                    if (ov->len > 0 && ov->file) {
                        /* The replaced image's pages must not stay cached
                         * forever: evict clean pages, then release the VMA
                         * inode reference */
                        if (ov->file->mount) {
                            struct pc_key okey = { ov->file->mount, ov->file->ino };
                            pagecache_evict_clean(okey);
                        }
                    }
                }
            }
            /* vm_mm_release syncs SHARED file pages + drops inode refs */
            vm_mm_release(old_mm);
        }
    }
    icache_flush_all();

    strncpy(p->name, path_basename(path), PROC_NAME_MAX - 1);
    p->name[PROC_NAME_MAX - 1] = '\0';
    strncpy(p->exec_path, path, PATH_MAX - 1);
    p->exec_path[PATH_MAX - 1] = '\0';

    memset(&p->fp, 0, sizeof(p->fp));
    if (p == proc_current()) {
        fp_restore(&p->fp);
    }

    memset(p->tf, 0, sizeof(*p->tf));
    p->tf->x[0]     = init_x0;
    p->tf->x[1]     = init_x1;
    p->tf->sp_el0   = sp;
    p->tf->elr_el1  = entry_va;
    p->tf->spsr_el1 = 0;

    /* vfork protocol: the blocked parent resumes once the new image runs
     * (it sleeps on vfork_child, so that is the channel to wake) */
    if (p->vfork_parent) {
        vfork_wake_parent(p);
    }
}

/* The ELF that path resolved to becomes the program of p, with argv and
 * envp on its stack.  in is the resolved inode, released here; the strings
 * of argv are the caller's to keep until this returns. */
static int exec_elf(struct proc *p, struct inode *in, struct elf64_ehdr eh,
                    const char *path, char *const argv[], int argc,
                    char *const envp[], int envc) {
    struct vma *tmp = (struct vma *)kmalloc(EXEC_VMAS_MAX * sizeof(struct vma));
    if (!tmp) {
        fs_inode_put(in);
        return -ENOMEM;
    }
    memset(tmp, 0, EXEC_VMAS_MAX * sizeof(struct vma));
    int tmp_count = 0;

    uint64_t max_elf_vaddr = USER_VA_MIN;
    uint64_t phdr_va       = 0;
    /* A program of Malix's says so in its header; anything else speaks
     * Linux: glibc's binaries, Debian's, and one gcc builds for Linux on
     * Malix itself.  It was guessed from the segments before, by the notes
     * and the TLS a glibc binary has, and such a freestanding one, with
     * neither, ran as one of Malix's own */
    bool     is_linux_abi  = (eh.e_ident[7] != ELFOSABI_MALIX);
    uint64_t load_bias     = (eh.e_type == ET_DYN) ? 0x00400000UL : 0UL;
    uint64_t entry_va      = eh.e_entry + load_bias;

    int lrc = load_segments(in, &eh, load_bias, &max_elf_vaddr, &phdr_va,
                            tmp, &tmp_count);
    if (lrc < 0) {
        tmp_vmas_release(tmp);
        fs_inode_put(in);
        return lrc;
    }
    if (tmp_count == 0) {
        tmp_vmas_release(tmp);
        fs_inode_put(in);
        return -ENOEXEC;
    }
    if (entry_va < USER_VA_MIN || entry_va >= USER_VA_LIMIT) {
        tmp_vmas_release(tmp);
        fs_inode_put(in);
        return -ENOEXEC;
    }

    /* --- PT_INTERP: load the dynamic loader as ET_DYN at INTERP_BASE --- */
    char interp_path[PATH_MAX];
    bool have_interp = false;
    {
        struct elf64_phdr ph;
        for (uint16_t i = 0; i < eh.e_phnum; i++) {
            uint64_t off = eh.e_phoff + (uint64_t)i * eh.e_phentsize;
            if (fs_read_inode(in, (uint32_t)off, &ph, sizeof(ph)) !=
                (ssize_t)sizeof(ph)) {
                break;
            }
            if (ph.p_type == PT_INTERP) {
                uint32_t plen = ph.p_filesz < sizeof(interp_path)
                                    ? ph.p_filesz
                                    : (uint32_t)sizeof(interp_path) - 1U;
                if (plen == 0 || plen > 256) {
                    break;
                }
                if (fs_read_inode(in, (uint32_t)ph.p_offset, interp_path, plen) !=
                    (ssize_t)plen) {
                    break;
                }
                interp_path[plen] = '\0';
                if (strlen(interp_path) < 255) {
                    have_interp = true;
                }
                break;
            }
        }
    }

    uint64_t interp_entry  = 0;
    uint64_t at_base       = 0;
    if (have_interp) {
        struct inode *iin = fs_resolve(proc_get_cwd(p), interp_path);
        if (!iin || iin->type != FT_FILE) {
            if (iin) {
                fs_inode_put(iin);
            }
            kprintf("[elf] interp %s not found\n", interp_path);
            tmp_vmas_release(tmp);
            fs_inode_put(in);
            return -ENOENT;
        }
        struct elf64_ehdr ieh;
        if (read_ehdr(iin, &ieh) < 0 || ieh.e_type != ET_DYN) {
            kprintf("[elf] interp %s: not a dynamic ELF\n", interp_path);
            fs_inode_put(iin);
            tmp_vmas_release(tmp);
            fs_inode_put(in);
            return -ENOEXEC;
        }
        uint64_t i_max = INTERP_BASE;
        uint64_t i_phdr = 0;
        lrc = load_segments(iin, &ieh, INTERP_BASE, &i_max, &i_phdr,
                            tmp, &tmp_count);
        if (lrc < 0) {
            fs_inode_put(iin);
            tmp_vmas_release(tmp);
            fs_inode_put(in);
            return lrc;
        }
        if (i_max > USER_MMAP_BASE) {
            kprintf("[elf] interp too large: end %lx\n", i_max);
            fs_inode_put(iin);
            tmp_vmas_release(tmp);
            fs_inode_put(in);
            return -ENOEXEC;
        }
        interp_entry = INTERP_BASE + ieh.e_entry;
        at_base      = INTERP_BASE;
        /* The interpreter's VMAs hold their own inode refs; drop ours */
        fs_inode_put(iin);
        entry_va = interp_entry;
    }

    /* --- Stack: whole 8 MiB region lazily; guard page below is unmapped --- */
    if (tmp_count + 1 > EXEC_VMAS_MAX) {
        tmp_vmas_release(tmp);
        fs_inode_put(in);
        return -ENOEXEC;
    }
    struct vma *sv = &tmp[tmp_count++];
    sv->start    = USER_STACK_BASE;
    sv->len      = USER_STACK_TOP - USER_STACK_BASE;
    sv->prot     = PROT_READ | PROT_WRITE;
    sv->flags    = VMA_MAP_PRIVATE | VMA_STACK;
    sv->backing  = VMA_BACK_ZERO;
    sv->file     = NULL;
    sv->file_off = 0;
    sv->file_len = 0;

    uint64_t *new_pt = mmu_create_user_pt();
    if (!new_pt) {
        tmp_vmas_release(tmp);
        fs_inode_put(in);
        return -ENOMEM;
    }

    /* Map shared RO+X signal return trampoline page (ref released when the
     * page tables are destroyed) */
    void *tramp = mmu_sigtramp_page();
    if (mmu_map_user_page(new_pt, USER_SIGTRAMP_VA, VIRT_TO_PHYS(tramp),
                          MMU_USER_RO | MMU_USER_X) < 0) {
        mmu_destroy_user_pt(new_pt);
        tmp_vmas_release(tmp);
        fs_inode_put(in);
        return -ENOMEM;
    }
    page_ref_inc(tramp);

    if (argc > EXEC_MAX_ARGC) {
        argc = EXEC_MAX_ARGC;
    }

    /* Environment for the initial stack: caller-provided or kernel defaults */
    struct exec_vec envvec;
    bool env_from_kernel = false;
    if (envp != NULL) {
        if (envc > EXEC_MAX_ENVS) {
            mmu_destroy_user_pt(new_pt);
            tmp_vmas_release(tmp);
            fs_inode_put(in);
            return -E2BIG;
        }
        if (exec_vec_from_kernel(envp, envc, &envvec) < 0) {
            mmu_destroy_user_pt(new_pt);
            tmp_vmas_release(tmp);
            fs_inode_put(in);
            return -ENOMEM;
        }
    } else {
        env_from_kernel = true;
        memset(&envvec, 0, sizeof(envvec));
    }
    int env_count = env_from_kernel ? DEFAULT_ENVC : envvec.c;

    /* Materialize enough eager stack pages for argv/envp/auxv */
    size_t strings_bytes = 0;
    if (is_linux_abi) {
        for (int i = 0; i < argc; i++) {
            strings_bytes += strlen(argv[i]) + 1;
        }
        if (env_from_kernel) {
            for (int i = 0; i < DEFAULT_ENVC; i++) {
                strings_bytes += strlen(default_env[i]) + 1;
            }
        } else {
            for (int i = 0; i < envvec.c; i++) {
                strings_bytes += strlen(envvec.v[i]) + 1;
            }
        }
    }
    size_t ptrs_bytes  = (size_t)(argc + 1 + env_count + 1) * 8UL;
    size_t auxv_bytes  = 21UL * 2UL * 8UL; /* max auxv pairs incl AT_NULL */
    size_t stack_bytes = strings_bytes + ptrs_bytes + auxv_bytes + 16UL + 64UL;
    size_t eager_pages = (stack_bytes + PAGE_SIZE - 1UL) / PAGE_SIZE + 1UL;
    if (eager_pages < 2) {
        eager_pages = 2;
    }
    if (eager_pages > 64) {
        eager_pages = 64;
    }

    for (size_t i = 0; i < eager_pages; i++) {
        uint64_t va = USER_STACK_TOP - (i + 1UL) * PAGE_SIZE;
        void *pg = palloc_zero();
        if (!pg) {
            exec_vec_free(&envvec); /* nothing to free when the kernel's own */
            mmu_destroy_user_pt(new_pt);
            tmp_vmas_release(tmp);
            fs_inode_put(in);
            return -ENOMEM;
        }
        if (mmu_map_user_page(new_pt, va, VIRT_TO_PHYS(pg), MMU_USER_RW) < 0) {
            pfree(pg);
            exec_vec_free(&envvec);
            mmu_destroy_user_pt(new_pt);
            tmp_vmas_release(tmp);
            fs_inode_put(in);
            return -ENOMEM;
        }
    }

    uint64_t sp = USER_STACK_TOP;
    /* The argument pointers go on the heap: this is the deepest chain of
     * calls a thread makes in the kernel, and a kernel stack is 32 KiB */
    uint64_t *argv_vas = (uint64_t *)kmalloc((EXEC_MAX_ARGC + 1) * sizeof(uint64_t));
    if (!argv_vas) {
        mmu_destroy_user_pt(new_pt);
        tmp_vmas_release(tmp);
        fs_inode_put(in);
        return -ENOMEM;
    }
    uint64_t envp_vas[EXEC_MAX_ENVS + 1];

    uint64_t init_x0 = 0;
    uint64_t init_x1 = 0;
    int      rc      = 0;

    if (is_linux_abi) {
        /* Standard Linux AArch64 initial stack:
         * [sp] = argc, argv[], NULL, envp[], NULL, auxv[], AT_NULL */
        uint8_t rand16[16];
        rand_bytes(rand16, sizeof(rand16));
        sp -= 16;
        uint64_t rand_va = sp;
        write_to_pt(new_pt, rand_va, rand16, 16);

        if (env_from_kernel) {
            for (int i = DEFAULT_ENVC - 1; i >= 0; i--) {
                size_t len = strlen(default_env[i]) + 1;
                sp -= len;
                write_to_pt(new_pt, sp, default_env[i], len);
                envp_vas[i] = sp;
            }
            envp_vas[DEFAULT_ENVC] = 0;
        } else {
            for (int i = envvec.c - 1; i >= 0; i--) {
                size_t len = strlen(envvec.v[i]) + 1;
                sp -= len;
                write_to_pt(new_pt, sp, envvec.v[i], len);
                envp_vas[i] = sp;
            }
            envp_vas[envvec.c] = 0;
        }

        for (int i = argc - 1; i >= 0; i--) {
            size_t len = strlen(argv[i]) + 1;
            sp -= len;
            if (sp < USER_STACK_TOP - eager_pages * PAGE_SIZE) {
                rc = -E2BIG;
                goto fail_stack;
            }
            write_to_pt(new_pt, sp, argv[i], len);
            argv_vas[i] = sp;
        }
        argv_vas[argc] = 0;

        uint64_t auxv[] = {
            AT_PHDR,   phdr_va,
            AT_PHENT,  eh.e_phentsize,
            AT_PHNUM,  eh.e_phnum,
            AT_PAGESZ, PAGE_SIZE,
            AT_BASE,   at_base,
            AT_FLAGS,  0,
            AT_ENTRY,  eh.e_entry + load_bias,
            AT_UID,    0,
            AT_EUID,   0,
            AT_GID,    0,
            AT_EGID,   0,
            AT_HWCAP,  0x3UL, /* FP | ASIMD (glibc IFUNCs pick safe variants) */
            AT_CLKTCK, 100UL,
            AT_SECURE, 0,
            AT_RANDOM, rand_va,
            AT_HWCAP2, 0,
            AT_EXECFN, argc > 0 ? argv_vas[0] : 0,
            AT_MINSIGSTKSZ, 6144UL,
            AT_NULL,   0,
        };
        size_t aux_words = sizeof(auxv) / sizeof(uint64_t);
        size_t total_words = 1UL + (size_t)(argc + 1) + (size_t)(env_count + 1) + aux_words;

        sp = ALIGN_DOWN(sp, 16);
        sp -= total_words * sizeof(uint64_t);
        sp = ALIGN_DOWN(sp, 16);

        uint64_t cur = sp;
        uint64_t u_argc = (uint64_t)argc;
        write_to_pt(new_pt, cur, &u_argc, 8);
        cur += 8;
        write_to_pt(new_pt, cur, argv_vas, (size_t)(argc + 1) * 8UL);
        cur += (size_t)(argc + 1) * 8UL;
        write_to_pt(new_pt, cur, envp_vas, (size_t)(env_count + 1) * 8UL);
        cur += (size_t)(env_count + 1) * 8UL;
        write_to_pt(new_pt, cur, auxv, sizeof(auxv));

        /* Linux AArch64 _start expects x0 = 0 (rtld_fini = NULL) */
        init_x0 = 0;
        init_x1 = 0;
    } else {
        for (int i = argc - 1; i >= 0; i--) {
            size_t len = strlen(argv[i]) + 1;
            sp -= len;
            if (sp < USER_STACK_TOP - eager_pages * PAGE_SIZE) {
                rc = -E2BIG;
                goto fail_stack;
            }
            write_to_pt(new_pt, sp, argv[i], len);
            argv_vas[i] = sp;
        }
        argv_vas[argc] = 0;

        sp = ALIGN_DOWN(sp, 16);
        size_t ptrs_size = (size_t)(argc + 1) * sizeof(uint64_t);
        sp -= ALIGN_UP(ptrs_size, 16);
        uint64_t argv_va = sp;
        write_to_pt(new_pt, argv_va, argv_vas, ptrs_size);

        init_x0 = (uint64_t)argc;
        init_x1 = argv_va;
    }

    /* The copy of an environment the caller gave is let go of here; where the
     * kernel's own was put on the stack there is none to let go of.  It was
     * let go of the other way round, and each execve of a program of
     * Linux's ABI kept its environment: a build of GNU make's on Malix cost
     * eight to twelve pages of the kernel's memory, every time */
    exec_vec_free(&envvec);
    /* tmp table (refs held) + inode ref transfer into the process */
    /* who the program runs as is what its bits say, of the file it is, taken
     * before the inode is the process's own */
    uint32_t run_mode = in->mode, run_uid = in->uid, run_gid = in->gid;
    elf_commit(p, path, new_pt, tmp, entry_va, init_x0, init_x1, sp,
               max_elf_vaddr, is_linux_abi);
    proc_exec_identity(p, run_mode, run_uid, run_gid);
    p->mm->exec_inode = in; /* resolve() reference transfers to the process */
    kfree(argv_vas);
    return 0;

fail_stack:
    exec_vec_free(&envvec);
    kfree(argv_vas);
    mmu_destroy_user_pt(new_pt);
    tmp_vmas_release(tmp);
    fs_inode_put(in);
    return rc;
}

/* exec path.  A file that is no ELF but starts with "#!/interp [arg]" is run
 * by its interpreter: the interpreter is exec'd in its place, with the
 * script's path prepended to its arguments.  That is done in a loop and not
 * by calling this function again for the interpreter: a chain of scripts
 * costs one frame, where a recursive one would cost each script's frames on
 * a kernel stack that an exec fills more than halfway. */
static int do_elf_exec(struct proc *p, const char *path, char *const argv[],
                       int argc, char *const envp[], int envc) {
    /* Each interpreter's argv points into the strings of the one before, so
     * all of them stay until the program has been loaded */
    struct exec_vec interps[SHEBANG_DEPTH];
    char **args[SHEBANG_DEPTH];
    int depth = 0;
    int rc;

    for (;;) {
        struct inode *in = fs_resolve(proc_get_cwd(p), path);
        if (!in) {
            rc = -ENOENT;
            break;
        }
        if (in->type != FT_FILE) {
            fs_inode_put(in);
            rc = -ENOEXEC;
            break;
        }
        rc = fs_may_access(in, MAY_EXEC);
        if (rc) {
            fs_inode_put(in);
            break;
        }
        struct elf64_ehdr eh;
        if (read_ehdr(in, &eh) == 0) {
            rc = exec_elf(p, in, eh, path, argv, argc, envp, envc);
            break;
        }

        uint8_t head[256];
        ssize_t n = fs_read_inode(in, 0, head, sizeof(head));
        char interp[PATH_MAX];
        char sarg[64];
        bool script = n >= 2 && parse_shebang(head, (size_t)n, interp, sizeof(interp),
                                              sarg, sizeof(sarg)) == 0;
        fs_inode_put(in);
        if (!script) {
            rc = -ENOEXEC;
            break;
        }
        if (depth == SHEBANG_DEPTH) {
            rc = -ELOOP;
            break;
        }

        /* [interp, (arg), scriptpath, argv[1..]] */
        char *both[2] = { interp, sarg };
        int nargc = sarg[0] != '\0' ? 2 : 1;
        rc = exec_vec_from_kernel(both, nargc, &interps[depth]);
        if (rc < 0) {
            exec_vec_free(&interps[depth]);
            break;
        }
        int total = nargc + 1 + (argc > 0 ? argc - 1 : 0);
        char **fv = (char **)kmalloc(((size_t)total + 1) * sizeof(char *));
        if (!fv) {
            exec_vec_free(&interps[depth]);
            rc = -ENOMEM;
            break;
        }
        int k = 0;
        for (int i = 0; i < nargc; i++) {
            fv[k++] = interps[depth].v[i];
        }
        fv[k++] = (char *)path;
        for (int i = 1; i < argc && k < EXEC_MAX_ARGC; i++) {
            fv[k++] = argv[i];
        }
        args[depth] = fv;
        path = interps[depth].v[0];
        argv = fv;
        argc = k;
        depth++;
    }

    for (int i = 0; i < depth; i++) {
        kfree(args[i]);
        exec_vec_free(&interps[i]);
    }
    return rc;
}

int elf_exec(struct proc *p, const char *path, char *const argv[], int argc,
             char *const envp[], int envc) {
    return do_elf_exec(p, path, argv, argc, envp, envc);
}

/* Linux execve(path, argv, envp): copy the user-provided vectors onto the
 * heap, then load.  Returns 0 on success (the caller never returns to the
 * faulting syscall frame) or a negative errno. */
int elf_execve_user(struct proc *p, uint64_t path_va, uint64_t argv_va,
                    uint64_t envp_va) {
    char path[PATH_MAX];
    if (copy_str_from_user(p, path, path_va, sizeof(path)) < 0) {
        return -EFAULT;
    }

    struct exec_vec av, ev;
    int rc = exec_vec_from_user(p, argv_va, &av);
    if (rc < 0) {
        return rc;
    }
    rc = exec_vec_from_user(p, envp_va, &ev);
    if (rc < 0) {
        exec_vec_free(&av);
        return rc;
    }

    /* Empty argv behaves like argv[0] = path (init_x0/x1 stay sane for both
     * ABIs); the initial-stack pointer arrays are bounded by EXEC_MAX_* */
    char *fallback[1] = { path };
    char **argv = av.v;
    int argc = av.c;
    if (argc == 0) {
        argv = fallback;
        argc = 1;
    }
    if (argc > EXEC_MAX_ARGC || ev.c > EXEC_MAX_ENVS) {
        exec_vec_free(&av);
        exec_vec_free(&ev);
        return -E2BIG;
    }

    rc = elf_exec(p, path, argv, argc, ev.v, ev.c);
    exec_vec_free(&av);
    exec_vec_free(&ev);
    return rc;
}
