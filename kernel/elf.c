#include "elf.h"
#include "arch.h"
#include "fs.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "mmu.h"
#include "pagecache.h"
#include "vm.h"

#define ELF_MAGIC0      0x7FU
#define ELF_MAGIC1      'E'
#define ELF_MAGIC2      'L'
#define ELF_MAGIC3      'F'
#define ELFCLASS64      2U
#define ELFDATA2LSB     1U
#define ELFOSABI_LINUX  3U
#define ET_EXEC         2U
#define ET_DYN          3U
#define EM_AARCH64      183U
#define PT_LOAD         1U
#define PT_NOTE         4U
#define PT_TLS          7U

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
#define AT_EXECFN       31UL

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

/* Stack pages holding argv/envp/auxv are materialized eagerly; the rest of
 * the stack grows on demand via the VMA below. */
#define EXEC_STACK_EAGER_PAGES 2UL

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

/* Release the file references held by a partially-built VMA table */
static void tmp_vmas_release(struct vma *vmas) {
    for (int i = 0; i < MAX_VMAS; i++) {
        if (vmas[i].len > 0 && vmas[i].file) {
            fs_inode_put(vmas[i].file);
            vmas[i].file = NULL;
        }
        vmas[i].len = 0;
    }
}

int elf_exec(struct proc *p, const char *path, char *const argv[], int argc) {
    struct inode *in = fs_resolve(p->cwd, path);
    if (!in) {
        return -ENOENT;
    }
    if (in->type != FT_FILE) {
        fs_inode_put(in);
        return -ENOENT;
    }

    struct elf64_ehdr eh;
    if (fs_read_inode(in, 0, &eh, sizeof(eh)) != (ssize_t)sizeof(eh)) {
        fs_inode_put(in);
        return -ENOEXEC;
    }
    if (eh.e_ident[0] != ELF_MAGIC0 || eh.e_ident[1] != ELF_MAGIC1 ||
        eh.e_ident[2] != ELF_MAGIC2 || eh.e_ident[3] != ELF_MAGIC3 ||
        eh.e_ident[4] != ELFCLASS64 || eh.e_ident[5] != ELFDATA2LSB ||
        (eh.e_type != ET_EXEC && eh.e_type != ET_DYN) ||
        eh.e_machine != EM_AARCH64) {
        fs_inode_put(in);
        return -ENOEXEC;
    }
    if (eh.e_phnum == 0 || eh.e_phnum > 32) {
        fs_inode_put(in);
        return -ENOEXEC;
    }

    uint64_t load_bias = (eh.e_type == ET_DYN) ? 0x00400000UL : 0UL;
    uint64_t entry_va  = eh.e_entry + load_bias;
    if (entry_va < USER_VA_MIN || entry_va >= USER_VA_LIMIT) {
        fs_inode_put(in);
        return -ENOEXEC;
    }

    uint64_t *new_pt = mmu_create_user_pt();
    if (!new_pt) {
        fs_inode_put(in);
        return -ENOMEM;
    }

    /* Segments become lazily-populated FILE VMAs backed by the executable
     * inode; pages materialize from the page cache on first fault, so text
     * pages of the same binary are shared between processes. */
    struct vma tmp_vmas[MAX_VMAS];
    memset(tmp_vmas, 0, sizeof(tmp_vmas));
    int tmp_count = 0;

    uint64_t max_elf_vaddr = USER_VA_MIN;
    uint64_t phdr_va       = 0;
    bool     is_linux_abi  = (eh.e_ident[7] == ELFOSABI_LINUX);

    for (uint16_t i = 0; i < eh.e_phnum; i++) {
        struct elf64_phdr ph;
        uint32_t phoff = (uint32_t)(eh.e_phoff + (uint64_t)i * eh.e_phentsize);
        if (fs_read_inode(in, phoff, &ph, sizeof(ph)) != (ssize_t)sizeof(ph)) {
            fs_inode_put(in);
            tmp_vmas_release(tmp_vmas);
            mmu_destroy_user_pt(new_pt);
            return -ENOEXEC;
        }
        if (ph.p_type == PT_NOTE || ph.p_type == PT_TLS) {
            is_linux_abi = true;
            continue;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) {
            continue;
        }

        uint64_t seg_va = ph.p_vaddr + load_bias;
        if (seg_va < USER_VA_MIN ||
            seg_va + ph.p_memsz < seg_va ||
            seg_va + ph.p_memsz > USER_STACK_GUARD ||
            ph.p_filesz > ph.p_memsz) {
            fs_inode_put(in);
            tmp_vmas_release(tmp_vmas);
            mmu_destroy_user_pt(new_pt);
            return -ENOEXEC;
        }
        /* AArch64 Linux guarantees p_vaddr % PAGE_SIZE == p_offset % PAGE_SIZE */
        if ((ph.p_vaddr & (PAGE_SIZE - 1UL)) != (ph.p_offset & (PAGE_SIZE - 1UL))) {
            fs_inode_put(in);
            tmp_vmas_release(tmp_vmas);
            mmu_destroy_user_pt(new_pt);
            return -ENOEXEC;
        }
        if (ph.p_offset <= eh.e_phoff &&
            eh.e_phoff < ph.p_offset + ph.p_filesz &&
            phdr_va == 0) {
            phdr_va = seg_va + (eh.e_phoff - ph.p_offset);
        }
        if (seg_va + ph.p_memsz > max_elf_vaddr) {
            max_elf_vaddr = seg_va + ph.p_memsz;
        }

        if (tmp_count + 1 > MAX_VMAS) {
            fs_inode_put(in);
            tmp_vmas_release(tmp_vmas);
            mmu_destroy_user_pt(new_pt);
            return -ENOEXEC;
        }

        uint64_t va_start = ALIGN_DOWN(seg_va, PAGE_SIZE);
        uint64_t va_end   = ALIGN_UP(seg_va + ph.p_memsz, PAGE_SIZE);
        uint32_t prot = PROT_READ;
        if (ph.p_flags & PF_W) {
            prot |= PROT_WRITE;
        }
        if (ph.p_flags & PF_X) {
            prot |= PROT_EXEC;
        }

        struct vma *v = &tmp_vmas[tmp_count++];
        v->start    = va_start;
        v->len      = va_end - va_start;
        v->prot     = prot;
        v->flags    = VMA_MAP_PRIVATE;
        v->backing  = VMA_BACK_FILE;
        v->file     = fs_inode_get(in);
        v->file_off = ALIGN_DOWN(ph.p_offset, PAGE_SIZE);
        /* File bytes covered by this mapping, including the head bytes of the
         * first page if p_vaddr is unaligned (the tail beyond p_filesz reads
         * as zeros, giving BSS semantics) */
        v->file_len = ph.p_filesz + (seg_va - va_start);
    }

    /* Stack VMA covers the whole 8 MiB region lazily; the guard page below
     * USER_STACK_BASE is never mapped so overflow still traps exactly there. */
    if (tmp_count + 1 > MAX_VMAS) {
        tmp_vmas_release(tmp_vmas);
        mmu_destroy_user_pt(new_pt);
        return -ENOEXEC;
    }
    struct vma *sv = &tmp_vmas[tmp_count++];
    sv->start    = USER_STACK_BASE;
    sv->len      = USER_STACK_TOP - USER_STACK_BASE;
    sv->prot     = PROT_READ | PROT_WRITE;
    sv->flags    = VMA_MAP_PRIVATE | VMA_STACK;
    sv->backing  = VMA_BACK_ZERO;
    sv->file     = NULL;
    sv->file_off = 0;
    sv->file_len = 0;

    /* Map shared RO+X signal return trampoline page */
    void *tramp = mmu_sigtramp_page();
    if (mmu_map_user_page(new_pt, USER_SIGTRAMP_VA, VIRT_TO_PHYS(tramp),
                          MMU_USER_RO | MMU_USER_X) < 0) {
        tmp_vmas_release(tmp_vmas);
        mmu_destroy_user_pt(new_pt);
        return -ENOMEM;
    }
    page_ref_inc(tramp);

    /* Materialize the top stack pages that will hold argv/envp/auxv */
    for (uint64_t i = 0; i < EXEC_STACK_EAGER_PAGES; i++) {
        uint64_t va = USER_STACK_TOP - (i + 1UL) * PAGE_SIZE;
        void *pg = palloc_zero();
        if (!pg) {
            tmp_vmas_release(tmp_vmas);
            mmu_destroy_user_pt(new_pt);
            return -ENOMEM;
        }
        if (mmu_map_user_page(new_pt, va, VIRT_TO_PHYS(pg), MMU_USER_RW) < 0) {
            pfree(pg);
            tmp_vmas_release(tmp_vmas);
            mmu_destroy_user_pt(new_pt);
            return -ENOMEM;
        }
    }

    uint64_t sp = USER_STACK_TOP;
    uint64_t argv_vas[17];
    if (argc > 16) {
        argc = 16;
    }

    uint64_t init_x0 = 0;
    uint64_t init_x1 = 0;

    if (is_linux_abi) {
        /* Standard Linux AArch64 initial stack:
         * [sp] = argc, argv[], NULL, envp[], NULL, auxv[], AT_NULL */
        static const uint8_t rand16[16] = {
            0x4D, 0x61, 0x6C, 0x69, 0x78, 0x30, 0x31, 0x30,
            0xA5, 0x5A, 0xC3, 0x3C, 0x19, 0x84, 0x20, 0x26
        };
        sp -= 16;
        uint64_t rand_va = sp;
        write_to_pt(new_pt, rand_va, rand16, 16);

        static const char *const default_env[] = {
            "PATH=/disk:/bin",
            "HOME=/",
            "TERM=vt100",
        };
        const int envc = 3;
        uint64_t envp_vas[4];
        for (int i = envc - 1; i >= 0; i--) {
            size_t len = strlen(default_env[i]) + 1;
            sp -= len;
            write_to_pt(new_pt, sp, default_env[i], len);
            envp_vas[i] = sp;
        }
        envp_vas[envc] = 0;

        for (int i = argc - 1; i >= 0; i--) {
            size_t len = strlen(argv[i]) + 1;
            sp -= len;
            if (sp < USER_STACK_TOP - EXEC_STACK_EAGER_PAGES * PAGE_SIZE) {
                tmp_vmas_release(tmp_vmas);
                mmu_destroy_user_pt(new_pt);
                return -ENOMEM;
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
            AT_BASE,   0,
            AT_FLAGS,  0,
            AT_ENTRY,  entry_va,
            AT_UID,    0,
            AT_EUID,   0,
            AT_GID,    0,
            AT_EGID,   0,
            AT_HWCAP,  0x3UL, /* FP | ASIMD */
            AT_CLKTCK, 100UL,
            AT_SECURE, 0,
            AT_RANDOM, rand_va,
            AT_EXECFN, argc > 0 ? argv_vas[0] : 0,
            AT_NULL,   0,
        };
        size_t aux_words = sizeof(auxv) / sizeof(uint64_t);
        size_t total_words = 1UL + (size_t)(argc + 1) + (size_t)(envc + 1) + aux_words;

        sp = ALIGN_DOWN(sp, 16);
        sp -= total_words * sizeof(uint64_t);
        sp = ALIGN_DOWN(sp, 16);

        uint64_t cur = sp;
        uint64_t u_argc = (uint64_t)argc;
        write_to_pt(new_pt, cur, &u_argc, 8);
        cur += 8;
        write_to_pt(new_pt, cur, argv_vas, (size_t)(argc + 1) * 8UL);
        cur += (size_t)(argc + 1) * 8UL;
        write_to_pt(new_pt, cur, envp_vas, (size_t)(envc + 1) * 8UL);
        cur += (size_t)(envc + 1) * 8UL;
        write_to_pt(new_pt, cur, auxv, sizeof(auxv));

        /* Linux AArch64 _start expects x0 = 0 (rtld_fini = NULL) */
        init_x0 = 0;
        init_x1 = 0;
    } else {
        for (int i = argc - 1; i >= 0; i--) {
            size_t len = strlen(argv[i]) + 1;
            sp -= len;
            if (sp < USER_STACK_TOP - EXEC_STACK_EAGER_PAGES * PAGE_SIZE) {
                tmp_vmas_release(tmp_vmas);
                mmu_destroy_user_pt(new_pt);
                return -ENOMEM;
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

    /* Commit new address space */
    uint64_t *old_pt = p->pagetable;
    struct inode *old_exec = p->exec_inode;
    p->pagetable = new_pt;
    p->abi       = is_linux_abi ? ABI_LINUX : ABI_MALIX;
    p->brk_start = ALIGN_UP(max_elf_vaddr, PAGE_SIZE);
    p->brk_end   = p->brk_start;
    p->mmap_next = USER_MMAP_BASE;
    p->clear_child_tid = 0;
    memcpy(p->vmas, tmp_vmas, sizeof(p->vmas));
    p->exec_inode = in; /* resolve() reference transfers to the process */

    for (int s = 0; s < NSIG; s++) {
        if (p->sig_handlers[s] != (uint64_t)(uintptr_t)SIG_IGN) {
            p->sig_handlers[s] = (uint64_t)(uintptr_t)SIG_DFL;
        }
    }

    if (p == proc_current()) {
        mmu_switch(new_pt);
    }
    if (old_pt) {
        mmu_destroy_user_pt(old_pt);
    }
    if (old_exec) {
        fs_inode_put(old_exec);
        struct pc_key key = { old_exec->mount, old_exec->ino };
        pagecache_evict_clean(key);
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

    return 0;
}
