/* A file that names what another defines, in every form the assembly has:
 * a branch, a call, a conditional branch, a compare-and-branch and a
 * test-and-branch; an address by page and by its low 12 bits; adr, which
 * counts bytes from an address of its own that is not on a page edge; a
 * literal that loads each kind of symbol, the symbols the link itself
 * defines among them; the accesses of each size; and words of data. */
    .text
    .space 0x123
    .align 2
    adr x0, far_text
    adrp x1, far_text
    add x1, x1, :lo12:far_text
    bl far_text
    b far_text
    b.eq far_text
    cbz x2, far_text
    cbnz x2, far_text
    tbz w2, #3, far_text
    adr x3, far_ro
    adrp x4, far_ro
    add x4, x4, :lo12:far_ro
    ldr x5, far_ro
    ldr w8, far_data
    str w8, [x4, :lo12:far_bss]
    ldrb w6, [x4, :lo12:far_data]
    ldrh w7, [x4, :lo12:far_data]
    ldrsw x9, [x4, :lo12:far_data]
    ldr x10, =far_text
    ldr x11, =far_bss + 16
    ldr x12, =abs_value
    ldr x13, =_start_phys
    ldr x14, =__image_size
    .quad far_text
    .quad far_data + 8
    .quad far_bss
    .quad abs_value
    .quad __kernel_start
    .quad __kernel_end
    .quad __progbits_size
    .quad __boot_stack_top
    .word far_text - .
    .word far_ro - . + 4
    b own_global
own_global:
    nop
