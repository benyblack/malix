/* Words and instructions that name a symbol nothing in the file defines:
 * each becomes a relocation, of the type the place needs, against the
 * symbol with the expression's constant as the addend. */
    .text
    adrp x0, ext_sym
    add x0, x0, :lo12:ext_sym
    adr x1, ext_sym
    ldr x2, ext_sym
    b ext_sym
    bl ext_sym
    b.eq ext_sym
    cbz x3, ext_sym
    tbz x4, #5, ext_sym
    ldr x5, [x6, :lo12:ext_sym]
    ldrb w7, [x6, :lo12:ext_sym]
    ldrh w8, [x6, :lo12:ext_sym]
    ldrsw x9, [x6, :lo12:ext_sym]
    ldr w10, [x6, :lo12:ext_sym]
    str x11, [x6, :lo12:ext_sym]
    strb w12, [x6, :lo12:ext_sym]
    strh w13, [x6, :lo12:ext_sym]
    str w14, [x6, :lo12:ext_sym]
    adrp x14, ext_sym + 8
    add x15, x15, :lo12:ext_sym + 4
    b ext_other + 4

    .data
    .quad ext_sym
    .quad ext_sym + 16
    .quad ext_sym - 8
    .word ext_sym
    .word ext_sym - 4
    .short ext_sym
    .short ext_sym + 2
