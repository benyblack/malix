#include "mm.h"
#include "arch.h"
#include "board.h"
#include "kprintf.h"
#include "kstring.h"
#include "spinlock.h"

extern char __kernel_end[];

#define MM_MAX_RAM_SIZE   (512UL * 1024UL * 1024UL)
#define PAGE_REF_RESERVED 0xFFFFU

struct free_page {
    struct free_page *next;
};

static struct spinlock   mm_lock = SPINLOCK_INIT;
static struct free_page *free_list;
static uintptr_t         mm_ram_base;
static uintptr_t         mm_ram_end;
static size_t            mm_ram_pages;
static uint16_t         *page_ref;
static size_t            alloc_start_idx;
static uint64_t          total_pages;
static uint64_t          free_pages;

static inline size_t page_to_idx(void *va) {
    uintptr_t addr = (uintptr_t)va;
    if ((addr & (PAGE_SIZE - 1UL)) != 0 ||
        addr < PHYS_TO_VIRT(mm_ram_base) ||
        addr >= PHYS_TO_VIRT(mm_ram_end)) {
        kpanic("mm: invalid page va 0x%lx", addr);
    }
    return (size_t)((VIRT_TO_PHYS(addr) - mm_ram_base) >> PAGE_SHIFT);
}

void mm_init(void) {
    uintptr_t rbase = ALIGN_UP(g_board.ram_base, PAGE_SIZE);
    uint64_t  rsize = g_board.ram_size;
    if (rsize > MM_MAX_RAM_SIZE) {
        rsize = MM_MAX_RAM_SIZE;
    }
    /* Keep physical RAM inside the 3 GiB TTBR1 Normal RAM window (0..0xC0000000) */
    if (rbase < 0xC0000000UL && rsize > 0xC0000000UL - rbase) {
        rsize = 0xC0000000UL - rbase;
    }

    uintptr_t end_pa = ALIGN_DOWN(rbase + rsize, PAGE_SIZE);
    if (end_pa <= rbase) {
        kpanic("mm_init: invalid RAM range 0x%lx..0x%lx", rbase, end_pa);
    }

    mm_ram_base  = rbase;
    mm_ram_end   = end_pa;
    mm_ram_pages = (size_t)((mm_ram_end - mm_ram_base) >> PAGE_SHIFT);

    uintptr_t kernel_end_pa = ALIGN_UP(VIRT_TO_PHYS((uintptr_t)__kernel_end), PAGE_SIZE);
    if (kernel_end_pa < mm_ram_base || kernel_end_pa >= mm_ram_end) {
        kpanic("mm_init: kernel end 0x%lx outside RAM 0x%lx..0x%lx",
               kernel_end_pa, mm_ram_base, mm_ram_end);
    }

    /* Reserve dynamic page_ref[] immediately after __kernel_end */
    size_t    ref_bytes = mm_ram_pages * sizeof(uint16_t);
    uintptr_t ref_pa    = kernel_end_pa;
    uintptr_t start_pa  = ALIGN_UP(ref_pa + ref_bytes, PAGE_SIZE);
    if (start_pa >= mm_ram_end) {
        kpanic("mm_init: insufficient RAM for page_ref (%lu bytes)", (uint64_t)ref_bytes);
    }

    spin_init(&mm_lock);
    free_list   = NULL;
    total_pages = 0;
    free_pages  = 0;

    page_ref = (uint16_t *)PHYS_TO_VIRT(ref_pa);
    memset(page_ref, 0, ref_bytes);

    alloc_start_idx = (size_t)((start_pa - mm_ram_base) >> PAGE_SHIFT);
    for (size_t i = 0; i < alloc_start_idx; i++) {
        page_ref[i] = PAGE_REF_RESERVED;
    }

    for (uintptr_t pa = end_pa; pa > start_pa; pa -= PAGE_SIZE) {
        struct free_page *fp = (struct free_page *)PHYS_TO_VIRT(pa - PAGE_SIZE);
        fp->next = free_list;
        free_list = fp;
        total_pages++;
        free_pages++;
    }
}

void *palloc(void) {
    uint64_t daif = spin_lock_irqsave(&mm_lock);
    if (!free_list) {
        spin_unlock_irqrestore(&mm_lock, daif);
        return NULL;
    }
    struct free_page *fp = free_list;
    free_list = fp->next;
    free_pages--;

    size_t idx = page_to_idx(fp);
    if (page_ref[idx] != 0) {
        spin_unlock_irqrestore(&mm_lock, daif);
        kpanic("palloc: page 0x%lx already has ref %u", (uintptr_t)fp, page_ref[idx]);
    }
    page_ref[idx] = 1;
    spin_unlock_irqrestore(&mm_lock, daif);
    return (void *)fp;
}

void *palloc_zero(void) {
    void *p = palloc();
    if (p) {
        memset(p, 0, PAGE_SIZE);
    }
    return p;
}

void *palloc_contiguous(size_t npages) {
    (void)0;
    if (npages == 0) {
        return NULL;
    }
    if (npages == 1) {
        return palloc();
    }

    uint64_t daif = spin_lock_irqsave(&mm_lock);
    if (free_pages < npages) {
        spin_unlock_irqrestore(&mm_lock, daif);
        return NULL;
    }

    size_t run = 0;
    size_t start_idx = 0;
    for (size_t i = alloc_start_idx; i < mm_ram_pages; i++) {
        if (page_ref[i] == 0) {
            if (run == 0) {
                start_idx = i;
            }
            run++;
            if (run == npages) {
                break;
            }
        } else {
            run = 0;
        }
    }

    if (run < npages) {
        spin_unlock_irqrestore(&mm_lock, daif);
        return NULL;
    }

    uintptr_t first_va = PHYS_TO_VIRT(mm_ram_base + ((uintptr_t)start_idx << PAGE_SHIFT));
    uintptr_t last_va  = first_va + npages * PAGE_SIZE;

    size_t removed = 0;
    struct free_page **pp = &free_list;
    while (*pp && removed < npages) {
        uintptr_t cur = (uintptr_t)(*pp);
        if (cur >= first_va && cur < last_va) {
            *pp = (*pp)->next;
            removed++;
        } else {
            pp = &(*pp)->next;
        }
    }

    if (removed != npages) {
        spin_unlock_irqrestore(&mm_lock, daif);
        kpanic("palloc_contiguous: free_list mismatch (removed %lu != %lu)",
               (uint64_t)removed, (uint64_t)npages);
    }

    for (size_t i = 0; i < npages; i++) {
        page_ref[start_idx + i] = 1;
    }
    free_pages -= npages;

    spin_unlock_irqrestore(&mm_lock, daif);
    return (void *)first_va;
}

void page_ref_inc(void *va) {
    uint64_t daif = spin_lock_irqsave(&mm_lock);
    size_t idx = page_to_idx(va);
    if (page_ref[idx] == 0 || page_ref[idx] >= PAGE_REF_RESERVED - 1U) {
        uint16_t ref = page_ref[idx];
        spin_unlock_irqrestore(&mm_lock, daif);
        kpanic("page_ref_inc: invalid ref %u for 0x%lx", ref, (uintptr_t)va);
    }
    page_ref[idx]++;
    spin_unlock_irqrestore(&mm_lock, daif);
}

/* The references of a fork's copy on N pages by physical address where KEPT
 * does not say the page cache took the page's: as page_ref_inc, under the
 * lock once for them all. */
void page_ref_inc_pas(const uint64_t *pas, const bool *kept, uint32_t n) {
    uint64_t daif = spin_lock_irqsave(&mm_lock);
    for (uint32_t i = 0; i < n; i++) {
        if (kept[i]) {
            continue;
        }
        size_t idx = (size_t)((pas[i] - mm_ram_base) >> PAGE_SHIFT);
        if (page_ref[idx] == 0 || page_ref[idx] >= PAGE_REF_RESERVED - 1U) {
            uint16_t ref = page_ref[idx];
            spin_unlock_irqrestore(&mm_lock, daif);
            kpanic("page_ref_inc: invalid ref %u for 0x%lx", ref,
                   (uintptr_t)PHYS_TO_VIRT(pas[i]));
        }
        page_ref[idx]++;
    }
    spin_unlock_irqrestore(&mm_lock, daif);
}

uint16_t page_ref_get(void *va) {
    uint64_t daif = spin_lock_irqsave(&mm_lock);
    size_t idx = page_to_idx(va);
    uint16_t ref = page_ref[idx];
    spin_unlock_irqrestore(&mm_lock, daif);
    return ref;
}

void pfree(void *page) {
    if (!page) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&mm_lock);
    size_t idx = page_to_idx(page);
    if (page_ref[idx] == 0 || page_ref[idx] == PAGE_REF_RESERVED) {
        uint16_t ref = page_ref[idx];
        spin_unlock_irqrestore(&mm_lock, daif);
        kpanic("pfree: invalid free of page 0x%lx (ref=%u)",
               (uintptr_t)page, ref);
    }
    page_ref[idx]--;
    if (page_ref[idx] == 0) {
        struct free_page *fp = (struct free_page *)page;
        fp->next = free_list;
        free_list = fp;
        free_pages++;
    }
    spin_unlock_irqrestore(&mm_lock, daif);
}

uint64_t mm_total_pages(void) {
    return total_pages;
}

size_t mm_frame_count(void) {
    return mm_ram_pages;
}

uintptr_t mm_ram_base_pa(void) {
    return mm_ram_base;
}

uint64_t mm_free_pages(void) {
    uint64_t daif = spin_lock_irqsave(&mm_lock);
    uint64_t f = free_pages;
    spin_unlock_irqrestore(&mm_lock, daif);
    return f;
}
