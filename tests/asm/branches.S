/* Branches: every condition, the compare-and-branch and test-and-bit forms
 * on x and w registers, the numeric labels both ways, a named local label,
 * a global that the file defines (which still gets a relocation, as GNU as
 * gives one), the register branches, and adr of a label. */
    .globl ext_target
    .text
start:
    b forward
    bl forward
    b.eq forward
    b.ne forward
    b.cs forward
    b.hs forward
    b.cc forward
    b.lo forward
    b.mi forward
    b.pl forward
    b.vs forward
    b.vc forward
    b.hi forward
    b.ls forward
    b.ge forward
    b.lt forward
    b.gt forward
    b.le forward
    b.al forward

    cbz x0, forward
    cbnz x1, forward
    cbz w2, forward
    cbnz w3, forward
    tbz x4, #0, forward
    tbz x5, #31, forward
    tbnz x6, #32, forward
    tbnz x7, #63, forward
    tbz w8, #15, forward
    tbnz w9, #1, forward

    b 1f
1:  b 1b
    b 2f
2:  cbz x10, 2b
    b .Llocal
.Llocal:
    b .Llocal

    b ext_target
    bl ext_target
    bl start
    cbz x11, ext_target
    b.eq ext_target
    cbz x12, start
    tbnz x13, #7, start

    adr x12, forward
    adr x13, start
    br x14
    blr x15
    ret
    ret x16
    eret
    drps
forward:
    nop
