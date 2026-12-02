.section .text.start
.global _start

_start:
    mov x29, #0
    mov x30, #0
    bl main
    bl exit
1:
    b 1b

.section .note.GNU-stack,"",@progbits
