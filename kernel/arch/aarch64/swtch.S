.arch armv8-a+fp+simd
.section .text
.global swtch
.global forkret_tramp
.global fp_save
.global fp_restore
.global sigtramp_code
.global sigtramp_code_end

/* void swtch(struct context *old_ctx, struct context *new_ctx) */
swtch:
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x2, sp
    str x2, [x0, #96]

    ldp x19, x20, [x1, #0]
    ldp x21, x22, [x1, #16]
    ldp x23, x24, [x1, #32]
    ldp x25, x26, [x1, #48]
    ldp x27, x28, [x1, #64]
    ldp x29, x30, [x1, #80]
    ldr x2, [x1, #96]
    mov sp, x2

    ret

/* First-entry trampoline for newly spawned/forked processes:
 * releases proc_lock held across swtch(), then returns to EL0 via trapret. */
forkret_tramp:
    bl forkret_c
    b trapret

/* void fp_save(struct fp_state *st) */
fp_save:
    stp q0,  q1,  [x0, #0]
    stp q2,  q3,  [x0, #32]
    stp q4,  q5,  [x0, #64]
    stp q6,  q7,  [x0, #96]
    stp q8,  q9,  [x0, #128]
    stp q10, q11, [x0, #160]
    stp q12, q13, [x0, #192]
    stp q14, q15, [x0, #224]
    stp q16, q17, [x0, #256]
    stp q18, q19, [x0, #288]
    stp q20, q21, [x0, #320]
    stp q22, q23, [x0, #352]
    stp q24, q25, [x0, #384]
    stp q26, q27, [x0, #416]
    stp q28, q29, [x0, #448]
    stp q30, q31, [x0, #480]
    mrs x1, fpcr
    mrs x2, fpsr
    mrs x3, tpidr_el0
    add x0, x0, #512
    stp x1, x2, [x0, #0]
    str x3, [x0, #16]
    ret

/* void fp_restore(const struct fp_state *st) */
fp_restore:
    ldp q0,  q1,  [x0, #0]
    ldp q2,  q3,  [x0, #32]
    ldp q4,  q5,  [x0, #64]
    ldp q6,  q7,  [x0, #96]
    ldp q8,  q9,  [x0, #128]
    ldp q10, q11, [x0, #160]
    ldp q12, q13, [x0, #192]
    ldp q14, q15, [x0, #224]
    ldp q16, q17, [x0, #256]
    ldp q18, q19, [x0, #288]
    ldp q20, q21, [x0, #320]
    ldp q22, q23, [x0, #352]
    ldp q24, q25, [x0, #384]
    ldp q26, q27, [x0, #416]
    ldp q28, q29, [x0, #448]
    ldp q30, q31, [x0, #480]
    add x0, x0, #512
    ldp x1, x2, [x0, #0]
    ldr x3, [x0, #16]
    msr fpcr, x1
    msr fpsr, x2
    msr tpidr_el0, x3
    ret

/* EL0 signal return trampoline copied into USER_SIGTRAMP_VA */
.align 2
sigtramp_code:
    mov x8, #27   /* SYS_SIGRETURN */
    svc #0
sigtramp_code_end:

.section .note.GNU-stack,"",@progbits
