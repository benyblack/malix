#include "elf.h"
#include "arch.h"
#include "fs.h"
#include "kstring.h"
#include "mm.h"
#include "mmu.h"

#define ELF_MAGIC0  0x7FU
#define ELF_MAGIC1  'E'
#define ELF_MAGIC2  'L'
#define ELF_MAGIC3  'F'
#define ELFCLASS64  2U
#define ELFDATA2LSB 1U
#define ET_EXEC     2U
#define EM_AARCH64  183U
#define PT_LOAD     1U

#define PF_X        1U
#define PF_W        2U
#define PF_R        4U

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
        eh.e_type != ET_EXEC || eh.e_machine != EM_AARCH64) {
        fs_inode_put(in);
        return -ENOEXEC;
    }
    if (eh.e_entry < USER_VA_MIN || eh.e_entry >= USER_VA_LIMIT || eh.e_phnum > 16) {
        fs_inode_put(in);
        return -ENOEXEC;
    }

    uint64_t *new_pt = mmu_create_user_pt();
    if (!new_pt) {
        fs_inode_put(in);
        return -ENOMEM;
    }

    uint64_t max_elf_vaddr = USER_VA_MIN;

    for (uint16_t i = 0; i < eh.e_phnum; i++) {
        struct elf64_phdr ph;
        uint32_t phoff = (uint32_t)(eh.e_phoff + (uint64_t)i * eh.e_phentsize);
        if (fs_read_inode(in, phoff, &ph, sizeof(ph)) != (ssize_t)sizeof(ph)) {
            fs_inode_put(in);
            mmu_destroy_user_pt(new_pt);
            return -ENOEXEC;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0) {
            continue;
        }
        if (ph.p_vaddr < USER_VA_MIN ||
            ph.p_vaddr + ph.p_memsz < ph.p_vaddr ||
            ph.p_vaddr + ph.p_memsz > USER_STACK_GUARD ||
            ph.p_filesz > ph.p_memsz) {
            fs_inode_put(in);
            mmu_destroy_user_pt(new_pt);
            return -ENOEXEC;
        }
        if (ph.p_vaddr + ph.p_memsz > max_elf_vaddr) {
            max_elf_vaddr = ph.p_vaddr + ph.p_memsz;
        }

        uint32_t mflags = 0;
        mflags |= (ph.p_flags & PF_W) ? MMU_USER_RW : MMU_USER_RO;
        if (ph.p_flags & PF_X) {
            mflags |= MMU_USER_X;
        }

        uint64_t va_start = ALIGN_DOWN(ph.p_vaddr, PAGE_SIZE);
        uint64_t va_end   = ALIGN_UP(ph.p_vaddr + ph.p_memsz, PAGE_SIZE);

        for (uint64_t va = va_start; va < va_end; va += PAGE_SIZE) {
            uint64_t existing = mmu_lookup_pa(new_pt, va);
            if (!existing) {
                void *pg = palloc_zero();
                if (!pg) {
                    fs_inode_put(in);
                    mmu_destroy_user_pt(new_pt);
                    return -ENOMEM;
                }
                if (mmu_map_user_page(new_pt, va, VIRT_TO_PHYS(pg), mflags) < 0) {
                    pfree(pg);
                    fs_inode_put(in);
                    mmu_destroy_user_pt(new_pt);
                    return -ENOMEM;
                }
            } else {
                /* Shared page across segments: ensure writable/executable union */
                mmu_map_user_page(new_pt, va, existing, MMU_USER_RW | MMU_USER_X);
            }
        }

        /* Copy segment file bytes into mapped physical pages */
        uint64_t copied = 0;
        while (copied < ph.p_filesz) {
            uint64_t cur_va = ph.p_vaddr + copied;
            uint64_t pa = mmu_lookup_pa(new_pt, cur_va);
            size_t chunk = PAGE_SIZE - (cur_va & (PAGE_SIZE - 1UL));
            if (chunk > ph.p_filesz - copied) {
                chunk = (size_t)(ph.p_filesz - copied);
            }
            if (fs_read_inode(in, (uint32_t)(ph.p_offset + copied),
                              (void *)PHYS_TO_VIRT(pa), chunk) != (ssize_t)chunk) {
                fs_inode_put(in);
                mmu_destroy_user_pt(new_pt);
                return -EIO;
            }
            copied += chunk;
        }
    }

    fs_inode_put(in);

    /* Map user stack (leaving USER_STACK_GUARD immediately below unmapped) */
    for (uint64_t va = USER_STACK_BASE; va < USER_STACK_TOP; va += PAGE_SIZE) {
        void *pg = palloc_zero();
        if (!pg) {
            mmu_destroy_user_pt(new_pt);
            return -ENOMEM;
        }
        if (mmu_map_user_page(new_pt, va, VIRT_TO_PHYS(pg), MMU_USER_RW) < 0) {
            pfree(pg);
            mmu_destroy_user_pt(new_pt);
            return -ENOMEM;
        }
    }

    /* Map shared RO+X signal return trampoline page */
    void *tramp = mmu_sigtramp_page();
    if (mmu_map_user_page(new_pt, USER_SIGTRAMP_VA, VIRT_TO_PHYS(tramp),
                          MMU_USER_RO | MMU_USER_X) < 0) {
        mmu_destroy_user_pt(new_pt);
        return -ENOMEM;
    }
    page_ref_inc(tramp);

    /* Push argv strings and pointer array onto user stack */
    uint64_t sp = USER_STACK_TOP;
    uint64_t argv_vas[17];
    if (argc > 16) {
        argc = 16;
    }
    for (int i = argc - 1; i >= 0; i--) {
        size_t len = strlen(argv[i]) + 1;
        sp -= len;
        if (sp < USER_STACK_BASE + 256) {
            mmu_destroy_user_pt(new_pt);
            return -ENOMEM;
        }
        write_to_pt(new_pt, sp, argv[i], len);
        argv_vas[i] = sp;
    }
    argv_vas[argc] = 0;

    /* Align down for argv[] array and 16-byte AArch64 SP alignment */
    sp = ALIGN_DOWN(sp, 16);
    size_t ptrs_size = (size_t)(argc + 1) * sizeof(uint64_t);
    sp -= ALIGN_UP(ptrs_size, 16);
    uint64_t argv_va = sp;
    write_to_pt(new_pt, argv_va, argv_vas, ptrs_size);

    /* Commit new address space */
    uint64_t *old_pt = p->pagetable;
    p->pagetable = new_pt;
    p->brk_start = ALIGN_UP(max_elf_vaddr, PAGE_SIZE);
    p->brk_end   = p->brk_start;
    p->mmap_next = USER_MMAP_BASE;
    memset(p->vmas, 0, sizeof(p->vmas));

    /* Reset custom user signal handlers to SIG_DFL on exec; preserve SIG_IGN */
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
    icache_flush_all();

    strncpy(p->name, path_basename(path), PROC_NAME_MAX - 1);
    p->name[PROC_NAME_MAX - 1] = '\0';

    /* Clear FP/SIMD and TLS state for new image */
    memset(&p->fp, 0, sizeof(p->fp));
    if (p == proc_current()) {
        fp_restore(&p->fp);
    }

    /* Initialize EL0 trap frame */
    memset(p->tf, 0, sizeof(*p->tf));
    p->tf->x[0]     = (uint64_t)argc;
    p->tf->x[1]     = argv_va;
    p->tf->sp_el0   = sp;
    p->tf->elr_el1  = eh.e_entry;
    p->tf->spsr_el1 = 0; /* EL0t, interrupts unmasked */

    return 0;
}
