/* The last file, and the boot code is in it.  Its sections come in an
 * order other than the script's patterns, so that the link's order shows:
 * .text.zzz before .text, and .text.boot after both.  Inside .data an
 * alignment opens a gap of a page, which the image carries. */
    .section .text.zzz
    .global zzz_start
zzz_start:
    nop
    .section .text
    .global last_end
    nop
last_end:
    .section .text.boot
    .global _start
    .global __reloc_code_end
_start:
    nop
__reloc_code_end:
    .section .rodata.cst16
    .align 16
    .quad 2
    .quad 3
    .section .rodata
last_ro:
    .asciz "last"
    .section .data
    .quad 4
    .align 12
    .global after_gap
after_gap:
    .quad 5
    .section .data.rel.local
    .quad last_ro
    .section .bss.zzz
    .space 7
    .section .bss
last_bss:
    .space 9
    .section .boot.pgtables, "aw", @nobits
    .align 12
    .space 8192
