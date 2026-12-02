.section .text.boot
.global _start

_start:
    /* Save DTB pointer passed by QEMU in x0 */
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

    /* Set up boot stack */
    ldr x1, =__boot_stack_top
    mov sp, x1

    /* Zero .bss */
    ldr x1, =__bss_start
    ldr x2, =__bss_end
.Lbss_loop:
    cmp x1, x2
    b.hs .Lbss_done
    str xzr, [x1], #8
    b .Lbss_loop
.Lbss_done:

    /* Install exception vector table */
    ldr x1, =exception_vectors
    msr vbar_el1, x1
    isb

    /* Enter C kernel with DTB pointer in x0 */
    mov x0, x19
    bl kmain

.Lhalt:
    wfe
    b .Lhalt

.section .note.GNU-stack,"",@progbits
