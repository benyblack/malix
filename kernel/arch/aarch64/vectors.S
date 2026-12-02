.section .text

.macro VECTOR_ENTRY label
    .align 7
    b \label
.endm

.macro SAVE_CONTEXT
    sub sp, sp, #272
    stp x0,  x1,  [sp, #0]
    stp x2,  x3,  [sp, #16]
    stp x4,  x5,  [sp, #32]
    stp x6,  x7,  [sp, #48]
    stp x8,  x9,  [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    mrs x0, sp_el0
    mrs x1, elr_el1
    mrs x2, spsr_el1
    stp x30, x0,  [sp, #240]
    stp x1,  x2,  [sp, #256]
.endm

/* Must be 2 KiB aligned for VBAR_EL1 */
.align 11
.global exception_vectors
exception_vectors:
    /* Current EL with SP0 */
    VECTOR_ENTRY vec_unhandled_0
    VECTOR_ENTRY vec_unhandled_1
    VECTOR_ENTRY vec_unhandled_2
    VECTOR_ENTRY vec_unhandled_3

    /* Current EL with SPx */
    VECTOR_ENTRY el1h_sync
    VECTOR_ENTRY el1h_irq
    VECTOR_ENTRY vec_unhandled_6
    VECTOR_ENTRY vec_unhandled_7

    /* Lower EL using AArch64 */
    VECTOR_ENTRY el0_sync
    VECTOR_ENTRY el0_irq
    VECTOR_ENTRY vec_unhandled_10
    VECTOR_ENTRY vec_unhandled_11

    /* Lower EL using AArch32 */
    VECTOR_ENTRY vec_unhandled_12
    VECTOR_ENTRY vec_unhandled_13
    VECTOR_ENTRY vec_unhandled_14
    VECTOR_ENTRY vec_unhandled_15

el1h_sync:
    SAVE_CONTEXT
    mov x0, sp
    mrs x1, esr_el1
    mrs x2, far_el1
    mov x3, #0
    bl trap_sync_handler
    b trapret

el1h_irq:
    SAVE_CONTEXT
    mov x0, sp
    mov x1, #0
    bl trap_irq_handler
    b trapret

el0_sync:
    SAVE_CONTEXT
    mov x0, sp
    mrs x1, esr_el1
    mrs x2, far_el1
    mov x3, #1
    bl trap_sync_handler
    b trapret

el0_irq:
    SAVE_CONTEXT
    mov x0, sp
    mov x1, #1
    bl trap_irq_handler
    b trapret

.macro UNHANDLED_STUB id
vec_unhandled_\id:
    SAVE_CONTEXT
    mov x0, sp
    mov x1, #\id
    mrs x2, esr_el1
    mrs x3, far_el1
    bl trap_unhandled
    b .
.endm

UNHANDLED_STUB 0
UNHANDLED_STUB 1
UNHANDLED_STUB 2
UNHANDLED_STUB 3
UNHANDLED_STUB 6
UNHANDLED_STUB 7
UNHANDLED_STUB 10
UNHANDLED_STUB 11
UNHANDLED_STUB 12
UNHANDLED_STUB 13
UNHANDLED_STUB 14
UNHANDLED_STUB 15

.global trapret
trapret:
    msr daifset, #2
    ldp x1,  x2,  [sp, #256]
    ldp x30, x0,  [sp, #240]
    msr sp_el0,   x0
    msr elr_el1,  x1
    msr spsr_el1, x2
    ldp x28, x29, [sp, #224]
    ldp x26, x27, [sp, #208]
    ldp x24, x25, [sp, #192]
    ldp x22, x23, [sp, #176]
    ldp x20, x21, [sp, #160]
    ldp x18, x19, [sp, #144]
    ldp x16, x17, [sp, #128]
    ldp x14, x15, [sp, #112]
    ldp x12, x13, [sp, #96]
    ldp x10, x11, [sp, #80]
    ldp x8,  x9,  [sp, #64]
    ldp x6,  x7,  [sp, #48]
    ldp x4,  x5,  [sp, #32]
    ldp x2,  x3,  [sp, #16]
    ldp x0,  x1,  [sp, #0]
    add sp, sp, #272
    eret

.section .note.GNU-stack,"",@progbits
