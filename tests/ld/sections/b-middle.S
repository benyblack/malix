/* The file in the middle: its .text has to be aligned to 64, and its .bss
 * to 4096 */
    .text
    .global middle_text
    .align 6
middle_text:
    ret
    .section .bss
    .align 12
    .global middle_bss
middle_bss:
    .space 8192
