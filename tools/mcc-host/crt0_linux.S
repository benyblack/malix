# Linux AArch64 _start for running mcc-linked binaries natively in the
# container during development (the shipped Malix crt0 passes argc/argv in
# x0/x1; Linux passes them on the stack).
    .global _start
    .text
_start:
    ldr     x0, [sp]        /* argc */
    add     x1, sp, 8       /* argv */
    mov     x29, #0
    mov     x30, #0
    bl      main
    mov     x8, #94         /* __NR_exit_group */
    svc     #0
1:
    b       1b

    .section .note.GNU-stack,"",@progbits
