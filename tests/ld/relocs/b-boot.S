/* The boot code, in the file after the one that uses it: the link puts
 * .text.boot before every other .text, wherever the file that holds it is */
    .section .text.boot
    .global _start
    .global __reloc_code_end
_start:
    nop
    ldr x0, =__boot_stack_top
    mov sp, x0
    ldr x1, =__bss_start
    ldr x2, =__bss_end
    b far_text
__reloc_code_end:
