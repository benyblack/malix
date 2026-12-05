/* The system instructions: system registers by name in both spellings and
 * in the generic S<op0>_<op1>_C<CRn>_C<CRm>_<op2> form, the three PSTATE
 * registers that take a mask, the barriers of each domain, the hints, the
 * TLB and cache operations, and the exceptions. */
.text
    mrs x0, cntfrq_el0
    mrs x1, cntpct_el0
    mrs x2, cntp_ctl_el0
    mrs x3, cntp_cval_el0
    mrs x4, cntp_tval_el0
    mrs x5, cntv_ctl_el0
    mrs x6, cntv_cval_el0
    mrs x7, cntv_tval_el0
    mrs x8, cntvct_el0
    mrs x9, cntkctl_el1
    mrs x10, mpidr_el1
    mrs x11, midr_el1
    mrs x12, vmpidr_el2
    mrs x13, vpidr_el2
    mrs x14, currentel
    mrs x15, daif
    mrs x16, nzcv
    mrs x17, tpidr_el0
    mrs x0, tpidr_el1
    mrs x1, tpidr_el2
    mrs x2, tpidr_el3
    mrs x3, tpidrro_el0
    mrs x4, ctr_el0
    mrs x5, dczid_el0
    mrs x6, ccsidr_el1
    mrs x7, clidr_el1
    mrs x8, csselr_el1
    mrs x9, fpcr
    mrs x10, fpsr
    mrs x11, actlr_el1
    mrs x12, amair_el1
    mrs x13, contextidr_el1
    mrs x14, cpacr_el1
    mrs x15, elr_el1
    mrs x16, esr_el1
    mrs x17, far_el1
    mrs x0, hcr_el2
    mrs x1, mair_el1
    mrs x2, par_el1
    mrs x3, scr_el3
    mrs x4, sctlr_el1
    mrs x5, sctlr_el2
    mrs x6, sp_el0
    mrs x7, spsr_el1
    mrs x8, spsr_el2
    mrs x9, spsr_el3
    mrs x10, spsr_fiq
    mrs x11, spsr_irq
    mrs x12, tcr_el1
    mrs x13, ttbr0_el1
    mrs x14, ttbr1_el1
    mrs x15, vbar_el1
    mrs x16, id_aa64pfr0_el1
    mrs x17, id_aa64mmfr0_el1
    mrs x0, cnthctl_el2
    mrs x1, cntvoff_el2
    mrs x2, cptr_el2
    mrs x3, elr_el2
    mrs x4, esr_el2
    mrs x5, elr_el3

    mrs x6, S3_0_C0_C0_0
    mrs x7, s3_0_c12_c12_5
    mrs x8, S3_0_C12_C11_5
    mrs x9, S3_0_C12_C12_0
    mrs x10, S3_0_C4_C6_0
    mrs x11, s3_0_c12_c12_3
    mrs x12, S3_0_C12_C12_4
    mrs x13, S3_0_C12_C12_7
    mrs x14, S3_0_C12_C12_1

    msr cntp_tval_el0, x8
    msr cntp_cval_el0, x9
    msr cntp_ctl_el0, x10
    msr cntv_tval_el0, x11
    msr cntv_cval_el0, x12
    msr cntv_ctl_el0, x13
    msr cntkctl_el1, x14
    msr S3_0_C12_C12_5, x11
    msr S3_0_C12_C11_5, x12
    msr s3_0_c4_c6_0, x13
    msr s3_0_c12_c12_3, x14
    msr tpidr_el0, x15
    msr tpidr_el1, x16
    msr tpidrro_el0, x17
    msr daif, x0
    msr nzcv, x1
    msr fpcr, x2
    msr fpsr, x3
    msr sctlr_el1, x4
    msr vbar_el1, x5
    msr ttbr0_el1, x6
    msr ttbr1_el1, x7
    msr tcr_el1, x8
    msr mair_el1, x9
    msr actlr_el1, x10
    msr contextidr_el1, x11
    msr cpacr_el1, x12
    msr amair_el1, x13
    msr elr_el1, x14
    msr spsr_el1, x15
    msr csselr_el1, x16
    msr daifset, #3
    msr daifclr, #15
    msr daifset, #1
    msr daifclr, #2
    msr spsel, #1
    msr spsel, #0

    dsb sy
    dsb ish
    dsb ishst
    dsb ishld
    dsb osh
    dsb oshst
    dsb oshld
    dsb nsh
    dsb nshst
    dsb nshld
    dsb ld
    dmb sy
    dmb ish
    dmb ishst
    dmb ishld
    dmb osh
    dmb oshst
    dmb oshld
    dmb nsh
    dmb nshst
    dmb nshld
    dmb ld
    isb
    isb sy

    nop
    yield
    wfe
    wfi
    sev
    sevl
    esb
    csdb
    psb csync
    tsb csync

    tlbi vmalle1
    tlbi vmalle1is
    tlbi vae1, x0
    tlbi vae1is, x1
    tlbi vale1, x2
    tlbi vale1is, x3
    tlbi alle1
    tlbi alle1is
    tlbi vae2, x6
    tlbi vae2is, x7
    tlbi vale2, x8
    tlbi vale2is, x9
    tlbi alle2
    tlbi alle2is
    tlbi vmalls12e1
    tlbi vae3, x13
    tlbi vae3is, x14
    tlbi vale3, x15
    tlbi vale3is, x16
    tlbi alle3
    tlbi alle3is
    ic iallu
    ic ialluis
    ic ivau, x1
    dc zva, x2
    dc cvac, x3
    dc cvau, x4
    dc civac, x5
    dc isw, x7
    dc csw, x8
    dc cisw, x9

    svc #0
    svc #0x1234
    svc #0xffff
    hvc #0
    hvc #0xffff
    smc #0
    smc #0x8000
    brk #0
    brk #0xf000
    brk #0xffff
    hlt #0xf000
    hlt #0

    .inst 0xd503201f
    .inst 0xd503201f, 0xd4200000
    .inst 0x14000000
