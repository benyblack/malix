/* Moves, shifts and bit fields in every form the assembler reads: the
 * register moves with sp and the zero register, the immediates that GNU as
 * makes into one movz, movn or orr, the wide moves with their shifts, and
 * the aliases of ubfm and sbfm. */
.text
    mov x0, x1
    mov w2, w3
    mov x4, sp
    mov sp, x5
    mov x6, xzr
    mov w7, wzr
    mov x8, #0
    mov x9, #1
    mov x10, #65535
    mov x11, #65536
    mov x12, #0xffff0000
    mov x13, #-1
    mov x14, #-65536
    mov x15, #0x5555555555555555
    mov w16, #0xff00ff
    mov x17, #0x8000000000000000

    movz x0, #0xabcd
    movz w1, #0x1234, lsl #0
    movz x2, #0x1234, lsl #16
    movz x3, #0x1234, lsl #32
    movz x4, #0x1234, lsl #48
    movn x5, #0
    movn w6, #0xffff
    movn x7, #0x1234, lsl #16
    movk x8, #0x1234
    movk w9, #0x1234, lsl #16
    movk x10, #0xabcd, lsl #32
    movk x11, #0xabcd, lsl #48

    mvn x10, x11
    mvn w12, w13
    rev x14, x15
    rev w16, w17
    rev16 x0, x1
    rev16 w2, w3
    rev32 x4, x5
    clz x8, x9
    clz w10, w11
    rbit x12, x13
    rbit w14, w15

    lsl x16, x17, #3
    lsr w0, w1, #5
    asr x2, x3, #7
    ror w4, w5, #9
    lsl x6, x7, #63
    lsr w9, w10, #31
    lsl x6, x7, x8
    lsr w9, w10, w11
    asr x12, x13, x14
    ror w15, w16, w17

    ubfm x0, x1, #5, #9
    sbfm w2, w3, #7, #15
    bfm x4, x5, #3, #11
    ubfx x6, x7, #4, #8
    sbfx w8, w9, #2, #12
    ubfx x10, x11, #0, #1
    sbfx x12, x13, #0, #64
    ubfx w14, w15, #0, #32
    lsl x0, x1, #0
    lsr x2, x3, #0

    uxtb w14, w15
    uxth w0, w1
    sxtb w2, w3
    sxth w4, w5
    uxtw x6, w7
    sxtw x8, w9
    sxtb x10, w11
    sxth x12, w13
