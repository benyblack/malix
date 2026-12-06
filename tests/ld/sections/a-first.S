/* Three files, and what their sections come to.  This one is plain: one
 * section of each kind, with a symbol where each ends */
    .text
    .global first_end
    nop
    nop
first_end:
    .section .rodata
    .asciz "first"
    .section .data
    .quad 1
    .section .bss
    .space 5
