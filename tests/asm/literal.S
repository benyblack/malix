/* The literal pool of a section: "ldr x, =value" loads from an entry the
 * section holds at its end or at .ltorg, 8-byte aligned; two loads of one
 * value share an entry while the pool is open; a constant needs no
 * relocation and a symbol does; ".ltorg" empties the pool and the next
 * loads open a new one. */
.text
    ldr x0, =0
    ldr x1, =0xffffffffffffffff
    ldr x2, =0x12345678
    ldr x3, =0x12345678
    ldr x4, =sym
    ldr x5, =sym+8
    ldr x6, =sym
    ldr x7, =other
    nop
    .ltorg
    ldr x7, =0x10000
    ldr x8, =sym+8
    nop
    ldr x9, =0x10000
    ldr x10, =0x10001
    adr x11, sym

    .section .text.more
    ldr x12, =0x10000
    ldr x13, =other + 4

    .data
    .quad 0
sym:
    .quad 0
other:
    .quad 0
