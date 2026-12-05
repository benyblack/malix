/* Loads and stores in every addressing form: the unsigned offset up to its
 * limit and negative (which is the unscaled form), the pre- and
 * post-index, a register offset with an extend or a shift, the stack
 * pointer as the base, pairs with all three index kinds, the ordered
 * accesses of each size, the literal pool through "ldr x, =value", and
 * the page of a symbol with the low 12 bits that go with each access. */
.text
    ldr x0, [x1]
    ldr x2, [x3, #8]
    ldr x4, [x5, #32760]
    ldr w6, [x7, #4]
    str x8, [x9, #16]
    str w10, [x11]
    ldrb w12, [x13]
    strb w14, [x15, #1]
    ldrh w16, [x17, #2]
    strh w0, [x1, #6]
    ldrsb w2, [x3]
    ldrsb x4, [x5]
    ldrsh w6, [x7]
    ldrsh x8, [x9]
    ldrsw x10, [x11]
    ldr x12, [x13, #-8]
    str x14, [x15, #-16]
    ldrb w0, [x1, #-1]
    strh w2, [x3, #-2]

    ldur x0, [x1, #-24]
    stur w2, [x3, #12]
    ldurb w4, [x5, #-1]
    sturh w6, [x7, #-2]
    ldr x8, [x9], #16
    str w10, [x11], #4
    ldrb w12, [x13], #1
    ldr x14, [x0], #-8
    str x1, [x2, #8]!
    ldr w3, [x4, #-4]!
    ldrh w5, [x6, #2]!

    ldr x7, [x8, x9]
    str w10, [x11, x12]
    ldrb w13, [x14, x15]
    ldr x16, [x17, w0, uxtw #3]
    str x1, [x2, x3, lsl #3]
    ldr x4, [x5, w6, sxtw]
    ldr x7, [x8, x9, lsl #3]
    ldr x10, [x11, x12, sxtx]
    ldrsw x13, [x14, w15, sxtw #2]
    ldr x0, [x1, x2, lsl #0]
    ldr x0, [x1, x2, sxtx]
    ldr x0, [x1, x2, sxtx #3]
    ldr x0, [x1, x2, sxtx #0]
    ldr x0, [x1, w2, uxtw #0]
    ldr w3, [x4, w5, uxtw]
    ldrh w6, [x7, w8, uxtw #1]
    str x9, [x10, w11, sxtw]
    ldrsb w12, [x13, w14, uxtw]
    ldrsh w15, [x16, w17, uxtw]

    ldr x7, [sp, #16]
    str x8, [sp, #-16]!
    ldr x9, [sp], #16
    stur x10, [sp, #-8]

    ldp x11, x12, [x13]
    ldp x14, x15, [x16, #16]
    stp w0, w1, [x2]
    stp x3, x4, [x5, #-32]!
    ldp w6, w7, [x8], #8
    ldp x9, x10, [sp, #8]
    stp x11, x12, [sp, #-16]!

    ldxr x13, [x14]
    ldxr w15, [x16]
    ldaxr x17, [x0]
    ldaxrb w1, [x2]
    ldaxrh w3, [x4]
    stxr w5, x6, [x7]
    stlxr w8, x9, [x10]
    stxrb w11, w12, [x13]
    stxrh w14, w15, [x16]
    stlxrb w17, w0, [x1]
    stlxrh w2, w3, [x4]
    ldar x5, [x6]
    ldarb w7, [x8]
    ldarh w9, [x10]
    stlr x11, [x12]
    stlrb w13, [x14]
    stlrh w15, [x16]

    ldr x0, =0x123456789abcdef0
    ldr x1, =table
    ldr x2, table
    adr x3, table
    adrp x4, table
    add x5, x4, :lo12:table
    ldr x6, [x4, :lo12:table]
    ldrb w7, [x4, :lo12:table]
    ldrh w8, [x4, :lo12:table]
    ldrsw x9, [x4, :lo12:table]
    ldr w10, [x4, :lo12:table]
    str x11, [x4, :lo12:table]
    strb w12, [x4, :lo12:table]
    strh w13, [x4, :lo12:table]
    ldr x14, =0x100000000
    .ltorg
table:
    .quad 0
