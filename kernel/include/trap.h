#ifndef MALIX_TRAP_H
#define MALIX_TRAP_H

#include <malix/types.h>

/* Must match SAVE_CONTEXT / RESTORE_CONTEXT layout in arch/aarch64/vectors.S */
struct trap_frame {
    uint64_t x[31];     /* offsets 0..240 */
    uint64_t sp_el0;    /* offset 248 */
    uint64_t elr_el1;   /* offset 256 */
    uint64_t spsr_el1;  /* offset 264 */
};                      /* 272 bytes (16-byte aligned) */

extern void trapret(void);

void trap_sync_handler(struct trap_frame *tf, uint64_t esr, uint64_t far, uint64_t from_el0);
void trap_irq_handler(struct trap_frame *tf, uint64_t from_el0);
void trap_unhandled(struct trap_frame *tf, uint64_t kind, uint64_t esr, uint64_t far);

#endif /* MALIX_TRAP_H */
