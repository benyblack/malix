#ifndef MALIX_ARCH_H
#define MALIX_ARCH_H

#include <malix/types.h>

/* High-half kernel direct-map offset (39-bit VA, T1SZ=25) */
#define KERNEL_VA_OFFSET 0xFFFFFF8000000000UL
#define PHYS_TO_VIRT(pa) ((uintptr_t)(pa) + KERNEL_VA_OFFSET)
#define VIRT_TO_PHYS(va) ((uintptr_t)(va) - KERNEL_VA_OFFSET)

/* QEMU virt AArch64 physical memory layout */
#define RAM_BASE         0x40000000UL
#define RAM_SIZE         (128UL * 1024UL * 1024UL)
#define RAM_END          (RAM_BASE + RAM_SIZE)

#define KERNEL_BASE      0x40200000UL

#define PAGE_SIZE        4096UL
#define PAGE_SHIFT       12UL
#define PAGE_MASK        (~(PAGE_SIZE - 1UL))

#define ALIGN_UP(x, a)   (((x) + ((a) - 1UL)) & ~((a) - 1UL))
#define ALIGN_DOWN(x, a) ((x) & ~((a) - 1UL))

/* Pure EL0 virtual address space under TTBR0_EL1 (L1[0..1], 0..2 GiB) */
#define USER_VA_MIN      0x00001000UL
#define USER_VA_BASE     USER_VA_MIN
#define USER_VA_LIMIT    0x80000000UL

#define USER_MMAP_BASE   0x40000000UL
#define USER_MMAP_LIMIT  0x70000000UL

#define USER_STACK_PAGES 32UL
#define USER_STACK_TOP   0x7FFF0000UL
#define USER_STACK_BASE  (USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE)
#define USER_STACK_GUARD (USER_STACK_BASE - PAGE_SIZE)

/* Read-only executable signal return trampoline page */
#define USER_SIGTRAMP_VA 0x7FFF0000UL

/* QEMU virt MMIO bases (mapped via TTBR1_EL1 L1[0]) */
#define GICD_BASE        PHYS_TO_VIRT(0x08000000UL)
#define GICC_BASE        PHYS_TO_VIRT(0x08010000UL)
#define UART0_BASE       PHYS_TO_VIRT(0x09000000UL)

/* QEMU virt IRQs */
#define IRQ_SGI_WAKEUP   0U
#define IRQ_TIMER_PHYS   30U
#define IRQ_UART0        33U

static inline uint32_t mmio_read32(uintptr_t addr) {
    return *(volatile uint32_t *)addr;
}

static inline void mmio_write32(uintptr_t addr, uint32_t val) {
    *(volatile uint32_t *)addr = val;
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
