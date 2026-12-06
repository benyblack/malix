.arch armv8-a+fp+simd
.section .text
.global psci_smc
.global psci_hvc
.global semihost_call

/* The PSCI conduits and the semihosting call: one instruction each, since
 * the function code and its three arguments come in x0..x3, where the C
 * ABI passes them too, and the result is in x0.  What the conduit changes
 * beyond x0 is x1..x17, which a C function may change as well.
 *
 * int64_t psci_smc(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3) */
psci_smc:
    smc #0
    ret

/* int64_t psci_hvc(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3) */
psci_hvc:
    hvc #0
    ret

/* int64_t semihost_call(uint64_t op, uint64_t param_block) */
semihost_call:
    hlt #0xF000
    ret
