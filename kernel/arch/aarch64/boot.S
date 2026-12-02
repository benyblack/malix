.section .text.boot
.global _start
.global _secondary_entry

_start:
    /* Save DTB physical pointer passed by QEMU in x0 */
    mov x19, x0

    /* Park secondary CPUs */
    mrs x1, mpidr_el1
    and x1, x1, #0xFF
    cbnz x1, .Lhalt

    /* Drop from EL2 to EL1 if booted in EL2 */
    mrs x1, CurrentEL
    lsr x1, x1, #2
    and x1, x1, #3
    cmp x1, #2
    b.ne .Lel1_entry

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

    /* Early identity map in TTBR0: L1[1] -> PA 0x40000000 (1 GiB Normal WB RAM) */
    mov x4, #0x40000000
    orr x5, x4, x3
    str x5, [x0, #(1 * 8)]

    /* High-half kernel direct map in TTBR1:
     * L1[0]: 0xFFFFFF80_00000000 -> PA 0x00000000 (1 GiB Device MMIO)
     * L1[1]: 0xFFFFFF80_40000000 -> PA 0x40000000 (1 GiB Normal WB RAM)
     * L1[2]: 0xFFFFFF80_80000000 -> PA 0x80000000 (1 GiB Normal WB RAM)
     * L1[3]: 0xFFFFFF80_C0000000 -> PA 0xC0000000 (1 GiB Device MMIO)
     */
    str x2, [x1, #(0 * 8)]
    str x5, [x1, #(1 * 8)]
    mov x4, #0x80000000
    orr x5, x4, x3
    str x5, [x1, #(2 * 8)]
    mov x4, #0xC0000000
    orr x5, x4, x2
    str x5, [x1, #(3 * 8)]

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

    /* Turn on MMU (M), D-cache (C), I-cache (I); leave alignment check (A) off */
    mrs x2, sctlr_el1
    orr x2, x2, #(1 << 0)
    orr x2, x2, #(1 << 2)
    orr x2, x2, #(1 << 12)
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

    /* Enter C kernel with DTB physical pointer in x0 */
    mov x0, x19
    bl kmain

.Lhalt:
    wfe
    b .Lhalt

/* Secondary CPU entry point invoked by PSCI CPU_ON with cpu_id in x0 */
_secondary_entry:
    /* Save cpu_id (context_id) in callee-saved x19 */
    mov x19, x0

    /* Drop from EL2 to EL1 if started in EL2 */
    mrs x1, CurrentEL
    lsr x1, x1, #2
    and x1, x1, #3
    cmp x1, #2
    b.ne .Lsec_el1_entry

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

    mrs x2, sctlr_el1
    orr x2, x2, #(1 << 0)
    orr x2, x2, #(1 << 2)
    orr x2, x2, #(1 << 12)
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

.section .note.GNU-stack,"",@progbits
