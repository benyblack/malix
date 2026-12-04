#ifndef MALIX_ARCH_H
#define MALIX_ARCH_H

#include <malix/types.h>

/* High-half kernel direct-map offset (39-bit VA, T1SZ=25) */
#define KERNEL_VA_OFFSET 0xFFFFFF8000000000UL
#define PHYS_TO_VIRT(pa) ((uintptr_t)(pa) + KERNEL_VA_OFFSET)
#define VIRT_TO_PHYS(va) ((uintptr_t)(va) - KERNEL_VA_OFFSET)

#define PAGE_SIZE        4096UL
#define PAGE_SHIFT       12UL
#define PAGE_MASK        (~(PAGE_SIZE - 1UL))

#define ALIGN_UP(x, a)   (((x) + ((a) - 1UL)) & ~((a) - 1UL))
#define ALIGN_DOWN(x, a) ((x) & ~((a) - 1UL))

/* Pure EL0 virtual address space under TTBR0_EL1: the whole 39-bit range
 * (512 GiB, L1[0..511]).  The main stack sits at the very top with the
 * signal trampoline page above it; mmap grows up from USER_MMAP_BASE and
 * stops below the stack guard.  glibc reserves 64 MiB per thread stack and
 * per malloc arena, so a small mmap window starves threaded programs. */
#define USER_VA_MIN      0x00001000UL
#define USER_VA_BASE     USER_VA_MIN
#define USER_VA_LIMIT    0x8000000000UL

#define USER_MMAP_BASE   0x40000000UL
#define USER_MMAP_LIMIT  USER_STACK_GUARD

/* 8 MiB demand-grown stack region; the guard page below it is never mapped */
#define USER_STACK_PAGES 2048UL
#define USER_STACK_TOP   (USER_VA_LIMIT - PAGE_SIZE)
#define USER_STACK_BASE  (USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE)
#define USER_STACK_GUARD (USER_STACK_BASE - PAGE_SIZE)

/* Read-only executable signal return trampoline page */
#define USER_SIGTRAMP_VA USER_STACK_TOP

/* Architectural SGI used for inter-processor scheduler wakeup */
#define IRQ_SGI_WAKEUP   0U

static inline uint8_t mmio_read8(uintptr_t addr) {
    return *(volatile uint8_t *)addr;
}

static inline void mmio_write8(uintptr_t addr, uint8_t val) {
    *(volatile uint8_t *)addr = val;
}

static inline uint16_t mmio_read16(uintptr_t addr) {
    return *(volatile uint16_t *)addr;
}

static inline void mmio_write16(uintptr_t addr, uint16_t val) {
    *(volatile uint16_t *)addr = val;
}

static inline uint32_t mmio_read32(uintptr_t addr) {
    return *(volatile uint32_t *)addr;
}

static inline void mmio_write32(uintptr_t addr, uint32_t val) {
    *(volatile uint32_t *)addr = val;
}

static inline uint64_t mmio_read64(uintptr_t addr) {
    return *(volatile uint64_t *)addr;
}

static inline void mmio_write64(uintptr_t addr, uint64_t val) {
    *(volatile uint64_t *)addr = val;
}

static inline void irq_disable(void) {
    __asm__ volatile("msr daifset, #2" ::: "memory");
}

static inline void irq_enable(void) {
    __asm__ volatile("msr daifclr, #2" ::: "memory");
}

static inline uint64_t irq_save(void) {
    uint64_t daif;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #2" : "=r"(daif) :: "memory");
    return daif;
}

static inline void irq_restore(uint64_t daif) {
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}

static inline void cpu_wfi(void) {
    __asm__ volatile("wfi" ::: "memory");
}

static inline uint64_t read_current_el(void) {
    uint64_t el;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    return (el >> 2) & 3UL;
}

static inline uint64_t read_tpidr_el1(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(v));
    return v;
}

static inline void write_tpidr_el1(uint64_t v) {
    __asm__ volatile("msr tpidr_el1, %0\n\tisb" :: "r"(v) : "memory");
}

static inline void write_ttbr0(uint64_t pa) {
    __asm__ volatile(
        "dsb ish\n\t"
        "msr ttbr0_el1, %0\n\t"
        "isb\n\t"
        "tlbi vmalle1\n\t"
        "dsb ish\n\t"
        "isb\n\t"
        :: "r"(pa) : "memory"
    );
}

static inline void tlb_flush_all(void) {
    __asm__ volatile(
        "dsb ish\n\t"
        "tlbi vmalle1is\n\t"
        "dsb ish\n\t"
        "isb\n\t"
        ::: "memory"
    );
}

static inline void icache_flush_all(void) {
    __asm__ volatile(
        "dsb ish\n\t"
        "ic ialluis\n\t"
        "dsb ish\n\t"
        "isb\n\t"
        ::: "memory"
    );
}

#endif /* MALIX_ARCH_H */
