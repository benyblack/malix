/* Arithmetic and logic: registers, the 12-bit immediates with their shift,
 * the shifted and extended registers, the stack pointer in the places it is
 * allowed, the logical immediates, the multiply family, and the conditional
 * operations with every condition. */
.text
    add x0, x1, x2
    add w3, w4, w5
    adds x6, x7, x8
    adds w9, w10, w11
    sub x12, x13, x14
    subs w15, w16, w17
    add x0, x1, #0
    add x0, x1, #1
    add x0, x1, #4095
    add w2, w3, #1, lsl #12
    adds x4, x5, #0xabc, lsl #12
    subs w6, w7, #0xfff, lsl #12
    sub x8, x9, #16
    cmp x0, x1
    cmp w2, w3
    cmp x4, #5
    cmn x5, x6
    cmn w7, #7
    cmn x8, #0xabc, lsl #12

    add x0, sp, #16
    sub sp, sp, #32
    adds x1, sp, #48
    cmp sp, #0

    add x8, x9, x10, lsl #3
    add w11, w12, w13, lsr #2
    adds x14, x15, x16, asr #4
    sub w17, w0, w1, lsl #1
    subs x2, x3, x4, lsr #31
    cmp x5, x6, asr #63
    cmn w7, w8, asr #3
    add x6, x7, w8, uxth
    add x9, x10, w11, uxtb
    add x12, x13, w14, sxtw #2
    add x15, x16, w17, sxtb #3
    adds x0, x1, w2, uxth #4
    subs x3, x4, w5, uxtw #1
    cmp x6, w7, sxtw
    cmn x8, w9, sxtb
    add x10, sp, w11, uxtw #3
    add x10, sp, x11
    add x10, sp, x11, lsl #3
    add sp, x1, x2
    add sp, x1, x2, lsl #2
    sub x2, x3, x4, lsr #31

    and x0, x1, x2
    and w3, w4, w5
    ands x6, x7, x8
    ands w9, w10, w11
    orr x12, x13, x14
    orr w15, w16, w17
    eor x0, x1, x2
    eor w3, w4, w5
    bic x6, x7, x8
    bic w9, w10, w11
    bics x12, x13, x14
    bics w15, w16, w17
    orn x0, x1, x2
    orn w3, w4, w5
    eon x6, x7, x8
    eon w9, w10, w11
    and x6, x7, #0xff
    and x8, x9, #0xffff0000ffff
    orr w10, w11, #0xf0f0f0f0
    eor x12, x13, #0x8000000000000000
    ands w14, w15, #0x1
    orr x16, x17, #0x00000000ffffffff
    tst x0, x1
    tst w2, w3
    tst x4, #0xff
    tst w5, #0x80000000

    mul x0, x1, x2
    mul w3, w4, w5
    mneg x6, x7, x8
    mneg w9, w10, w11
    madd x12, x13, x14, x15
    madd w0, w1, w2, w3
    msub x4, x5, x6, x7
    msub w8, w9, w10, w11
    smull x12, w13, w14
    umull x15, w16, w17
    smnegl x0, w1, w2
    smaddl x3, w4, w5, x6
    umaddl x7, w8, w9, x10
    smsubl x11, w12, w13, x14
    umsubl x15, w16, w17, x0
    smulh x1, x2, x3
    umulh x4, x5, x6
    sdiv x7, x8, x9
    sdiv w10, w11, w12
    udiv x13, x14, x15
    udiv w16, w17, w0

    csel x1, x2, x3, eq
    csel w4, w5, w6, ne
    csinc x7, x8, x9, cs
    csinc w10, w11, w12, hs
    csinc x13, x14, x15, cc
    csinv x16, x17, x0, lo
    csinv w1, w2, w3, mi
    csneg x4, x5, x6, pl
    csneg w7, w8, w9, vs
    csinc x10, x11, x12, vc
    csinv x13, x14, x15, hi
    csel w16, w17, w0, ls
    csel x1, x2, x3, ge
    csel w4, w5, w6, lt
    csel x7, x8, x9, gt
    csel w10, w11, w12, le
    csel x13, x14, x15, al
    csel w16, w17, w0, nv
    cset x1, eq
    cset w2, ne
    cset x3, cs
    cset w4, hs
    cset x5, cc
    cset w6, lo
    cset x7, mi
    cset w8, pl
    cset x9, vs
    cset w10, vc
    cset x11, hi
    cset w12, ls
    cset x13, ge
    cset w14, lt
    cset x15, gt
    cset w16, le
    cinc x1, x2, eq
    cinc w3, w4, ne
    cinv x5, x6, cs
    cinv w7, w8, hs
    cneg x9, x10, cc
    cneg w11, w12, lo
