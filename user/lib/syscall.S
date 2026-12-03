.section .text
.global __malix_syscall

/* int64_t __malix_syscall(uint64_t num, uint64_t a0, ..., uint64_t a5)
 * Variadic for call-site compatibility: not-passed arguments leave the
 * corresponding registers undefined (callers must not rely on them). */
__malix_syscall:
    mov x8, x0
    mov x0, x1
    mov x1, x2
    mov x2, x3
    mov x3, x4
    mov x4, x5
    mov x5, x6
    svc #0
    ret

.section .note.GNU-stack,"",@progbits
