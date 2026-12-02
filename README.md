# Malix

A super minimal, Unix/Linux-like operating system kernel and userland written from scratch in **C** and **AArch64 assembly**, targeting QEMU's `virt` ARM64 machine.

## Architecture

- **Kernel (EL1)**:
  - Boot and EL2-to-EL1 drop (`kernel/arch/aarch64/boot.S`)
  - 2 KiB-aligned exception vectors and trap handling (`kernel/arch/aarch64/vectors.S`, `kernel/trap.c`)
  - Stage-1 4 KiB MMU paging with per-process isolated EL0 virtual address spaces (`kernel/arch/aarch64/mmu.c`)
  - 4 KiB physical page allocator (`kernel/mm.c`)
  - PL011 UART0 with IRQ-driven RX ring buffer (`kernel/drivers/uart.c`)
  - GICv2 interrupt controller and 100 Hz ARM Generic Timer (`kernel/drivers/gic.c`, `kernel/drivers/timer.c`)
  - Preemptive round-robin scheduler with `fork`, `exec`, `waitpid`, `exit`, `sleep`, and `yield` (`kernel/proc.c`, `kernel/arch/aarch64/swtch.S`)
  - ELF64 loader (`kernel/elf.c`)
  - In-memory hierarchical filesystem unpacked from an embedded USTAR `tar` initrd, plus `/dev/console` and pipes (`kernel/fs.c`)
  - Linux-style `svc #0` syscall ABI (`kernel/syscall.c`)
  - PSCI `SYSTEM_OFF` and `SYSTEM_RESET` via `hvc #0` (`kernel/arch/aarch64/psci.c`)
- **Userland (EL0)**:
  - Freestanding runtime (`user/lib/crt0.S`, `user/lib/syscall.S`, `user/lib/ulibc.c`)
  - PID 1 `/bin/init` and interactive shell `/bin/sh` (builtins, pipes `|`, redirections `<`, `>`, `>>`, chaining `&&`/`;`, background `&`)
  - Coreutils: `ls`, `cat`, `echo`, `mkdir`, `rm`, `touch`, `ps`, `uname`, `free`, `uptime`, `poweroff`, `reboot`

## Memory Map (39-bit VA, 4 KiB pages)

| Virtual Address Range | Purpose | Permissions |
| --- | --- | --- |
| `0x0000_0000`–`0x3FFF_FFFF` | MMIO (GICv2 `0x0800_0000`, UART0 `0x0900_0000`) | EL1 RW (Device-nGnRnE) |
| `0x4000_0000`–`0x47FF_FFFF` | 128 MiB RAM identity-mapped (kernel at `0x4020_0000`) | EL1 RWX (Normal WB) |
| `0x8000_0000`–`0x8040_0000` | Per-process EL0 ELF segments and user stack | EL0 RX/RW (isolated) |

## Quick Start

Requires Docker (everything builds and runs inside a `debian:trixie-slim` container):

```bash
make build   # Build kernel, userland, and embedded initrd -> build/malix.elf
make run     # Boot interactively in QEMU (run 'poweroff' or Ctrl-A X to exit)
make test    # Run automated end-to-end QEMU boot and shell smoke tests
make clean   # Remove build artifacts
```
