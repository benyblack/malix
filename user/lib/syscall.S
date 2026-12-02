.section .text
.global __malix_syscall

/* int64_t __malix_syscall(uint64_t num, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) */
__malix_syscall:
    mov x8, x0
    mov x0, x1
    mov x1, x2
    mov x2, x3
    mov x3, x4
    svc #0
    ret

.section .note.GNU-stack,"",@progbits
