/* Nothing but the boot code: every other section is empty, and there are
 * no boot page tables; the stacks come right after .bss */
    .section .text.boot
    .global _start
    .global __reloc_code_end
_start:
    wfe
__reloc_code_end:
