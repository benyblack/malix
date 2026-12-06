/* The last file: what the others name */
    .text
    .global far_text
    .global far_data
    .global far_ro
    .global far_bss
    .global abs_value
far_text:
    ret
    .section .rodata
far_ro:
    .quad 0x1122334455667788
    .section .data
far_data:
    .quad 0
    .section .bss
far_bss:
    .space 32
    .set abs_value, 0x1234
