#include "board.h"

.section .text.boot
.global _start
.global _secondary_entry

_start:
    /* Standard 64-byte ARM64 Linux Image header */
    b       _start_entry            /* 0x00: code0 - jump over header */
    .word   0                       /* 0x04: code1 */
    .quad   0                       /* 0x08: text_offset = 0 */
    .quad   __image_size            /* 0x10: image_size (includes .bss & boot stacks) */
    .quad   (1 << 1) | (1 << 3)     /* 0x18: flags (LE, 4 KiB pages, anywhere in RAM) */
    .quad   0                       /* 0x20: res2 */
    .quad   0                       /* 0x28: res3 */
    .quad   0                       /* 0x30: res4 */
    .ascii  "ARM\x64"               /* 0x38: magic ("ARM\x64") */
    .word   0                       /* 0x3c: res5 */

_start_entry:
    /* Save DTB physical pointer passed by bootloader/QEMU in x0 */
    mov x19, x0

    /* Park secondary CPUs */
    mrs x1, mpidr_el1
    and x1, x1, #0xFF
    cbnz x1, .Lhalt

    /* Capture actual load physical address and entry exception level */
    adr x20, _start
    mrs x21, CurrentEL
    lsr x21, x21, #2
    and x21, x21, #3

    /* Drop from EL2 to EL1 if booted in EL2 */
    cmp x21, #2
    b.ne .Lel1_entry

    /* Propagate hardware MIDR/MPIDR to virtual EL1 view */
    mrs x1, midr_el1
    msr vpidr_el2, x1
    mrs x1, mpidr_el1
    msr vmpidr_el2, x1

    /* Configure EL1 as AArch64 */
    mov x1, #(1 << 31)
    msr hcr_el2, x1

    /* Do not trap FP/SIMD to EL2 (RES1 bits = 0x33FF, TFP/TTA/TCPAC = 0) */
    mov x1, #0x33FF
    msr cptr_el2, x1

    /* Allow EL1 access to physical counter and timer */
    mov x1, #3
    msr cnthctl_el2, x1
    msr cntvoff_el2, xzr

    /* Start EL1 with MMU off and little-endian */
    msr sctlr_el1, xzr

    /* SPSR_EL2: EL1h (0b0101) with DAIF masked (0x3C0) */
    mov x1, #0x3C5
    msr spsr_el2, x1
    adr x1, .Lel1_entry
    msr elr_el2, x1
    eret

.Lel1_entry:
    /* Mask all interrupts during early boot */
    msr daifset, #0xF

    /* Ensure SP_EL1 is selected */
    msr spsel, #1

    /* Enable FP/SIMD for EL1 and EL0 (CPACR_EL1.FPEN = 0b11) */
    mrs x1, cpacr_el1
    orr x1, x1, #(3 << 20)
    msr cpacr_el1, x1
    isb

    /* Position-independent DTB overlap protection and self-relocation */
    ldr x22, =_start_phys
    ldr x23, =__progbits_size
    ldr x25, =__kernel_end_phys

    /* Validate x19 (DTB PA) before reading: 4-byte aligned and inside RAM window */
    tst x19, #3
    b.ne .Ldtb_ok
#if BOARD_RAM_BASE != 0
    ldr x1, =BOARD_RAM_BASE
    cmp x19, x1
    b.lo .Ldtb_ok
#endif
    mov x1, #0xC0000000
    cmp x19, x1
    b.hs .Ldtb_ok

    /* Check FDT magic 0xd00dfeed (big-endian u32 at offset 0) */
    ldr w1, [x19]
    rev w1, w1
    movz w2, #0xfeed
    movk w2, #0xd00d, lsl #16
    cmp w1, w2
    b.ne .Ldtb_ok

    /* Read big-endian totalsize at offset 4 */
    ldr w2, [x19, #4]
    rev w2, w2
    cmp w2, #40
    b.lo .Ldtb_ok
    mov x3, #0x01000000
    cmp x2, x3
    b.hi .Ldtb_ok

    /* Check if [x19, x19 + totalsize) overlaps [link_pa, kernel_end_pa) */
    cmp x19, x25
    b.hs .Ldtb_ok
    add x3, x19, x2
    cmp x3, x22
    b.ls .Ldtb_ok

    /* Overlap detected: relocate DTB right after max(kernel_end_pa, load_pa + progbits_size) */
    add x4, x20, x23
    cmp x4, x25
    csel x4, x4, x25, hi
    add x4, x4, #4095
    and x4, x4, #~4095

    /* Backward byte copy (dst > src is guaranteed) */
    mov x5, x2
.Ldtb_copy:
    cbz x5, .Ldtb_copy_done
    sub x5, x5, #1
    ldrb w6, [x19, x5]
    strb w6, [x4, x5]
    b .Ldtb_copy
.Ldtb_copy_done:
    mov x19, x4

.Ldtb_ok:
    /* Relocate PROGBITS [load_pa, load_pa + progbits_size) -> link_pa if delta != 0 */
    cmp x20, x22
    b.eq .Lreloc_done
    b.lo .Lcopy_backward

    /* dst < src: copy forward, so that every source byte is read before the
     * destination reaches its address.  The destination runs into load_pa,
     * this code, as soon as the image outgrows the gap between load_pa and
     * link_pa (QEMU loads the raspi Image at 0x200000 for a 0x80000 link
     * address), so the loop must not run from here: the first page of the
     * image, this code included, is copied down first and the loop goes on
     * from its relocated copy, below everything it still has to write.
     * (load_pa and link_pa are page-aligned: the gap is 0 or >= one page.) */
    mov x1, x20                  /* src = load_pa */
    mov x2, x22                  /* dst = link_pa */
    mov x3, #4096
    cmp x3, x23
    csel x3, x23, x3, hi         /* an image under a page: all of it */
.Lcopy_first_page:
    ldr x4, [x1], #8
    str x4, [x2], #8
    subs x3, x3, #8
    b.ne .Lcopy_first_page
    dsb sy
    ic iallu
    dsb sy
    isb
    /* x1 and x2 now sit on what is left; continue at link_pa */
    sub x3, x23, #4096
    cmp x23, #4096
    csel x3, xzr, x3, lo
    adr x4, .Lcopy_fwd
    sub x4, x4, x20
    add x4, x4, x22
    br  x4

.Lcopy_backward:
    /* dst > src: copy backward */
    add x1, x20, x23
    add x2, x22, x23
    mov x3, x23
.Lcopy_bwd:
    cbz x3, .Lcopy_done
    ldr x4, [x1, #-8]!
    str x4, [x2, #-8]!
    sub x3, x3, #8
    b .Lcopy_bwd

.Lcopy_done:
    dsb sy
    ic iallu
    dsb sy
    isb
    /* Jump to relocated copy at link_pa */
    adr x1, .Lreloc_done
    sub x1, x1, x20
    add x1, x1, x22
    br  x1

/* Forward loop, running at link_pa: x1 source, x2 destination, x3 bytes */
.Lcopy_fwd:
    cbz x3, .Lcopy_fwd_done
    ldr x4, [x1], #8
    str x4, [x2], #8
    sub x3, x3, #8
    b .Lcopy_fwd

.Lcopy_fwd_done:
    dsb sy
    ic iallu
    dsb sy
    isb
    b   .Lreloc_done

/* End of the code that has to be in the image's first page (linker.ld) */
    .global __reloc_code_end
__reloc_code_end:
.Lreloc_done:
    /* Compute physical addresses of early L1 page tables via PC-relative adrp */
    adrp x0, early_ttbr0_l1
    add  x0, x0, :lo12:early_ttbr0_l1
    adrp x1, early_ttbr1_l1
    add  x1, x1, :lo12:early_ttbr1_l1

    /* Zero early_ttbr0_l1 and early_ttbr1_l1 (4 KiB each) */
    mov x2, x0
    mov x3, #512
1:
    str xzr, [x2], #8
    subs x3, x3, #1
    b.ne 1b

    mov x2, x1
    mov x3, #512
2:
    str xzr, [x2], #8
    subs x3, x3, #1
    b.ne 2b

    /* L1 1 GiB block attributes:
     * Device-nGnRnE (Attr0): Valid(0), Block(0), Attr0, EL1 RW, AF(10), PXN(53), UXN(54)
     * Normal WB RAM (Attr1): Valid(0), Block(0), Attr1(2), EL1 RW, SH=IS(9:8), AF(10), UXN(54)
     */
    ldr x2, =0x0060000000000401
    ldr x3, =0x0040000000000705

    /* High-half kernel direct map in TTBR1 (PA 0..4 GiB, per-board RAM vs Device layout) */
#if BOARD_L1_0_IS_RAM
    str x3, [x1, #(0 * 8)]
#else
    str x2, [x1, #(0 * 8)]
#endif

#ifdef BOARD_APPLEVZ
    /*
     * Apple Virtualization.framework splits L1[1] (0x40000000..0x7FFFFFFF):
     *   L2[0..383]   (0x40000000..0x6FFFFFFF): 2 MiB Device-nGnRnE blocks (PCI ECAM/MMIO32/PIO)
     *   L2[384..511] (0x70000000..0x7FFFFFFF): 2 MiB Normal WB RAM blocks
     * Point both TTBR0[1] (early identity) and TTBR1[1] (high-half) to early_ttbr1_l2_1.
     */
    adrp x6, early_ttbr1_l2_1
    add  x6, x6, :lo12:early_ttbr1_l2_1

    mov  x7, x6
    mov  x4, #0x40000000
    mov  x8, #0x00200000
    mov  x9, #384
3:
    orr  x5, x4, x2
    str  x5, [x7], #8
    add  x4, x4, x8
    subs x9, x9, #1
    b.ne 3b

    mov  x9, #128
4:
    orr  x5, x4, x3
    str  x5, [x7], #8
    add  x4, x4, x8
    subs x9, x9, #1
    b.ne 4b

    orr  x5, x6, #3                 /* Valid L1 table descriptor -> L2 */
    str  x5, [x0, #(1 * 8)]
    str  x5, [x1, #(1 * 8)]
#else
    /* Early identity map in TTBR0: 1 GiB Normal WB RAM covering BOARD_KERNEL_BASE */
    mov x4, #(BOARD_TTBR0_L1_SLOT << 30)
    orr x5, x4, x3
    str x5, [x0, #(BOARD_TTBR0_L1_SLOT * 8)]

    mov x4, #0x40000000
#if BOARD_L1_1_IS_RAM
    orr x5, x4, x3
#else
    orr x5, x4, x2
#endif
    str x5, [x1, #(1 * 8)]
#endif

    mov x4, #0x80000000
#if BOARD_L1_2_IS_RAM
    orr x5, x4, x3
#else
    orr x5, x4, x2
#endif
    str x5, [x1, #(2 * 8)]

    mov x4, #0xC0000000
#if BOARD_L1_3_IS_RAM
    orr x5, x4, x3
#else
    orr x5, x4, x2
#endif
    str x5, [x1, #(3 * 8)]

#ifdef BOARD_VIRT
    /*
     * L1[256] (0x4000000000..0x43FFFFFFFF): the high PCI window QEMU virt
     * hands out when a PCI device is attached -- ECAM at 0x4010000000 and
     * 64-bit BARs in the MMIO64 window below it (live FDT supplies both).
     * Device-nGnRnE like the other Device blocks; on boards without PCI
     * nothing ever touches this slot.
     */
    mov x4, #0x4000000000
    orr x5, x4, x2
    str x5, [x1, #(256 * 8)]
#endif

#ifdef BOARD_APPLEVZ
    /* L1[4] (0x100000000..0x13FFFFFFF): PCI MMIO64 window for 64-bit BARs (Device-nGnRnE) */
    mov x4, #0x100000000
    orr x5, x4, x2
    str x5, [x1, #(4 * 8)]
#endif

    /* MAIR_EL1: Attr0 = 0x00 (Device-nGnRnE), Attr1 = 0xFF (Normal WB WA) */
    ldr x2, =0x000000000000FF00
    msr mair_el1, x2

    /* TCR_EL1: T0SZ=25, TG0=0 (4K), T1SZ=25, TG1=2 (4K), IPS=2 (40-bit),
     * IRGN0/ORGN0/IRGN1/ORGN1 = WB WA, SH0/SH1 = IS, EPD0=0, EPD1=0 */
    ldr x2, =0x00000002B5193519
    msr tcr_el1, x2

    /* Load TTBR0_EL1 (early identity) and TTBR1_EL1 (high-half kernel) */
    msr ttbr0_el1, x0
    msr ttbr1_el1, x1
    isb
    tlbi vmalle1
    dsb ish
    isb

    /* Turn on MMU (M), D-cache (C), I-cache (I); leave alignment check (A) off.
     * And let EL0 read CTR_EL0 and DCZID_EL0 (UCT) and run dc cvau and ic ivau
     * (UCI), which the register traps to EL1 until it is told otherwise: a
     * program that writes code and runs it, as tcc -run does, reads the cache
     * line sizes and clears the caches through them.  Linux sets both. */
    mrs x2, sctlr_el1
    orr x2, x2, #(1 << 0)
    orr x2, x2, #(1 << 2)
    orr x2, x2, #(1 << 12)
    orr x2, x2, #(1 << 15)
    orr x2, x2, #(1 << 26)
    bic x2, x2, #(1 << 1)
    msr sctlr_el1, x2
    isb

    /* Branch to high-half virtual address */
    ldr x2, =.Lhigh_entry
    br  x2

.Lhigh_entry:
    /* Set up high-half boot stack */
    ldr x1, =__boot_stack_top
    mov sp, x1

    /* Install high-half exception vector table */
    ldr x1, =exception_vectors
    msr vbar_el1, x1
    isb

    /* Zero .bss */
    ldr x1, =__bss_start
    ldr x2, =__bss_end
.Lbss_loop:
    cmp x1, x2
    b.hs .Lbss_done
    str xzr, [x1], #8
    b .Lbss_loop
.Lbss_done:

    /* Enter C kernel with (dtb_pa, load_pa, entry_el) */
    mov x0, x19
    mov x1, x20
    mov x2, x21
    bl kmain

.Lhalt:
    wfe
    b .Lhalt

/* Secondary CPU entry point (PSCI CPU_ON or spin-table) */
_secondary_entry:
    /* Derive CPU id from MPIDR_EL1 Aff0 (works for both PSCI and spin-table) */
    mrs x19, mpidr_el1
    and x19, x19, #0xFF

    /* Drop from EL2 to EL1 if started in EL2 */
    mrs x1, CurrentEL
    lsr x1, x1, #2
    and x1, x1, #3
    cmp x1, #2
    b.ne .Lsec_el1_entry

    mrs x1, midr_el1
    msr vpidr_el2, x1
    mrs x1, mpidr_el1
    msr vmpidr_el2, x1

    mov x1, #(1 << 31)
    msr hcr_el2, x1

    mov x1, #0x33FF
    msr cptr_el2, x1

    mov x1, #3
    msr cnthctl_el2, x1
    msr cntvoff_el2, xzr

    msr sctlr_el1, xzr

    mov x1, #0x3C5
    msr spsr_el2, x1
    adr x1, .Lsec_el1_entry
    msr elr_el2, x1
    eret

.Lsec_el1_entry:
    msr daifset, #0xF
    msr spsel, #1

    /* Enable FP/SIMD for EL1 and EL0 */
    mrs x1, cpacr_el1
    orr x1, x1, #(3 << 20)
    msr cpacr_el1, x1
    isb

    /* Reuse early_ttbr0_l1 and early_ttbr1_l1 already initialized by CPU 0 */
    adrp x0, early_ttbr0_l1
    add  x0, x0, :lo12:early_ttbr0_l1
    adrp x1, early_ttbr1_l1
    add  x1, x1, :lo12:early_ttbr1_l1

    ldr x2, =0x000000000000FF00
    msr mair_el1, x2

    ldr x2, =0x00000002B5193519
    msr tcr_el1, x2

    msr ttbr0_el1, x0
    msr ttbr1_el1, x1
    isb
    tlbi vmalle1
    dsb ish
    isb

    /* The same SCTLR_EL1 as CPU 0: MMU, caches, no alignment check, and
     * CTR_EL0, DCZID_EL0 and the cache maintenance open to EL0 */
    mrs x2, sctlr_el1
    orr x2, x2, #(1 << 0)
    orr x2, x2, #(1 << 2)
    orr x2, x2, #(1 << 12)
    orr x2, x2, #(1 << 15)
    orr x2, x2, #(1 << 26)
    bic x2, x2, #(1 << 1)
    msr sctlr_el1, x2
    isb

    ldr x2, =.Lsec_high_entry
    br  x2

.Lsec_high_entry:
    /* Load per-CPU boot/scheduler stack: __sec_stacks + (cpu_id + 1) * 16384 */
    ldr x1, =__sec_stacks
    add x2, x19, #1
    lsl x2, x2, #14
    add x1, x1, x2
    mov sp, x1

    /* Install high-half exception vector table */
    ldr x1, =exception_vectors
    msr vbar_el1, x1
    isb

    /* Enter C secondary CPU initialization with cpu_id in x0 */
    mov x0, x19
    bl smp_secondary_main
    b .Lhalt

.ltorg

.section .boot.pgtables, "aw", @nobits
.align 12
early_ttbr0_l1:
    .space 4096
.align 12
early_ttbr1_l1:
    .space 4096
#ifdef BOARD_APPLEVZ
.align 12
early_ttbr1_l2_1:
    .space 4096
#endif

.section .note.GNU-stack,"",@progbits
