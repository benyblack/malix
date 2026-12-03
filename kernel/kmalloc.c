#include "kmalloc.h"
#include "arch.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "spinlock.h"

#define SLAB_MAGIC   0x534C4142U /* "SLAB" */
#define LARGE_MAGIC  0x4C415247U /* "LARG" */
#define SLAB_CLASSES 7

static const size_t slab_sizes[SLAB_CLASSES] = {
    32, 64, 128, 256, 512, 1024, 2048
};

struct slab_obj {
    struct slab_obj *next;
};

struct slab_page {
    uint32_t          magic;
    uint32_t          cls;
    uint32_t          in_use;
    uint32_t          capacity;
    struct slab_obj  *free_list;
    struct slab_page *prev;
    struct slab_page *next;
    uint64_t          _pad[3];
};

struct large_hdr {
    uint32_t magic;
    uint32_t npages;
    size_t   size;
    uint64_t _pad[2];
};

_Static_assert(sizeof(struct slab_page) == 64, "slab_page must be 64 bytes");
_Static_assert(sizeof(struct large_hdr) == 32, "large_hdr must be 32 bytes");

static struct spinlock   kmalloc_lock = SPINLOCK_INIT;
static struct slab_page *slabs[SLAB_CLASSES];


void kmalloc_init(void) {
    spin_init(&kmalloc_lock);
    memset(slabs, 0, sizeof(slabs));
}

static int size_to_class(size_t size) {
    for (int i = 0; i < SLAB_CLASSES; i++) {
        if (size <= slab_sizes[i]) {
            return i;
        }
    }
    return -1;
}

static struct slab_page *slab_create(int cls) {
    struct slab_page *sp = (struct slab_page *)palloc();
    if (!sp) {
        return NULL;
    }

    size_t obj_sz = slab_sizes[cls];
    uint32_t cap  = (uint32_t)((PAGE_SIZE - sizeof(struct slab_page)) / obj_sz);

    sp->magic     = SLAB_MAGIC;
    sp->cls       = (uint32_t)cls;
    sp->in_use    = 0;
    sp->capacity  = cap;
    sp->free_list = NULL;
    sp->prev      = NULL;
    sp->next      = slabs[cls];

    uint8_t *base = (uint8_t *)sp + sizeof(struct slab_page);
    for (uint32_t i = cap; i > 0; i--) {
        struct slab_obj *obj = (struct slab_obj *)(base + (size_t)(i - 1U) * obj_sz);
        obj->next = sp->free_list;
        sp->free_list = obj;
    }

    if (slabs[cls]) {
        slabs[cls]->prev = sp;
    }
    slabs[cls] = sp;
    return sp;
}

static void slab_destroy(struct slab_page *sp) {
    int cls = (int)sp->cls;
    if (sp->prev) {
        sp->prev->next = sp->next;
    } else {
        slabs[cls] = sp->next;
    }
    if (sp->next) {
        sp->next->prev = sp->prev;
    }
    sp->magic = 0;
    pfree(sp);
}

void *kmalloc(size_t size) {
    if (size == 0) {
        return NULL;
    }

    uint64_t daif = spin_lock_irqsave(&kmalloc_lock);
    int cls = size_to_class(size);
    if (cls >= 0) {
        struct slab_page *sp = slabs[cls];
        while (sp && !sp->free_list) {
            sp = sp->next;
        }
        if (!sp) {
            sp = slab_create(cls);
            if (!sp) {
                spin_unlock_irqrestore(&kmalloc_lock, daif);
                return NULL;
            }
        }
        struct slab_obj *obj = sp->free_list;
        sp->free_list = obj->next;
        sp->in_use++;
        spin_unlock_irqrestore(&kmalloc_lock, daif);
        return (void *)obj;
    }

    /* Large page-backed allocation */
    if (size > ((size_t)-1) - sizeof(struct large_hdr) - PAGE_SIZE) {
        spin_unlock_irqrestore(&kmalloc_lock, daif);
        return NULL;
    }
    size_t total  = ALIGN_UP(size + sizeof(struct large_hdr), PAGE_SIZE);
    size_t npages = total >> PAGE_SHIFT;

    void *base = palloc_contiguous(npages);
    if (!base) {
        spin_unlock_irqrestore(&kmalloc_lock, daif);
        return NULL;
    }

    struct large_hdr *hdr = (struct large_hdr *)base;
    hdr->magic   = LARGE_MAGIC;
    hdr->npages  = (uint32_t)npages;
    hdr->size    = total - sizeof(struct large_hdr);
    hdr->_pad[0] = 0;
    hdr->_pad[1] = 0;

    spin_unlock_irqrestore(&kmalloc_lock, daif);
    return (void *)((uint8_t *)base + sizeof(struct large_hdr));
}

void *kzalloc(size_t size) {
    void *p = kmalloc(size);
    if (p) {
        memset(p, 0, size);
    }
    return p;
}

void kfree(void *ptr) {
    if (!ptr) {
        return;
    }

    uint64_t daif = spin_lock_irqsave(&kmalloc_lock);
    uintptr_t addr = (uintptr_t)ptr;
    uintptr_t page_base = ALIGN_DOWN(addr, PAGE_SIZE);
    uint32_t magic = *(uint32_t *)page_base;

    if (magic == SLAB_MAGIC) {
        struct slab_page *sp = (struct slab_page *)page_base;
        if (sp->cls >= SLAB_CLASSES || sp->in_use == 0) {
            spin_unlock_irqrestore(&kmalloc_lock, daif);
            kpanic("kfree: corrupted slab at 0x%lx", page_base);
        }
        size_t obj_sz = slab_sizes[sp->cls];
        uintptr_t start = page_base + sizeof(struct slab_page);
        if (addr < start || ((addr - start) % obj_sz) != 0 ||
            (addr - start) / obj_sz >= sp->capacity) {
            spin_unlock_irqrestore(&kmalloc_lock, daif);
            kpanic("kfree: misaligned slab pointer 0x%lx", addr);
        }
        struct slab_obj *obj = (struct slab_obj *)ptr;
        obj->next = sp->free_list;
        sp->free_list = obj;
        sp->in_use--;
        if (sp->in_use == 0) {
            slab_destroy(sp);
        }
        spin_unlock_irqrestore(&kmalloc_lock, daif);
        return;
    }

    if (magic == LARGE_MAGIC) {
        struct large_hdr *hdr = (struct large_hdr *)page_base;
        if (addr != page_base + sizeof(struct large_hdr) || hdr->npages == 0) {
            spin_unlock_irqrestore(&kmalloc_lock, daif);
            kpanic("kfree: invalid large pointer 0x%lx", addr);
        }
        uint32_t npages = hdr->npages;
        hdr->magic = 0;
        for (uint32_t i = 0; i < npages; i++) {
            pfree((void *)(page_base + (uintptr_t)i * PAGE_SIZE));
        }
        spin_unlock_irqrestore(&kmalloc_lock, daif);
        return;
    }

    spin_unlock_irqrestore(&kmalloc_lock, daif);
    kpanic("kfree: unknown header magic 0x%x for pointer 0x%lx", magic, addr);
}

void *krealloc(void *ptr, size_t new_size) {
    if (!ptr) {
        return kmalloc(new_size);
    }
    if (new_size == 0) {
        kfree(ptr);
        return NULL;
    }

    uintptr_t page_base = ALIGN_DOWN((uintptr_t)ptr, PAGE_SIZE);
    uint32_t magic = *(uint32_t *)page_base;
    size_t old_cap = 0;

    if (magic == SLAB_MAGIC) {
        struct slab_page *sp = (struct slab_page *)page_base;
        if (sp->cls >= SLAB_CLASSES) {
            kpanic("krealloc: corrupted slab at 0x%lx", page_base);
        }
        old_cap = slab_sizes[sp->cls];
        if (size_to_class(new_size) == (int)sp->cls) {
            return ptr;
        }
    } else if (magic == LARGE_MAGIC) {
        struct large_hdr *hdr = (struct large_hdr *)page_base;
        old_cap = hdr->size;
        if (new_size > slab_sizes[SLAB_CLASSES - 1] && new_size <= old_cap) {
            size_t needed_pages = ALIGN_UP(new_size + sizeof(struct large_hdr), PAGE_SIZE) >> PAGE_SHIFT;
            if (needed_pages == hdr->npages) {
                return ptr;
            }
        }
    } else {
        kpanic("krealloc: invalid pointer 0x%lx", (uintptr_t)ptr);
    }

    void *new_ptr = kmalloc(new_size);
    if (!new_ptr) {
        return NULL;
    }
    size_t copy_len = new_size < old_cap ? new_size : old_cap;
    memcpy(new_ptr, ptr, copy_len);
    kfree(ptr);
    return new_ptr;
}

void kmalloc_selftest(void) {
    uint64_t before = mm_free_pages();

    /* Allocate across all slab classes and multi-slab spill */
    void *ptrs[140];
    for (int i = 0; i < 140; i++) {
        size_t sz = (i < 130) ? 24U : slab_sizes[(i - 130) % SLAB_CLASSES];
        ptrs[i] = kmalloc(sz);
        if (!ptrs[i]) {
            kpanic("kmalloc_selftest: slab alloc %d failed", i);
        }
        memset(ptrs[i], (uint8_t)(i + 1), sz);
    }
    for (int i = 0; i < 140; i++) {
        size_t sz = (i < 130) ? 24U : slab_sizes[(i - 130) % SLAB_CLASSES];
        uint8_t *b = (uint8_t *)ptrs[i];
        for (size_t j = 0; j < sz; j++) {
            if (b[j] != (uint8_t)(i + 1)) {
                kpanic("kmalloc_selftest: corruption in block %d", i);
            }
        }
    }
    for (int i = 0; i < 140; i++) {
        kfree(ptrs[i]);
    }

    /* Test kzalloc, krealloc (slab -> large -> slab), and multi-page large */
    uint8_t *z = (uint8_t *)kzalloc(100);
    if (!z) {
        kpanic("kmalloc_selftest: kzalloc failed");
    }
    for (int i = 0; i < 100; i++) {
        if (z[i] != 0) {
            kpanic("kmalloc_selftest: kzalloc not zeroed");
        }
        z[i] = (uint8_t)(i ^ 0x5A);
    }

    z = (uint8_t *)krealloc(z, 9000);
    if (!z) {
        kpanic("kmalloc_selftest: krealloc grow failed");
    }
    for (int i = 0; i < 100; i++) {
        if (z[i] != (uint8_t)(i ^ 0x5A)) {
            kpanic("kmalloc_selftest: krealloc lost data");
        }
    }
    memset(z + 100, 0xCC, 8900);

    z = (uint8_t *)krealloc(z, 64);
    if (!z) {
        kpanic("kmalloc_selftest: krealloc shrink failed");
    }
    for (int i = 0; i < 64; i++) {
        if (z[i] != (uint8_t)(i ^ 0x5A)) {
            kpanic("kmalloc_selftest: krealloc shrink lost data");
        }
    }
    kfree(z);

    uint64_t after = mm_free_pages();
    if (before != after) {
        kpanic("kmalloc_selftest: page leak (%lu before != %lu after)", before, after);
    }
}
