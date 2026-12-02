#include "mm.h"
#include "arch.h"
#include "kprintf.h"
#include "kstring.h"
#include "spinlock.h"

extern char __kernel_end[];

#define MAX_RAM_PAGES (RAM_SIZE / PAGE_SIZE)
#define PAGE_REF_RESERVED 0xFFFFU

struct free_page {
    struct free_page *next;
};

static struct spinlock   mm_lock = SPINLOCK_INIT;
static struct free_page *free_list;
static uint16_t          page_ref[MAX_RAM_PAGES];
static size_t            alloc_start_idx;
static uint64_t          total_pages;
static uint64_t          free_pages;

static inline size_t page_to_idx(void *va) {
    uintptr_t addr = (uintptr_t)va;
    if ((addr & (PAGE_SIZE - 1UL)) != 0 ||
        addr < PHYS_TO_VIRT(RAM_BASE) ||
        addr >= PHYS_TO_VIRT(RAM_END)) {
        kpanic("mm: invalid page va 0x%lx", addr);
    }
    return (size_t)((VIRT_TO_PHYS(addr) - RAM_BASE) >> PAGE_SHIFT);
}

void mm_init(void) {
    uintptr_t start_pa = ALIGN_UP(VIRT_TO_PHYS((uintptr_t)__kernel_end), PAGE_SIZE);
    uintptr_t end_pa   = ALIGN_DOWN(RAM_END, PAGE_SIZE);

    if (start_pa < RAM_BASE || start_pa >= end_pa) {
        kpanic("mm_init: invalid memory range 0x%lx..0x%lx", start_pa, end_pa);
    }

    spin_init(&mm_lock);
    free_list = NULL;
    total_pages = 0;
    free_pages = 0;
    memset(page_ref, 0, sizeof(page_ref));

    alloc_start_idx = (size_t)((start_pa - RAM_BASE) >> PAGE_SHIFT);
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
    for (size_t i = alloc_start_idx; i < MAX_RAM_PAGES; i++) {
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

    uintptr_t first_va = PHYS_TO_VIRT(RAM_BASE + ((uintptr_t)start_idx << PAGE_SHIFT));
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

uint64_t mm_free_pages(void) {
    uint64_t daif = spin_lock_irqsave(&mm_lock);
    uint64_t f = free_pages;
    spin_unlock_irqrestore(&mm_lock, daif);
    return f;
}
