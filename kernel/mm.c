#include "mm.h"
#include "arch.h"
#include "kprintf.h"
#include "kstring.h"

extern char __kernel_end[];

struct free_page {
    struct free_page *next;
};

static struct free_page *free_list;
static uint64_t          total_pages;
static uint64_t          free_pages;

void mm_init(void) {
    uintptr_t start = ALIGN_UP((uintptr_t)__kernel_end, PAGE_SIZE);
    uintptr_t end   = ALIGN_DOWN(RAM_END, PAGE_SIZE);

    if (start >= end) {
        kpanic("mm_init: invalid memory range 0x%lx..0x%lx", start, end);
    }

    free_list = NULL;
    total_pages = 0;
    free_pages = 0;

    for (uintptr_t addr = end; addr > start; addr -= PAGE_SIZE) {
        struct free_page *fp = (struct free_page *)(addr - PAGE_SIZE);
        fp->next = free_list;
        free_list = fp;
        total_pages++;
        free_pages++;
    }
}

void *palloc(void) {
    if (!free_list) {
        return NULL;
    }
    struct free_page *fp = free_list;
    free_list = fp->next;
    free_pages--;
    return (void *)fp;
}

void *palloc_zero(void) {
    void *p = palloc();
    if (p) {
        memset(p, 0, PAGE_SIZE);
    }
    return p;
}

void pfree(void *page) {
    if (!page) {
        return;
    }
    uintptr_t addr = (uintptr_t)page;
    if ((addr & (PAGE_SIZE - 1UL)) != 0 || addr < RAM_BASE || addr >= RAM_END) {
        kpanic("pfree: invalid page 0x%lx", addr);
    }
    struct free_page *fp = (struct free_page *)page;
    fp->next = free_list;
    free_list = fp;
    free_pages++;
}

uint64_t mm_total_pages(void) {
    return total_pages;
}

uint64_t mm_free_pages(void) {
    return free_pages;
}
