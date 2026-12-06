/* The directives, and the preprocessor before them: #include, #define,
 * #if and __ASSEMBLER__ work on an assembly file as on C; SWAP comes from
 * the command line; .equ, .set and "name = value" make constants; .type
 * and .size mark the symbols of functions; .macro makes what Malix's own
 * files make of it. */
#include "defs.h"

    .section .rodata
msg:
    .ascii "abc"
    .asciz "de\0f"
    .string "ghi"
    .ascii ""
    .byte 1, 2, 3, -1, 'A', 'B'
    .hword 0x1234, 65535
    .short -2
    .word 0xdeadbeef
    .long 100000
    .int -7
    .quad 0x123456789abcdef0
    .xword -1
    .balign 8, 0xff
    .word VERSION
#if SWAP
    .byte 1
#else
    .byte 2
#endif
#ifdef __ASSEMBLER__
    .byte 3
#endif
    .equ konst, 42
konst2 = konst + 1
    .set konst, 43
    .word konst, konst2
    .p2align 3, 0
    .space 12, 0x5a
    .zero 4
    .skip 3, 1
    .balign 16
last_data:
    .type msg, %object
    .size msg, last_data - msg

    .text
    ENTRY(first)
    add x0, x1, #CONST
    movk x0, #VERSION, lsl #16
    .size first, .-first

    ENTRY(second)
    nop
    b third
    .size second, third - second

    .type third, @function
third:
    mov x0, #0
    ret
    .size third, . - third
    .type fourth, function
fourth:
    ldr x1, =BYTES
    ret
    .size fourth, 12

/* .macro: the parameters by name, one macro inside another */
    .macro saveregs r1, r2
    stp \r1, \r2, [sp, #-16]!
    .endm
    .macro outer a
    saveregs \a, x25
    nop
    .endm
    saveregs x19, x20
    saveregs x21, x22
    outer x29
