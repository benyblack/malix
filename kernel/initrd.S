.section .rodata
.align 8
.global __initrd_start
.global __initrd_end

__initrd_start:
    .incbin "initrd.tar"
__initrd_end:

.section .note.GNU-stack,"",@progbits
