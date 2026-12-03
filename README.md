# Malix

A Unix/Linux-like operating system kernel and self-hosting userland written from scratch in **C** and **AArch64 assembly**, running on **QEMU `virt`** (GICv2 & GICv3, up to 4 cores), **Raspberry Pi 4B** (QEMU `raspi4b`, 4 Cortex-A72 cores), and **natively on Apple Silicon macOS** via Apple's `Virtualization.framework`.

## Capabilities

### Tier 1 — Real Unix Core
- **Split high-half virtual memory (`TTBR1_EL1` / `TTBR0_EL1`)**: 39-bit VA (`T0SZ=25`, `T1SZ=25`, 4 KiB pages), kernel direct-mapped at `0xFFFFFF8000000000`, pure EL0 user space (`0x00001000..0x80000000`) with 128 KiB user stack + unmapped guard page and FP/SIMD + `TPIDR_EL0` context switching.
- **Physical page refcounting & Copy-on-Write `fork()`**: `page_ref[]` reference counting, contiguous physical allocation (`palloc_contiguous`), `PTE_COW` write-fault splitting, and slab + page-backed `kmalloc` / `kfree` with boot selftest.
- **User heap & virtual memory**: `brk`, anonymous `mmap`/`munmap`, and a user-space `malloc`/`free` allocator in `ulibc`.
- **Signals & job control**: `kill`, `sigaction`, `sigreturn` via shared read-only executable trampoline page (`0x7FFF0000`), foreground process Ctrl-C `SIGINT`, background jobs `&`, and `waitpid(..., WNOHANG)`.
- **Dynamic VFS & pseudo-filesystems**: mount table (`vfs_register_mount`), device registry (`/dev/console`, `/dev/null`, `/dev/zero`, `/dev/fb0`, `/dev/input`), USTAR initrd ramfs, and `/proc` (`/proc/version`, `/proc/uptime`, `/proc/meminfo`, `/proc/cpuinfo`, `/proc/<pid>/status`).
- **Interactive userland**: `/bin/init`, `/bin/sh` (pipelines `|`, redirections `<`/`>`/`>>`, `&&`/`;`, background `&`, builtins), `vi` modal text editor, `kill`, `sleep`, plus coreutils (`ls`, `cat`, `echo`, `mkdir`, `rm`, `touch`, `ps`, `uname`, `free`, `uptime`, `poweroff`, `reboot`).

### Tier 2 — VirtIO Hardware & Multi-Core SMP
- **4-core SMP (`-smp 4`)**: PSCI `CPU_ON` (`hvc` or `smc`) and spin-table secondary bring-up, per-CPU state in `TPIDR_EL1`, AArch64 `ldaxr`/`stlxr` spinlocks, SGI cross-CPU wakeups, and per-CPU preemptive round-robin scheduling (`ps` shows `CPU`, `/proc/cpuinfo` lists all online cores).
- **Persistent `ext2` storage**: shared VirtIO-MMIO v1/v2 transport, `virtio-blk` driver, and write-through `ext2` mounted at `/disk` (directories, files, direct + single/double-indirect blocks, verified clean by `e2fsck -fn` across reboots).
- **Networking & BSD sockets**: `virtio-net` driver, Ethernet/ARP/IPv4/ICMP/UDP/TCP stack, BSD socket syscalls (`socket`, `bind`, `listen`, `accept`, `connect`, `sendto`, `recvfrom`), and userland `ping`, `wget`, and `httpd`.
- **Framebuffer GUI & input**: `virtio-gpu` (640x480x32 BGRA `/dev/fb0` + `ioctl` flush), `virtio-input` (`/dev/input` keyboard events), and `/bin/gfx` interactive 3D raycaster desktop.

### Tier 3 — Linux AArch64 ABI & Self-Hosting Compiler
- **Linux AArch64 ABI compatibility**: auto-detects standard Linux static ELFs (`PT_NOTE`/`PT_TLS`/`ELFOSABI_LINUX`), constructs a Linux `argc`/`argv`/`envp`/`auxv` stack, and dispatches Linux AArch64 syscalls (`kernel/linux_abi.c`), running **unmodified Debian 13 `busybox-static`** (`uname`, `expr`, `awk`, `sh` + `clone` + `pipe2` + `SIGCHLD` + `tr`, `ls` via `getdents64`, `cat`).
- **Self-hosting C compiler (`/bin/mcc`)**: freestanding C-to-AArch64-ELF64 compiler running natively inside Malix, compiling C programs directly into executable Malix ELF64 binaries.

### Tier 4 — Real Hardware & Native Apple Silicon VM
- **Standard ARM64 Linux `Image` + FDT/DTB**: 64-byte `ARM\x64` boot header (`build/malix.img`), EL2-to-EL1 drop, position-independent self-relocation with DTB overlap protection, and live Flattened Device Tree parsing (`kernel/fdt.c`, `kernel/board.c`).
- **Pluggable GICv2 & GICv3**: runtime-selected GICv2 (QEMU `virt`, Raspberry Pi 4B GIC-400) and GICv3 system-register + per-CPU redistributor backend (Apple Silicon `Virtualization.framework` and QEMU `virt,gic-version=3`).
- **Raspberry Pi 4B (`BOARD=raspi4b`)**: boots in `qemu-system-aarch64 -M raspi4b` with 4 Cortex-A72 cores brought online via spin-table, PL011 UART0 (`0xFE201000`, IRQ 153), GIC-400 (`0xFF841000`/`0xFF842000`), and live BCM2711 DTB support.
- **Native Apple Silicon macOS VM (`BOARD=applevz` + `tools/malix-vm`)**: Swift `Virtualization.framework` launcher (`build/malix-vm`) booting Malix natively on Apple Silicon hardware virtualization with split 2 MiB L2 early page tables, GICv3, PCIe ECAM, VirtIO-PCI Modern Console (interrupt-driven RX + TX), multi-core SMP via PSCI `hvc`, and clean PSCI poweroff.

## Supported Boards

| Board (`BOARD=`) | Output Dir | Link / RAM Base | Interrupt Controller | Console | SMP Bring-up |
| --- | --- | --- | --- | --- | --- |
| `virt` *(default)* | `build/` | `0x40200000` / `0x40000000` | GICv2 (`0x08000000`) or GICv3 | PL011 (`0x09000000`, IRQ 33) | PSCI (`hvc` / `smc`) |
| `raspi4b` | `build-raspi4b/` | `0x00080000` / `0x00000000` | GIC-400 v2 (`0xFF841000`) | PL011 (`0xFE201000`, IRQ 153) | Spin-table (`0xD8+`) |
| `applevz` | `build-applevz/` | `0x70000000` / `0x70000000` | GICv3 (`0x10000000`/`0x10010000`) | VirtIO-PCI Modern (`0x40000000` ECAM, IRQ 69) | PSCI (`hvc`) |

## Quick Start

Kernel and userland builds run inside Docker (`debian:trixie-slim` with `gcc`, `binutils`, `qemu-system-arm`, `e2fsprogs`, `busybox-static`, `python3`) transparently from macOS or Linux. Native Apple Silicon VM execution additionally uses Xcode's `swiftc` and `Virtualization.framework`.

```bash
# Default QEMU virt build & interactive run
make build          # -> build/malix.elf and build/malix.img
make run            # Boot interactively in QEMU ('poweroff' or Ctrl-A X to exit)

# Alternative hardware targets
make raspi4b        # -> build-raspi4b/malix.img (Raspberry Pi 4B)
make vm-build       # -> build-applevz/malix.img + build/malix-vm (macOS Apple Silicon)
make vm-run         # Boot Malix natively on Apple Silicon via Virtualization.framework

# Automated test suites
make test           # Tier 1 core OS, signals, job control, /proc, vi, zero page leaks
make test-smp       # Tier 2B 4-core SMP (-smp 4) parallel burn & stress test
make test-ext2      # Tier 2A virtio-blk + ext2 persistence + e2fsck -fn
make test-net       # Tier 2A virtio-net + ICMP ping + outbound wget + inbound httpd
make test-gpu       # Tier 2A virtio-gpu 640x480 raycaster + virtio-input keyboard
make test-busybox   # Tier 3A unmodified Debian busybox-static via Linux AArch64 ABI
make test-mcc       # Tier 3B self-hosting C compiler running inside Malix
make test-fdt       # Tier 4 FDT/DTB parser (virt, raspi4b, applevz)
make test-image     # Tier 4 ARM64 Image header, EL1/EL2 boot, self-relocation
make test-raspi4    # Tier 4 Raspberry Pi 4B 4-core QEMU boot (defaults + live DTB)
make test-vm        # Tier 4 native Apple Silicon Virtualization.framework (2 & 4 vCPUs)

make test-all       # Run the entire suite end-to-end across all 4 tiers
make clean-all      # Remove all board build directories
```
