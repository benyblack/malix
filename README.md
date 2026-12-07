# Malix

[![CI](https://github.com/benyblack/malix/actions/workflows/ci.yml/badge.svg)](https://github.com/benyblack/malix/actions/workflows/ci.yml)

A Unix/Linux-like operating system kernel and self-hosting userland written from scratch in **C** and **AArch64 assembly**, running on **QEMU `virt`** (GICv2 & GICv3, up to 4 cores), **Raspberry Pi 4B** (QEMU `raspi4b`, 4 Cortex-A72 cores, booting from an SD card image), and **natively on Apple Silicon macOS** via Apple's `Virtualization.framework`. It runs unmodified Debian 13 binaries (`busybox`, `bash`, `dash`, `python3`) and carries a C compiler, a `make` and a `tar` of its own: that compiler builds the image the build host makes, gcc for the compiler alone, and on Malix `make -C /src` rebuilds the whole system, kernel and compiler included, to the same bytes. Debian's own gcc, binutils and GNU make build it there as well, to the same bytes, and by the same tools zlib, lua, tcc and dash build there, each by its own build system. On a disk of its own it installs what it built: `make -C /src install`, then `reboot`, and the machine comes back in the kernel Malix built. On top of that sits a small windowing desktop with a terminal, a file manager and a system monitor.

## Capabilities

### Tier 1 — Real Unix Core
- **Split high-half virtual memory (`TTBR1_EL1` / `TTBR0_EL1`)**: 39-bit VA (`T0SZ=25`, `T1SZ=25`, 4 KiB pages), kernel direct-mapped at `0xFFFFFF8000000000`, pure EL0 user space (`0x00001000..0x80000000`) with 128 KiB user stack + unmapped guard page and FP/SIMD + `TPIDR_EL0` context switching.
- **Physical page refcounting & Copy-on-Write `fork()`**: `page_ref[]` reference counting, contiguous physical allocation (`palloc_contiguous`), `PTE_COW` write-fault splitting, and slab + page-backed `kmalloc` / `kfree` with boot selftest.
- **Demand-paged memory & page cache**: `brk`, `mmap`/`munmap`/`madvise`/`msync`/`mlock`, and a user-space `malloc`/`free` allocator in `ulibc`. Anonymous memory is committed on first touch. File reads, writes and mappings share one page cache per file: `MAP_PRIVATE` mappings are copy-on-write views of it, `MAP_SHARED` writes go back to the file, dirty pages are written back every ~2 s and on `close`/`msync`, and clean pages that nothing maps are dropped again (`kernel/vm.c`, `kernel/pagecache.c`).
- **POSIX job control**: sessions and process groups (`setsid`, `setpgid`, `getpgid`, `getpgrp`, `killpg`), a terminal's foreground process group (`tcsetpgrp`/`tcgetpgrp`), `SIGTSTP`/`SIGCONT`/`SIGTTIN`/`SIGTTOU` raised by the console's line discipline, `waitpid` with `WUNTRACED`/`WCONTINUED`/`WNOHANG`, and `/bin/sh` builtins `jobs`, `fg`, `bg` and `kill %n`. Plus `kill`, `sigaction`, and `sigreturn` through a shared read-only trampoline page (`0x7FFF0000`).
- **Dynamic VFS & pseudo-filesystems**: mount table (`vfs_register_mount`), a block-device layer with MBR partitions, device registry (`/dev/console`, `/dev/null`, `/dev/zero`, `/dev/fb0`, `/dev/input`, `/dev/ptmx`, `/dev/pts/N`), USTAR initrd ramfs, and `/proc` (`/proc/version`, `/proc/uptime`, `/proc/meminfo`, `/proc/cpuinfo`, `/proc/cmdline`, `/proc/<pid>/status`, `/proc/<pid>/cmdline`). Every file carries its permission bits and the time of its last change to the nanosecond: the initrd gives each file what its archive says of it, a file made on Malix gets the bits it was opened with less the umask (022), `chmod` and `utime` change them, and `ext2` keeps both on disk. The bits are recorded and told, not enforced: there is one user.
- **Readiness and unix sockets for Malix programs**: `poll()` over files, pipes, pseudo-terminals, `/dev/input` and sockets, with device drivers reporting real readiness; named AF_UNIX stream sockets (`bind_path`, `connect_path`, `listen`, `accept`, blocking sends, EOF when the peer closes); `fcntl` for descriptor flags, `O_NONBLOCK` and `F_DUPFD`; the terminal ioctls on `/dev/ptmx` and the console.
- **Interactive userland**: `/bin/init`, `/bin/sh` (pipelines `|`, redirections `<`/`>`/`>>`, `&&`/`;`, background jobs `&` under job control, builtins), `vi` modal text editor, `kill`, `sleep`, `cmp`, plus coreutils (`ls`, `cat`, `echo`, `cp` with `-r` and `-p`, `mkdir` with `-p` and `-m MODE`, `rm`, `touch`, `ps`, `uname`, `free`, `uptime`, `poweroff`, `reboot`).

### Tier 2 — VirtIO Hardware & Multi-Core SMP
- **4-core SMP (`-smp 4`)**: PSCI `CPU_ON` (`hvc` or `smc`) and spin-table secondary bring-up, per-CPU state in `TPIDR_EL1`, AArch64 `ldaxr`/`stlxr` spinlocks, SGI cross-CPU wakeups, and per-CPU preemptive round-robin scheduling (`ps` shows `CPU`, `/proc/cpuinfo` lists all online cores).
- **Persistent `ext2` storage**: one VirtIO layer over two transports, VirtIO-MMIO (QEMU `virt`) and VirtIO-PCI Modern (Apple Silicon); `virtio-blk` behind a block-device layer that also carries SD card partitions; and a page-cached `ext2` mounted at `/disk` (directories, files, direct + single/double-indirect blocks, reads and writes, verified clean by `e2fsck -fn` across reboots). On the Raspberry Pi 4B the same filesystem runs on an SD card partition.
- **Networking & BSD sockets**: `virtio-net` driver, Ethernet/ARP/IPv4/ICMP/UDP/TCP stack, BSD socket syscalls (`socket`, `bind`, `listen`, `accept`, `connect`, `sendto`, `recvfrom`), and userland `ping`, `wget`, and `httpd`. The two queues of the driver are each one CPU's at a time, and `make test-net-stress` holds it with traffic both ways at once on two and four CPUs.
- **Framebuffer and input**: `virtio-gpu` at the host's resolution (up to 1280x800; `/dev/fb0` with whole-frame and rectangle blits), every `virtio-input` device (keyboard and tablet) merging into one `/dev/input` evdev stream, a poll-driven `xHCI` host driver with HID keyboards and pointers on the same stream, and `/bin/gfx` interactive 3D raycaster.
- **Windowing desktop**: one process as window manager and display server, apps as clients over a named unix socket, a bitmap font, a panel, a mouse cursor: its own section below.
- **SD card stack on the Raspberry Pi 4B**: SDHCI host driver, SD card protocol, MBR, read-only FAT `/boot` and ext2 `/disk`: its own section below.

### Tier 3 — Linux AArch64 ABI, Debian's binaries & a self-hosting compiler
- **Static Linux binaries**: an executable of Malix's says so in the byte of its ELF header for the OS's ABI, and every other one is taken as a Linux program's; the kernel constructs a Linux `argc`/`argv`/`envp`/`auxv` stack, and dispatches Linux AArch64 syscalls (`kernel/linux_abi.c`), `stat` telling a file's real permission bits and nanosecond times and `openat`, `mkdirat`, `fchmod`, `fchmodat` and `utimensat` keeping them, running **unmodified Debian 13 `busybox-static`** (`uname`, `expr`, `awk`, `tr`, `sh` with `clone`/`pipe2`/`SIGCHLD`, `ls` via `getdents64`, `cat`).
- **Dynamically linked binaries**: `PT_INTERP` is honoured and `/lib/ld-linux-aarch64.so.1` loads glibc 2.41 from the ext2 disk, so **unmodified Debian 13 `bash` and `dash`** (PIE) run as interactive shells on the Malix console.
- **Threads, readiness and terminals**: `clone` threads with TLS, `futex` (wait, wake, requeue, bitsets, priority inheritance), `poll`/`ppoll`/`pselect6`, `epoll` (`create1`, `ctl`, `pwait`), pseudo-terminals (`/dev/ptmx`, `/dev/pts/N`) with a termios line discipline. Together enough for **unmodified Debian 13 `python3.13`**: threads, sockets, `subprocess`, `pty.spawn` of an interactive bash with `^Z`/`bg`/`fg`/`^C`, and the REPL itself.
- **Debian's build toolchain (`gcc` 14, `binutils` 2.44, GNU `make` 4.4, `coreutils` 9.7)**: unmodified, from the build container onto a disk, they compile, assemble, link and build on Malix.  GNU make runs Malix's own Makefile there with dash for its recipes, and Debian's gcc builds Malix's reference image to the bytes the host builds with it (`make test-toolchain`, `make test-gcc-build`).  The kernel answers every syscall they ask for.
- **Other software, built on Malix (`zlib` 1.4, `lua` 5.4.9, `tcc` 0.9.27, `dash` 0.5.12)**: four packages that are not Malix's, each taken as its release tarball and built there by the build system it ships with, zlib's configure script, lua's Makefile, tcc's configure script and Makefile, dash's configure from autoconf and Makefile from automake.  What they built runs there and does what it is for: compresses and decompresses to the host's bytes, runs a script of the language, compiles C and itself, runs a shell script as Debian's own `sh` does (`make test-software`).  See [Other software, built on Malix](#other-software-built-on-malix-make-test-software).
- **Self-hosting: Malix builds all of Malix (`/bin/mcc`, `/bin/make`, `/bin/tar`)**: the compiler is written in the C it compiles. On Malix, `make -C /src` builds the kernel, the library and every program — the compiler, the make and the tar that do it included — packs the initrd and links `malix.img`, to the bytes the build host builds from the same tree (`make test-selfhost`, `make test-vm-selfhost`); booted, that image builds itself again. `make` reads `selfhost/Makefile` as GNU make reads it and says what GNU make says, and `tar` writes GNU tar's archive to the byte. On the build host the same compiler, as `mcc-host`, builds everything, and the image `make build` makes is that one: gcc compiles `mcc-host` alone (`make selfhost`, `make build-gcc`). `make -C /src install` then puts the image on the disk, and a `reboot` comes back in it (`make test-vm-install`). See [Self-hosting](#self-hosting-malix-rebuilds-itself-on-itself-make-selfhost-make-test-bootstrap-make-test-mcc-native-make-test-as-make-test-ld).

### Tier 4 — Real Hardware & Native Apple Silicon VM
- **Standard ARM64 Linux `Image` + FDT/DTB**: 64-byte `ARM\x64` boot header (`build/malix.img`), EL2-to-EL1 drop, position-independent self-relocation with DTB overlap protection, and live Flattened Device Tree parsing (`kernel/fdt.c`, `kernel/board.c`).
- **Pluggable GICv2 & GICv3**: runtime-selected GICv2 (QEMU `virt`, Raspberry Pi 4B GIC-400) and GICv3 system-register + per-CPU redistributor backend (Apple Silicon `Virtualization.framework` and QEMU `virt,gic-version=3`).
- **Raspberry Pi 4B (`BOARD=raspi4b`)**: boots in `qemu-system-aarch64 -M raspi4b` with 4 Cortex-A72 cores brought online via spin-table, PL011 UART0 (`0xFE201000`, IRQ 153), GIC-400 (`0xFF841000`/`0xFF842000`), live BCM2711 DTB support, and an SD card stack (next section).
- **Native Apple Silicon macOS VM (`BOARD=applevz` + `tools/malix-vm`)**: Swift `Virtualization.framework` launcher (`build/malix-vm`) booting Malix natively on Apple Silicon hardware virtualization: split 2 MiB L2 early page tables, GICv3, PCIe ECAM with VirtIO-PCI Modern devices (console, block, network, entropy, GPU), multi-core SMP via PSCI `hvc`, clean PSCI poweroff, and the framework's USB keyboard and pointer through the xHCI driver. `make vm-gui` opens a native macOS window, boots into the desktop and takes the Mac's keyboard and mouse. The machine lives on a disk: the launcher reads the kernel installed on it, `/malix.img` with its sha256 beside it, at every start, and on a `reboot` in the guest it starts the machine again from the disk, so that `make -C /src install` and `reboot` come back in the kernel Malix built (`make vm-disk`, `make vm-disk-gui`, `make test-vm-install`).

### Honest limits
- The Linux ABI layer implements the syscalls the Debian binaries above call, not the whole Linux surface; a program that steps outside it fails at that call.
- `/proc` is small: with no `/proc/<pid>/stat`, programs that scan it (busybox `ps`, `pidof`) list nothing. Malix's own `ps` does not depend on it.
- `ext2` is the only writable filesystem; the FAT boot partition on the Raspberry Pi is read-only.
- The image `make build`, `make run` and `make vm-gui` make and boot is Malix's own compiler's, kernel and programs both, and gcc's code is the smaller and the faster: the image gcc makes of the same tree is 18 percent smaller, and its code runs a tenth to a quarter faster (the table in the Self-hosting section). `make build-gcc` makes gcc's image, and `make test-gcc-kernel` runs the suites on it. gcc compiles one thing for the default build, `mcc-host`, the compiler as a Linux binary.
- Debian's toolchain is not in the image: it is about 120 MB of Debian's and goes on a disk, where it is named by its path, Malix's own shell looking for a command in `/bin` alone.  `copy_file_range` and extended attributes are declined there, and `cp` copies by read and write.
- Installing on the disk and rebooting into it is the native window's alone (`reboot=host` on the command line the launcher gives).  Under QEMU and on the Raspberry Pi a `reboot` is the firmware's reset, which boots what the loader was handed; the Raspberry Pi's `/boot` is read-only FAT, so nothing installs there.  An install writes the image over the one before it and then its sha256 beside it: one cut short leaves a kernel that is not whole, which the window will not boot, and the one before it is gone with it.
- On the Raspberry Pi 4B only the QEMU path is tested; nothing has been verified against physical hardware.
- The network is small, and `make test-net-stress` is written to keep inside it. A socket holds 8 KiB of what it receives and says so to the sender whatever the program has read: a transfer that comes faster than the program reads it loses bytes that were acknowledged all the same (a sink reading at its own pace lost two in a hundred, on one CPU). Nothing is retransmitted, so a piece lost on the way is lost. A read of a socket brings 256 bytes at a time. And a UDP socket gives a stream of bytes, not datagrams.
- The desktop is small by design (no window resize or minimise, text and solid rectangles only, no wall clock): see the desktop section.
- Of the software that is not Malix's, four packages build on Malix (the section below); the rest does not, until a build of it asks for what Malix lacks and Malix gets it.  `sqlite` was tried and left out: its one file of 271,000 lines takes more time and memory than Malix has.  `/bin/sh` on Malix is Malix's own shell, not a POSIX one, so a `#! /bin/sh` script run as it stands runs Malix's: a package's scripts are run through `/disk/bin/sh`.

## Raspberry Pi 4B SD card boot (`make sdcard`, `make test-sdcard`)

Malix boots on the Raspberry Pi 4B from a properly laid-out SD card: the kernel finds the card at runtime, parses the MBR, mounts the FAT boot partition **read-only at `/boot`** and the ext2 partition at `/disk`.

```bash
make sdcard        # -> build-raspi4b/malix.img + build/sdcard.img (MBR: p1 FAT32 boot, p2 ext2)
make test-sdcard   # boots QEMU -M raspi4b -sd build/sdcard.img and verifies the whole stack
```

What the stack does (all under QEMU `-M raspi4b -sd`):

- **SDHCI driver, PIO + polling** (`kernel/drivers/sdhci.c`): probes both BCM2711 controllers at runtime — the Arasan "EMMC" SDHCI at `0xFE300000` (where QEMU's `-sd` card is attached) and EMMC2 at `0xFE340000` (the real Pi 4 slot) — taking base/IRQ from the live DTB (`brcm,bcm2835-sdhci` / `brcm,bcm2711-emmc*` nodes) when present, board defaults otherwise. Card identification is attempted on each controller whether or not its card-detect bit is set (the Pi 4 slot has no card-detect switch). SD protocol core (CMD0/CMD8/ACMD41+HCS/CMD2/CMD3/CMD9/CMD7/CMD16, CMD23 + CMD18/25 data transfers), SDSC byte addressing and SDHC block addressing, the bus at 400 kHz until the card is in transfer state and at 25 MHz after it, error status cleared through the Error Interrupt Status register, bounded timeouts everywhere: no card or absent controller never hangs boot.
- **Block layer** (`kernel/blkdev.c`): devices + MBR primary partitions as child devices; `virtio-blk` registers behind the same layer on `virt`, so raw whole-disk ext2 test disks keep working unchanged.
- **Read-only FAT12/16/32 with VFAT long file names** (`kernel/fat.c`) mounted at `/boot`: lookup, readdir, stat and reads; create/write/unlink/truncate are refused with `EROFS`. `config.txt`, `kernel8.img`, a long-name file and a `docs/` subdirectory are verified byte-exact by the test, and the test also checks the generated partitions with the host's `fsck.fat` and `e2fsck -fn`.
- **`scripts/make_sdcard.py`** writes a deterministic card image (pure-Python FAT writer; ext2 via `mke2fs`): partition 1 = FAT32 LBA (type `0x0C`) at LBA 2048 with `kernel8.img` and `config.txt` (`arm_64bit=1`, `enable_uart=1`, `dtoverlay=disable-bt`), partition 2 = ext2 with a few files. `--type fat16|fat12`, `--size-mib` and `--no-ext2` cover the other test variants; `--firmware-dir DIR` copies real firmware files onto the boot partition; `--extra-dir DIR` adds a file tree to the ext2 partition (the test uses it to stage static busybox, which reads `/boot` through the Linux ABI and gets "Read-only file system" on writes).

**On real hardware**: the card must additionally contain the Raspberry Pi firmware files (`bootcode.bin`, `start4.elf`, `fixup4.dat`, plus `config.txt` and `kernel8.img` which `make sdcard` already provides). Copy them from a Raspberry Pi OS boot partition, or pass `--firmware-dir`:

```bash
python3 scripts/make_sdcard.py sdcard.img build-raspi4b/malix.img --firmware-dir /path/to/pi-boot-firmware
```

The `dtoverlay=disable-bt` line matters on real hardware: the Pi 4 wires the PL011 UART to the Bluetooth chip by default, and the overlay routes it back to GPIO14/15 on the 40-pin header, where Malix's PL011 driver (`0xFE201000`) expects the serial console; `enable_uart=1` enables it.

**Honest status**: the QEMU path (`-M raspi4b -sd`, card on the EMMC SDHCI at `0xFE300000`, SDSC and SDHC, FAT32/16/12) is covered by `make test-sdcard`. The EMMC2 path (`0xFE340000`, GIC SPI 62) that real Pi 4 hardware uses is implemented from the SD Host Controller and SD card specifications and the BCM2711 device tree bindings, and is probed at runtime, but is **untested on real hardware**: nothing here has been verified against a physical Pi 4 or a physical card's timing.

## Desktop (`make vm-gui`, `make test-desktop`)

Malix has a small windowing desktop, written from scratch in the same C subset as the rest of the userland, so `mcc` rebuilds it with everything else. One process, `/bin/desktop`, owns the framebuffer and the input device: it is the window manager and the display server at once. The apps are separate processes that talk to it over a named unix socket.

![The Malix desktop: a terminal on the left, the Files and Monitor windows on the right, the panel with its Menu button, one task button per window and the uptime clock](docs/desktop.png)

```bash
make vm-gui          # native macOS window on Apple Silicon: boots straight into the desktop
```

Under QEMU, with QEMU installed on the host, the same machine opens in a QEMU window that takes the host's keyboard and mouse:

```bash
qemu-system-aarch64 -M virt,gic-version=2 -cpu cortex-a53 -m 256M -smp 1 -nic none \
  -device virtio-gpu-device,xres=1024,yres=768 \
  -device virtio-keyboard-device -device virtio-tablet-device \
  -kernel build/malix.elf -append 'desktop'
```

There is no display inside Docker, so `make test-desktop` runs the headless form instead (`-display none -serial stdio`) and drives the mouse and keyboard through QEMU's monitor. `desktop` on the kernel command line makes `init` start the session with a terminal and leaves the serial console usable next to it; without the token, run `desktop gterm` from the shell. For USB input instead of virtio-input, replace the two input devices with `-device qemu-xhci -device usb-kbd -device usb-tablet`.

**What you get**

- A 1024x768 desktop: wallpaper, a top panel with a Menu button (Terminal, Files, Monitor, Exit), one task button per window and an uptime clock, windows with a title bar and a close button, and a mouse cursor.
- Mouse: click to focus and raise, drag a title bar to move a window, click the close box to close it, click outside the menu to dismiss it; a right click on the empty desktop (a two-finger click on a trackpad) opens the menu where the pointer is; the wheel goes to the window under the pointer. Keyboard: US layout with Shift, Caps and Ctrl, Ctrl+letter as a control character, software auto-repeat; Menu → Exit or Ctrl-Alt-Backspace leaves the desktop, and a notice on the screen says so (the serial console still works, and `desktop gterm` starts it again).
- **Terminal** (`gterm`): an 80x25 terminal running `/bin/sh` on a pseudo-terminal, with a scrollback (Shift-PgUp/PgDn), colours, scroll regions and the alternate screen, enough for `vi`, `sh` and Debian's programs. The shell's line editor takes the arrow keys (Left and Right in the line, Up and Down through the command history), Home/End, Delete, Ctrl-A and Ctrl-E; the same keys work on the serial console.
- **Files** (`gfile`): a directory listing to navigate with the keyboard or the mouse, and a text preview pane.
- **Monitor** (`gmon`): memory use and the process list, refreshed every second.
- The serial console keeps working next to it: apps can be started from any shell (`gfile`, `gmon`, `gterm`), and `desktop -v` logs every routed event there, which is what the tests read.

**How it works**

- `/bin/desktop` keeps a screen-sized canvas and one backing store per window. Clients only send drawing requests (`FILL`, `TEXT`); the server composites dirty rectangles and uploads them with two framebuffer ioctls, `FBIO_BLIT` and `FBIO_FLUSH_RECT` (`<malix/fb.h>`). Text is an 8x16 bitmap font (Unscii 16, public domain).
- The protocol (`user/lib/gui.h`, `user/lib/gui.c`): 32-byte requests and 16-byte events over an AF_UNIX stream socket bound to the name `/tmp/.malix-gui`; events are key presses, characters, pointer moves, buttons, wheel, focus and close. The server never waits on a client: its sockets are non-blocking (`fcntl`), undelivered events wait in a per-client queue, and a client that stops reading them is dropped.
- The kernel pieces it needed are the readiness and socket bullet in Tier 1, every virtio-input device feeding one `/dev/input`, rectangle blits at the host's resolution, `/proc/cmdline`, and the USB driver (`kernel/drivers/xhci.c`, `kernel/drivers/usbhid.c`): xHCI without interrupts, its event ring serviced from the timer tick and from `/dev/input` reads and `poll` scans; keyboards and pointers alike are driven from their HID report descriptors, the boot layouts being the fallback when one cannot be parsed.
- The same driver drives the xHCI that Apple's `Virtualization.framework` attaches its keyboard and pointer to. Its model is stricter than QEMU's and stops the whole VM on a violation, so the driver writes `CONFIG` before `DCBAAP`, never chains the stages of a control transfer, and sends the virtual devices no HID class request and no `SET_INTERFACE`: a keyboard is configured with `SET_CONFIGURATION` alone and read in report protocol, as Linux does it.
- The desktop's `poll` is what a second CPU exercises: the poll engine keeps one generation counter for every pollable object, and a wake that raced another process's scan used to send that process into a busy loop that froze the system. `poll_block` now refreshes the saved generation on its "rescan" return.

`make test-desktop` drives it under QEMU in both input configurations (virtio keyboard and tablet, then `qemu-xhci` with USB keyboard and tablet) and checks pixels, the event log and page leaks; `make test-apps` does the same for the two apps; `make test-usb` covers the USB driver on its own, `make test-desktop-smp` the desktop on two CPUs under a stream of USB input, and `make test-vm` (native) that injected keys and clicks reach `/dev/input` through Apple's USB devices, that a right click into the macOS window opens the desktop's menu at the pointer, and that Menu → Exit gives every page back.

**Honest limits**: no window resize or minimise; a client cannot blit pixels, only fill rectangles and draw text in the one font; the panel shows uptime, not the time of day (the kernel has no RTC driver); US keyboard layout only. The USB driver handles HID keyboards and pointers and nothing else (no storage, no hubs), and it polls instead of taking interrupts.

## Supported Boards

| Board (`BOARD=`) | Output Dir | Link / RAM Base | Interrupt Controller | Console | SMP Bring-up |
| --- | --- | --- | --- | --- | --- |
| `virt` *(default)* | `build/` | `0x40200000` / `0x40000000` | GICv2 (`0x08000000`) or GICv3 | PL011 (`0x09000000`, IRQ 33) | PSCI (`hvc` / `smc`) |
| `raspi4b` | `build-raspi4b/` | `0x00080000` / `0x00000000` | GIC-400 v2 (`0xFF841000`) | PL011 (`0xFE201000`, IRQ 153) | Spin-table (`0xD8+`) |
| `applevz` | `build-applevz/` | `0x70000000` / `0x70000000` | GICv3 (`0x10000000`/`0x10010000`) | VirtIO-PCI Modern (`0x40000000` ECAM, IRQ 69) | PSCI (`hvc`) |

## Self-hosting: Malix rebuilds itself on itself (`make selfhost`, `make test-bootstrap`, `make test-mcc-native`, `make test-as`, `make test-ld`)

Malix ships a C compiler, and the compiler is written in the C it compiles. On the build host it compiles the whole system, kernel included, and that is the default build (`make build`): gcc is left with `mcc-host` itself, and with the reference image of `make build-gcc`. Inside a running Malix, `/bin/mcc` compiles every userland program from the sources carried in the image, and it compiles itself into a second-generation compiler that, given the same source again, produces a byte-identical third one. And on Malix itself `make -C /src` builds the kernel, the library and every program with `/bin/mcc`, packs the initrd with `/bin/tar` and links `malix.img`, to the bytes the host builds; booted, that image builds itself again.

### The compiler (`user/bin/mcc.c`)

A single freestanding file of about 16,500 lines, written on top of `ulibc` and runnable two ways: as `/bin/mcc` inside Malix and as a native Linux binary (`make mcc-host`). Pipeline: preprocessor, lexer, typed AST, AArch64 code generation, an assembler for `.S` files and for the `__asm__` statements of C, a standard ELF64 relocatable object, then an integrated linker. For a program it links the object with the runtime in `/lib/mcc` (`crt0.o`, `syscall.o`, `ulibc.o`) into a static Malix executable (entry `_start`, image base `0x400000`); with `-kernel BASE` it links the kernel's objects into the kernel.

- **Preprocessor**: `#include`, object-like and function-like macros with `#`, `##`, nested calls and self-reference, variadic macros (`__VA_ARGS__`, GNU `, ## __VA_ARGS__`), `#if`/`#ifdef`/`#elif` with typed constant expressions and `defined`, `#error`, `#pragma once`, `__FILE__`/`__LINE__`.
- **Declarations**: `char`, `short`, `int`, `long`, `unsigned`, `_Bool`, pointers, arrays of any dimension, structs, unions, enums, typedefs, function pointers in every position, `const`/`volatile`/`restrict`, `static`/`extern` at file and block scope, initializers with brace elision and designators, flexible array members, `_Static_assert`, compound literals, `__attribute__((packed))`, `__attribute__((aligned))`, `__attribute__((noreturn))`, and `offsetof` in constant expressions. A call to a function nothing has declared is an error, as it has been in C since C99.
- **Statements and expressions**: C89 control flow plus declarations in `for`; the usual operators with C's integer promotions and usual arithmetic conversions, 64-bit arithmetic, comparisons that respect signedness.
- **Calls**: the AAPCS64 integer convention — eight arguments in registers, the rest on the stack, variadic calls and variadic definitions (`va_list` from `stdarg.h`).
- **The kernel's link (`mcc -kernel BASE`)**: the layout of `kernel/linker.ld` is built into the compiler. `.text.boot` comes first in the image, and every section starts on a page boundary at `0xFFFFFF8000000000 + BASE`, BASE being where the loader puts the kernel; the boot page tables, the boot stack and four stacks for secondary CPUs follow `.bss`; the symbols the script defines (`__kernel_start`, `_start_phys`, `__progbits_end`, `__bss_end`, `__kernel_end`, …) are placed for the code to use. One link writes three files: the ELF with every symbol, the flat image the loader takes, and `malix.map`, the symbols by address, to read a panic with. What the script refuses, it refuses in words: boot code beyond the first page of the image, a branch or an `adr` that cannot reach its target, a section the layout has no place for, a symbol nothing defines or one defined twice.
- **Assembler**: a `.S` file meets the preprocessor first, then the instruction encoder, and the object is byte for byte what GNU `as` makes of it: the sections and their alignment, the `$x` and `$d` symbols that mark code and data, the symbol table with the sharing of its strings, literal pools, relocations against a section or a symbol. The directives are those of Malix's own assembly (`.section`, `.text`/`.data`/`.bss`/`.rodata`, `.align`/`.p2align`/`.balign` with a fill and a maximum, `.space`/`.zero`/`.skip`, `.byte` to `.quad`, `.ascii`/`.asciz`/`.string`, `.equ`/`.set` and `name = value`, `.global`/`.globl`, `.type`, `.size`, `.macro`/`.endm`, `.incbin`, `.ltorg`, `.inst`), the instructions some 70 kinds in the forms the kernel writes. Everything else is an error.
- **Inline assembly**: `__asm__` or `asm`, with `volatile` or without. An operand is a general register: `"r"` to read, `"=r"` or `"=&r"` to write, `"+r"` or `"+&r"` for both; `%2` names its x register and `%w2` its w register; numeric labels (`1:`, `1b`, `1f`) belong to one statement; `;` separates statements; `memory`, `cc` and register clobbers are accepted. Every statement is emitted where it stands. Not supported: `asm goto`, any constraint but `r`, named operands, a symbol in the template (a value goes through an operand), more than eight operands, clobbering `x29`, `x30` or `sp`.
- **Code generation** keeps in registers what an expression makes on its way: the eight argument registers carry a call's arguments and its result, nine scratch registers hold the rest, and an expression nested deeper than they go borrows the register of its oldest value for a time, that value pushed. A scalar local or parameter that no address is ever taken of, and that is not `volatile`, lives in a callee-saved register for the whole function — x19–x28, ten at the most, the ones the function comes to most often, and in a loop before the others — and keeps no slot in the frame; a function that calls nothing and has no `__asm__` keeps up to four of them in x17–x14 instead, and saves nothing. A local that stays in the frame is read in the instruction that uses it, with its offset from the frame pointer in the load, a member's offset added and an array's index in the load itself; a constant that fits is in the instruction; a comparison is a `cmp` and a branch, and no 0 or 1 is made unless the value is used; a `for` loop tests its condition at the bottom. A 4-byte value lives in the low 32 bits of a register, so an operation on an `int` is one `w` instruction and nothing after it. A multiplication by a constant is shifts, adds and subtracts where it can be — a power of two, one more or one less than one, or any of those times one — and an unsigned division or remainder by a power of two a shift or a mask. Of the two operands of an operation, one that calls is made first when the other is quiet, a local nothing else can change, so that nothing made is pushed around the call; and the member of a struct a call returns is read where the call put it.
- **Inlining**: a static function is made where it is called instead of called. Two kinds are. A small one: scalar parameters, eight at the most; a scalar returned or nothing; no `__asm__` and no `va_list` in it; and a body that costs at most 24 instructions as the generator makes it, counted after the calls in it were made. It is made at every call, from its body read whole before the caller came to the call. And one that a single call is left to once the whole file was read, whatever it costs up to 80 instructions: its body moves to the one place it came from, and the caller's registers and frame are planned again. A body that took another in costs what the two make together, and past the 80 it is not moved. A parameter is read where its argument is when nothing writes it and the argument is a constant or a local no address is taken of; a return writes what it returns straight into the register the value of the call was wanted in, and goes to the end of what was made; a static function that no call, no address and no initializer names any more is not written at all. In the tree Malix builds, 387 of the 1,970 static functions are small enough and 80 more move to their one caller: 734 calls fewer, for 1.1 percent more code. The benchmarks made of calls gain most, calls from 9.3 times gcc `-O2` to 6.2 and a block hash from 3.2 to 2.3; the rest do not move.
- **Not supported**: floating point, bit-fields, variable-length arrays, anonymous struct/union members, K&R definitions.

### What is in the image

The initrd carries what a build on Malix starts from. `/src` is the tree `selfhost/Makefile` builds: `Makefile`, `bin/` (the programs' sources), `lib/` (the C library and the start of a program), `include/` (`stdint.h`, `stddef.h`, `stdbool.h`, `stdarg.h`, `ulibc.h`, `gui.h`, `malix/*.h`), `kernel/` (the kernel's sources, its headers and `linker.ld`) and `etc/`. `scripts/stage-src.sh` stages that tree from one list of files: under `build-selfhost/src`, for the host's build of the image, which packs that tree again as `/src`; and into the image gcc builds. `/lib/mcc` holds the runtime objects a program compiled on Malix is linked with: the self-hosted build's own in the default image, and `mcc-host`'s in the reference image, which are the same bytes. `mcc` looks for headers in `/src/include` by default. The build tools are in `/bin`.

The archive is the same for the same files, in any build: the names in their order and every file at the epoch. Malix's clock is the epoch the kernel was built in plus its uptime, and a file of the initrd that kept the time the host built it would be from after a program linked against it the moment it was linked, and `make` would link it again.

```sh
mcc /src/bin/cat.c -o /tmp/cat.mcc  # compile on Malix
/tmp/cat.mcc /etc/motd              # run it
mcc /src/bin/mcc.c -o /tmp/mcc2     # the compiler compiles itself
```

### Built by Malix's own compiler (`make build`)

`make build` builds the whole system with the compiler above and nothing else. The tree an image carries in `/src` is staged under `build-selfhost/src` — `kernel/`, `lib/` (the C library and the start of a program), `bin/`, `include/`, `etc/` and a `Makefile`, as `scripts/stage-src.sh` stages it into the image too — and `selfhost/Makefile` builds it there with GNU make and `mcc-host`: the kernel's 40 C files and 5 assembly files, the library and runtime, all 36 programs, the initrd, and the kernel's link. gcc compiles nothing in it but `mcc-host`, the compiler as a Linux binary. The result is `build-selfhost/src/out/malix.img`, with `malix.elf` and `malix.map` beside it, and the image and the ELF are copied to `build/`, where every suite and the tools of the VM read a kernel from. `BOARD=raspi4b` and `BOARD=applevz` build under `build-selfhost-raspi4b/` and `build-selfhost-applevz/`, and their images go to `build-raspi4b/` and `build-applevz/`.

`make selfhost` is this build on its own. `make build-gcc` is the reference: the same tree built by gcc, in `build-gcc/`. It is not built by default. `make test-gcc-kernel` runs the suites that take a kernel on it, which tells a fault of the kernel's from one of the compiler's code; `make test-selfhost-build` holds what it carries for a build on Malix against the self-hosted build; `make test-gcc-build` builds it on Malix with Debian's gcc.

The image has no time of its own in it: the self-hosted build sets no `BUILD_EPOCH`, as the build by gcc does, so two builds of one tree are the same file, on the host and on Malix. So the clock is the loader's to give: the kernel counts from `epoch=<seconds>` on its command line, `make run` and the window of a Mac give it the time of the host, and the `[time]` line of the boot says where the clock counts from. An image booted another way shows 1970.

A build tool reads a file by its permission bits and by its time of last change, and Malix's own interface had neither until the build needed them: `stat` told a file's kind, size and number, a file's time ran to the second, and `mcc` created its output with whatever bits a register happened to hold. It has them now. `struct malix_stat` carries `mode` and `mtime_ns`; `open_mode` and `mkdir_mode` give a new file its bits, and `chmod` and `utime` change them. The time comes from the kernel's epoch plus the monotonic counter, to the nanosecond, so that a file made a moment after the one it was made from is the newer, which a time to the second could not tell. `mcc` writes an object as 0644 and an executable as 0755, said in its source and not left to chance, and sets them on a file it writes over as on one it makes: those bits go into the archive an image is built from, and an image built on Malix must be the one built on the host. And a build names its fifty files to one `exec`, where 63 was the most one took and the rest were dropped in silence: one takes 256 now, and says `-E2BIG` past that.

`selfhost/Makefile` is written for two makes: GNU's on the host, and Malix's own, described below. It uses variables, pattern rules, the automatic `$@`, `$<` and `$^`, prerequisites that only order (`| dirs`) and `.PHONY`; its recipes need `mkdir -p` and `tar -c` with several `-C`. The initrd it packs carries that tree again as `/src`, with the runtime objects in `/lib/mcc`, so that the image holds what a build on Malix starts from.

What the compiler's code costs, with everything else equal (QEMU `virt`, TCG):

| | gcc (`make build-gcc`) | mcc (`make build`) |
|---|---|---|
| the kernel's code | 190 KB | 290 KB |
| the image, `malix.img`: the kernel, the initrd and the payload | 3.6 MB | 4.4 MB |
| a hundred million turns of a loop, `memmove` of 8 KiB | 250 ms, 4 µs | 280 ms, 5 µs |
| `fork` and `exit`, `fork` and `exec` | 0.65 ms, 1.3 ms | 0.8 ms, 1.4 ms |

Before the register allocation and the inlining above, this table read 2.1 MB against 6.3 MB for the kernel's code and read-only data, 17 ms and 45 µs for the loop and the move, and 2.3 ms and 4.4 ms for the two calls of a process.

The larger frames of the compiler's code were why a thread's kernel stack grew to 32 KiB, in both builds. The deepest chain of calls a thread makes in the kernel is `exec`'s, through the file system: 6.2 KiB of frames as gcc builds it, 8.0 KiB as mcc does, with an interrupt able to nest on top. On 16 KiB the self-hosted kernel ran off the bottom of a stack as soon as Debian's bash ran a `#!` script, and the guard at the bottom of every stack halted the kernel. Two things changed. `exec` runs a chain of `#!` interpreters in a loop instead of calling itself for each one: by recursion, a chain four deep would have held 25 KiB of the self-hosted kernel's frames as the compiler made them then, and 17 KiB even of gcc's, by the sizes of them. And the stacks grew to 32 KiB, which is 2.5 MiB more memory for 160 threads. With the stacks filled with a pattern before each use and the deepest word written kept, the suites go 6.6 KiB deep as gcc builds the kernel and 12.9 KiB as mcc builds it, the most under busybox, and python3.13, with its threads, 10.5 KiB and 17.8 KiB: a thread of the self-hosted kernel has 14 KiB of its stack left under python3.

Every suite that takes a kernel runs against this image, `make test` and `make test-vm` among them, and `make vm-gui` opens its desktop in a macOS window. `make test-gcc-kernel` runs the same sixteen through the image gcc builds in its place: boot and smoke, demand paging and job control, SMP, ext2, networking and a datagram nobody reads, the GPU, the desktop with both kinds of input and on two CPUs, the desktop apps, USB, poll and sockets, Debian's busybox, bash, dash and python3, and the raw Image boot.

### The build tools (`user/bin/make.c`, `tar.c`, `cp.c`, `sha256sum.c`)

A build on Malix needs a make to read `selfhost/Makefile`, a tar to pack the initrd, a cp to move what is built, and a way to tell whether two builds are the same file. They are four programs of about 3,600 lines together, each written for what Malix's build needs and tried against the GNU tool of its name.

`make` is GNU make as far as that makefile goes. It reads variables, recursive and simple, assigned with `=`, `:=`, `::=`, `?=` and `+=`; the references, and the functions that work on words, `subst`, `patsubst`, `filter`, `wildcard`, `foreach` and the rest; rules with their prerequisites, the ones after a `|` that only order, pattern rules and `.PHONY`; and it brings the goals up to date in the order of the dependencies, by the time of each file's last change. The automatic variables `$@`, `$<`, `$^`, `$+`, `$?`, `$*` and `$|` are there, with their `D` and `F` forms, and so are `-C`, `-f`, `-n`, `-s`, `-k`, `-B` and `-q`. What it says is what GNU make says, word for word: the recipe line before it runs, `Nothing to be done`, the line a failed recipe stands on, and `overriding recipe` with both line numbers.

What it has not is what GNU make has a shell for. A recipe line runs as one command, `fork`, `exec` and `wait`, with its words cut as a shell would cut them outside quotes. A pipe, a redirection, a variable of the shell, a `cd`, or two commands on a line are refused with a word as to why; and the directives that turn a makefile into a program (`include`, `ifeq`, `define`, `call`, `shell`) are refused as well, never read as something else. So `selfhost/Makefile` keeps to what both makes read, and one file builds on the host and on Malix.

`tar` writes a ustar archive, and the same one for the same files on every system: the names in the order given and in the order of `strcmp` inside a directory, owner 0, the epoch for every time, and the permission bits as the files have them. That is GNU tar's archive with `--sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner --format=ustar --hard-dereference` to the byte, and those options are taken as what this tar is. `cp` copies as POSIX has it, with `-r` and `-p`; `sha256sum` prints the lines coreutils prints. An image built on Malix has to be the image built on the host, and these are what let a build say so: `sha256sum out/malix.img` is the same line on both.

The four run natively on the build host too, where they are tried against the GNU tools: `tools/mcc-host/rt_linux.c`, the freestanding runtime `mcc-host` runs on, has the functions of `ulibc` — `stat`, `readdir`, `fork`, `exec`, `waitpid`, the heap — so that a program of Malix's runs on Linux as it runs on Malix.

### Built on Malix (`make test-selfhost`, `make test-vm-selfhost`)

Inside a running Malix one command builds the whole system:

```sh
make -C /src
```

`/bin/make` reads `/src/Makefile`, the `selfhost/Makefile` the host builds with, and `/bin/mcc` compiles the kernel, the library and the runtime, and the 36 programs — `mcc`, `make` and `tar` among them, from the sources of the image they run in. `/bin/tar` packs the initrd, with the tree again as `/src` and the runtime objects in `/lib/mcc`, and `mcc -kernel` links `malix.img`. It all comes out in `/src/out`: `malix.img`, `malix.elf`, `initrd.tar` and `malix.map`, the bytes the host builds from the same tree with GNU make and `mcc-host`. `make` again compiles nothing. The tree lives in a ramfs, so what is built goes with the power unless it is put on the disk first: `make -C /src install` does that, and the next section says what it is for.

On the Apple Silicon board the kernel links for another board, at another address, which the makefile takes on its command line:

```sh
make -C /src BOARD_FLAGS=-DBOARD_APPLEVZ=1 KERNEL_BASE=0x70000000
```

Natively on Apple Silicon the build takes 4.4 s: 122 compiles and links, the compiler compiling itself among them, and under QEMU's emulation 21 s. It had taken four minutes on the hardware, nearly all of them in the C library's `malloc`, which looked through every block a program had ever taken to find a free one; the compiler takes 370,000 of them and frees hardly any, and came to visit 68 billion blocks in one compile of itself. The free blocks are a list of their own now (`t1test`'s `heap_stress` keeps it so), and the build takes the seconds above.

The image is a Malix whose kernel, programs and tools are all Malix's own, and booted it builds the same bytes again: the fixed point, an image that builds itself. `make test-vm-selfhost` does both builds natively on Apple Silicon and checks it; `make test-selfhost` does the first under QEMU and boots what was built through the smoke suite.

### Installed on its own disk (`make vm-disk`, `make test-vm-install`)

On the Apple Silicon board the window need not be given a kernel from this computer.  Inside Malix two commands put the kernel it just built where the window boots from, and start the machine again on it:

```sh
make -C /src BOARD_FLAGS=-DBOARD_APPLEVZ=1 KERNEL_BASE=0x70000000 install
reboot
```

`make install` copies the image to `/disk/malix.img` and writes its sha256 beside it, in `/disk/malix.img.sha256`. (`sha256sum -o FILE` writes its line to the file itself, since a recipe of Malix's `make` has no shell to redirect with.) The window boots an image only when the two agree. An install cut short, after the image or before its sum, leaves nothing that looks whole: the window says why, and starts the machine on the `--kernel` file instead. Without `--kernel` it refuses to start.

What makes the restart possible is in the kernel and the window together.  Virtualization.framework is given one kernel file, and a guest that resets is started again from that file, without a word to the window: a kernel installed since would never be booted.  So the window puts `reboot=host` on the kernel's command line, and a reboot then says on the console that the machine may be started again, and waits.  The window reads the words, stops the machine, reads the kernel from the disk again, and starts another, in the same window.  With no host coming, the firmware's reset is asked after three seconds, which is what a reboot is everywhere else (`make test-reboot-host`).

`make vm-disk` makes a disk with this computer's build installed on it, `build-applevz/malix.disk`, and `make vm-disk-gui` opens the window on it and nothing else.  On it, the two commands above leave the window running the kernel Malix built.

**Honest limits**: an install writes the image over the one before it, so one cut short leaves no kernel to boot on that disk until `make install` has run again, and the kernel that was there is gone: nothing keeps the last whole one.  A restart into a newly installed kernel is the native window's doing; under QEMU and on the Raspberry Pi a `reboot` is the firmware's reset, which boots what the loader was handed, and the Raspberry Pi's `/boot` is read-only FAT, where nothing can be installed.  The window reads the disk as `mke2fs` makes it for Malix, without a journal, and follows no symlink.

### Built with Debian's gcc, on Malix (`make test-toolchain`, `make test-gcc-build`)

Debian's toolchain runs on Malix as it is.  The gcc, binutils, GNU make and coreutils of the build container go onto an ext2 disk, under the paths Debian gives them, with bash, dash and busybox; gcc finds its parts with `-B` and the C library's headers and start files with `--sysroot`.  There it compiles and links a program against glibc's headers, `gcc -S`, `as`, `objcopy` and `readelf` do their work, GNU make builds a project with dash for its recipes and knows when it is up to date, and coreutils make a directory tree and take it away.  Every file is the bytes the host's tools make of the same files.

With the repository's tree beside the toolchain, the Makefile the host builds the reference image with runs on Malix too:

```sh
make -C /disk/malix USE_DOCKER=0 SHELL=/disk/bin/sh BUILD_EPOCH=0 \
     CC="gcc -B/disk/usr/lib/gcc/aarch64-linux-gnu/14/ -B/disk/usr/libexec/gcc/aarch64-linux-gnu/14/ -B/disk/usr/bin/" build-gcc
```

Debian's gcc compiles the kernel and the 36 programs and links them, and builds `mcc-host`, which compiles the runtime objects the image carries; `/src` is staged, GNU tar packs the initrd, and the kernel is linked: `malix.img`, `malix.elf` and `initrd.tar` are the bytes the host builds with the same compiler and the same epoch.  So Malix builds itself on Malix twice over: with its own compiler in 4.4 seconds, and with Debian's in two minutes on the hardware, eleven under emulation.

Four things stood in the way, and no more: the kernel's Linux ABI already had what the toolchain asks for.

- **An executable's mark.**  The kernel knew a Linux program by its marks (a note segment, a TLS segment, GNU in the byte for the OS's ABI) and ran everything else as one of Malix's own.  `mcc-host`, which gcc links with none of them, ran as a Malix program and went round in circles on its first file.  An executable of Malix's says so in that byte now, and everything else is a Linux program's.
- **`futimens`.**  glibc's `futimens` gives `utimensat` a null path with the descriptor, and the kernel read a path string whatever came: `touch` could not set a file's time.
- **Advice, attributes and `copy_file_range`.**  `ls` asks every file for an access list and a capability, `cp` offers advice on every file and begins each copy with `copy_file_range`.  Each was an unhandled syscall in the kernel's log, twice for every file `cp` copied.  The advice is taken as given; the rest are declined as Linux declines them for a file system without, without a word.
- **The loader.**  The Makefile looked for Debian's loader where Debian has it, and an image of Malix's has it in `/lib`: the image built on Malix lacked it.  The Makefile looks in both now.

### Other software, built on Malix (`make test-software`)

The section above builds Malix.  This one builds what is not Malix's.  Four packages, each taken as its release tarball, build on Malix with Debian's tools by the build system it ships with: `zlib` 1.4 by its `configure` script and `Makefile`, `lua` 5.4.9 by its `Makefile`, `tcc` 0.9.27 by its `configure` script and `Makefile`, and `dash` 0.5.12 by the `configure` that autoconf made and the `Makefile` that automake made.  The tarballs are fetched when the build image is made, and each is checked against a pinned sha256, the one the project publishes or Debian does.  On Malix, GNU tar unpacks one into the ramfs and its build runs there.  For zlib, under `/disk/bin/bash`:

```sh
cd /tmp && tar xf /disk/src/zlib-1.4.tar.gz && cd zlib-1.4
sh ./configure
make SHELL=/disk/bin/sh
make SHELL=/disk/bin/sh test
```

What each built runs there and does what it is for:

- **zlib**: `make test` passes its three tests, of the static library, the shared one and the 64-bit one.  `minigzip` compresses zlib's own tarball and decompresses it to the same bytes, and so does `minigzipsh` through `libz.so.1.4`.  The compressed file is the file the build container's zlib makes, to the byte.
- **lua**: runs a script of 125 lines that exercises the language and its libraries (closures, integer and float arithmetic, patterns, metatables, coroutines, `string.pack`, UTF-8, a module found on `package.path`, a seeded random generator, the sieve and eight queens), and `luac` compiles it to bytecode that says the same.  The bytecode is the build container's, to the byte.
- **tcc**: compiles a program of C to an executable and runs it, runs it from memory with `-run`, and the same program built by Debian's gcc says the same.  tcc compiles tcc, and the compiler it compiled says its version and compiles a program itself.  Then the part of tcc's own test suite that wants no reference from gcc passes: `hello`, `libtcc`, a program of variable-length arrays, the test of tcc's code against gcc's for the calling convention, the 84 programs of `tests2` and the 22 of `pp`.
- **dash**: runs a script of 175 lines of what a shell does (variables, patterns, functions and `local`, arithmetic, redirections and here documents, one of them exactly 4096 bytes, traps, a background job waited for, `set -e` and `set -u`), and says line for line what the dash built in the build container says, and what Debian's own `/bin/sh` says, down to the exit status 3 the script ends with.  `configure` found the same things on Malix as in the build container: the `config.h` it wrote is the same file.

`scripts/test_software.py` runs the script of each package twice, on Malix and in the build container, and compares what the two left on the disk: the bytes of a compressed file and of Lua bytecode, and the lines of everything else.  The builds are the first to have met `#! /bin/sh`: on Malix that is Malix's own shell, so `make` is given `SHELL=/disk/bin/sh`, autoconf's `configure` is told `CONFIG_SHELL=/disk/bin/sh` (or it goes looking for a POSIX shell at `/bin/sh`, finds one that answers, and runs itself with it) and `MAKE="make SHELL=/disk/bin/sh"`, for the makes it tries out itself to see whether they can follow an include or track a dependency, and tcc's `configure` is told where the C library is.  `uname` says `Malix`, which `config.guess` does not know: autoconf's `configure` needs `--build=aarch64-linux-gnu`.

**What it took.**  Nothing in the packages is changed.  Six things in the kernel were wrong or missing:

- **Symlinks.**  `symlinkat` read its arguments from the wrong registers, so no Linux program had made a link on Malix, and `lstat` and `readlink` could not see one.  zlib's `Makefile` makes two, `libz.so` and `libz.so.1`, in the ramfs.
- **A pipe that takes 4096 bytes at once.**  dash writes a here document of up to that much into a pipe without forking a writer for it.  Malix's pipe held 1024 bytes, and autoconf's `configure` stopped for ever at its first test program past a kilobyte.  A pipe holds sixteen pages now, as a pipe does on Linux.
- **`sigsuspend`.**  The signal that ended one never reached its handler, and dash's `wait` for a background job spun for ever, its child a zombie.
- **`splice`**, with which grep passes a pipe on; **`fchmodat2`**, with which tar sets the bits of every file it unpacks; and **`kill(pid, 0)`**, with which a shell asks whether a process is there.
- **`CTR_EL0` and the cache maintenance at EL0.**  libgcc's `__clear_cache` reads the one and runs the others, and `tcc -run` was killed at the read.
- **The page cache's owner table** had a place for each free page but was indexed by every frame of memory.  A process that used nearly all of the memory had its last pages looked up past the end of it, and the kernel panicked.  `sqlite` found it; the test ends by touching all but eight of the megabytes free and giving them back, and asking for two hundred more, which costs the program its life and the kernel nothing.

On the disk, the toolchain gained Debian's `sed`, `awk` and `cmp`, `gzip` and `bzip2` for tar, the C library's archives and link scripts for `-lm`, `-ldl`, `-lpthread` and `-lrt`, and `/disk/bin/gcc`: two lines of shell in front of Debian's gcc that give it the sysroot and the `-B`s.  It is first in the path the kernel gives a Linux program, so a Makefile that says `CC=gcc`, and a `configure` that looks for `gcc`, find a compiler that works.

**Time.**  Natively on Apple Silicon the four builds and what they built at work take 38, 21, 32 and 28 seconds.  Under emulation they take about 5, 4, 3 and 9 minutes, twenty in all, with the Docker VM to themselves.

**Honest limits**:

- Four packages, and no more.  `sqlite` was tried and left out.  Its amalgamation is one file of 271,000 lines: GNU `as` needs more memory for the assembly of it than Malix has (it grew its heap to 394 MiB and was killed), and under emulation the one compile of it would take hours.  Malix uses no more than 512 MiB of a machine's RAM.
- A build runs in the ramfs, `/tmp`: `rename` and symlinks are the ramfs's alone, and `ext2` on the disk has neither.  What is built goes with the power unless it is copied to the disk.
- Byte identity of the binaries is not claimed and not needed: paths differ, and what is compared is what they do.
- tcc's whole `make test` does not run: it makes its reference by compiling its own test file with gcc, and gcc 14 refuses that file's old-style declarations, in the build container as much as on Malix.
- Nothing is built with `make -j`.
- A program that asks for more memory than there is is killed as by a fault; the kernel says `[fault]`, and nothing more.

### What the tests prove

- **`make test-mcc-native`** (`scripts/test_mcc_native.py`): the 136 programs in `tests/mcc`, each compiled by `mcc-host` and by gcc against the same freestanding Linux runtime and run natively, must produce identical stdout and exit status. Every test also has to compile warning-free under `gcc -Wall -Wextra -Werror`. What the compiler must refuse is checked here too: a call to a function nothing has declared, and the words it is refused in.
- **`make test-mcc-emit`** (`tests/mcc-emit/emit_test.c`): the compiler is compiled into a program that makes every instruction form its generator emits, runs each on the build host's CPU and compares what it leaves with the value C makes — the operations on every integer type, constants, comparisons, casts, loads and stores at every kind of offset, the stack, the registers kept around a call, the branches, the start and the end of a function with every count of locals in registers and frames of every size the one instruction can say and one past it, and the block copy, 21,165 cases. An encoding wrong by one bit is found here in a second; the programs of `tests/mcc` find them one at a time.
- **Random programs against gcc** (`scripts/fuzz_mcc.py`, `scripts/gen_mcc_expr.py`): of a seed the generator makes a C program, always the same one, of statements in every shape the generator makes code for — locals in registers and in the frame, pointers, members, arrays, globals, every integer type, calls in any operand and around them, and small functions and functions of one call made where they are called. Nothing in an expression has a side effect, so whatever order the operands are made in, the state is one; after each statement a checkpoint hashes the whole of it and prints the word. The compiler under test and gcc (`-O0 -fwrapv`, for what overflows wraps in the code mcc makes) each build the program and the two must print the same words. A seed gcc refuses for a warning of its own is counted and left; one that differs, or does not end in two minutes, is kept as `SEED.c` in the directory `--keep` names, to be cut down from. In the build container, with the repository as the working directory: `python3 scripts/fuzz_mcc.py --from 1 --to 7000`, and `--mcc` names another compiler. 7,000 seeds are 6,458 the same, 542 refused by gcc and none different, for `mcc-host` and for the compiler it builds itself. `tests/mcc/expr_random.c` is seed 3 of it, with 110 statements, and is in the native suite.
- **`make test-bootstrap`** (`scripts/test_bootstrap.py`) boots Malix and checks the story on the target:
  1. `/bin/mcc` compiles a program to an object and an executable.
  2. `/bin/mcc` compiles `/src/mcc.c` into `mcc2`; `mcc2` compiles it into `mcc3`; `cmp` on Malix finds the two identical.
  3. `mcc2`'s object and executable for `cat.c` are identical to `/bin/mcc`'s.
  4. `/bin/mcc` compiles the 36 other userland programs. The 18 with comparable output (`echo`, `uname`, `ls`, `cat`, `sh` reading a script, `t1test`, the file utilities, `free`, `ps`, and the desktop programs, which stop at their first step because there is no display) run next to their gcc-built `/bin` counterparts and must print the same stdout and exit with the same status.
  5. The workload leaks no pages and the machine powers off cleanly.
  6. On the host, the images read back from the disk are byte for byte what `mcc-host` builds from the same sources, and `readelf` confirms the executable layout.

     Under QEMU TCG on an Apple Silicon host the two self-compiles take fifteen to twenty seconds each, and the 36 other programs fifteen.
- **`make test-as`** (`scripts/test_as.py`): the assembler against GNU `as`. Every record of `tests/asm/probes.txt` — 164 small files, each pinning one behaviour of GNU `as`: where `$x` and `$d` go, how a gap is padded, what a section's alignment becomes, where a literal pool lands, how a symbol difference resolves, what `.incbin` does, where the current position `.` counts from and where a section lies in the file — the eight themed files of `tests/asm` (moves, arithmetic, loads and stores, branches, system instructions, relocations, literal pools, and directives with the preprocessor and `.macro`), and Malix's own assembly files, `boot.S` once for each board, are assembled both ways, and every object must be the same bytes.
- **`make test-mcc-kernel`** (`scripts/test_mcc_kernel.py`): every C source of the kernel, with `ulibc.c`, compiles with `mcc` for each of the three boards.
- **`make test-ld`** (`scripts/test_ld.py`): the kernel's link. For each board the kernel's sources are compiled by `mcc`, and the objects are linked twice, by GNU `ld` with `kernel/linker.ld`, as the gcc build links them, and by `mcc -kernel`: the image must be the same bytes, and the ELF the same sections, segments, entry and symbols. The cases of `tests/ld` cover what the kernel does not happen to do — a `.text.boot` that is not in the first file, the sections of one file in another order than the script's, every way one file can name what another defines, a gap of a page inside `.data`, a kernel that is nothing but boot code — each assembled by GNU `as` and by `mcc` into the same bytes first. Then eight links that must fail, and the words they fail with. Last the same links made by the compiler that the compiler compiled: a program, and the kernel of each board, to the same bytes. Inside Malix every compiler is its own output, and this is where a fault in the compiler that only its own build shows comes out: a table read from one side of the call that moved it went unnoticed by gcc's compiler for a whole stage, and stopped its own at the first link.
- **`make test-make`** (`scripts/test_make.py`): Malix's make against GNU make 4.4, natively. `make.c` is built by gcc and by `mcc-host`, each linked with the host runtime, and each of 37 cases is played out three times in a tree of its own, by GNU make and by the two builds: what was printed on either stream, the status of every step, and the files left in the tree with their modes and their bytes must be the same. The cases cover the reading of a makefile (comments, a `#` kept by a backslash, values and recipes over the ends of their lines, CRLF endings, blank lines inside a recipe), the variables and the functions, pattern rules and the automatic variables, a rebuild after a source, a header or the makefile is touched, `-n`, `-q`, `-B`, `-k`, recipes that fail and a program that dies of a signal. Then twelve makefiles this make refuses, by the words it refuses them in.
- **`make test-tools`** (`scripts/test_tools.py`): `tar`, `cp` and `sha256sum`, built by gcc and by `mcc-host`, against GNU tar, GNU cp and coreutils, natively. A tree is laid out as the build lays one out, with files of thirteen sizes, modes that are not all one and times off the epoch; the archive must be GNU tar's to the byte, with GNU tar's options taken as this tar's own, a copy must have GNU cp's modes and, under `-p`, its times, and the hashes must be coreutils' lines, printed and, with `sha256sum -o FILE`, written to a file.
- **`make test-selfhost-build`** (`scripts/test_selfhost_build.py`): Malix's make builds Malix. The staged tree of `make selfhost` is laid out three times, and each copy is built by one make, GNU's and the two builds of Malix's, with the same `mcc-host`; after each of eighteen steps what the three said, the status they left, and every file of `out/` — 126 of them: the objects, the programs, the initrd, `malix.img` — must be the same bytes in the same modes. The tree the reference image carries in `/src` must be the one staged for the host's build, file for file, and the runtime objects it carries the ones this build links. The steps: a build from nothing, nothing to do, `-n`, `-q`, `-B`, a source touched, a program taken away, the makefile and a header touched, the library changed, a failing recipe, `-k`. Last the initrd is made again by Malix's `tar`, and is GNU tar's archive, 4.1 MB, to the byte.
- **`make test-selfhost-tools`** (`scripts/test_selfhost_tools.py`): the tools on Malix. A small project, a makefile in the words of `selfhost/Makefile` and two files of C and one of assembly, goes onto an ext2 disk with its files dated at the epoch; on a booted Malix, `make -C /disk/proj` builds it with `/bin/mcc`, the program runs, `make` again finds nothing to do, `touch` and `make` compile one file and link again, `cp` copies, `tar` packs what was built, and `sha256sum` tells what every file came to, on the terminal and, with `-o`, in a file. The host builds the same project with GNU make and `mcc-host` out of the same runtime objects and packs it with GNU tar: the lines printed on Malix must be coreutils', and the archive read back from the disk GNU tar's, to the byte. No page is leaked.
- **`make test-selfhost`** (`scripts/test_selfhost.py`): the claim itself, under QEMU. The default image boots with an empty ext2 disk, and `make -C /src` builds the kernel, the library and every program with `/bin/mcc`, packs the initrd and links `malix.img`. `make` again compiles nothing. The lines `sha256sum` prints on Malix for `malix.img`, `malix.elf`, `initrd.tar` and `malix.map` must be the lines coreutils prints for the host's `make selfhost`; the image and the ELF go to the disk with `cp`, are read back with `debugfs` and must be the host's to the byte; and the kernel Malix built boots through the smoke suite.
- **`make test-vm-selfhost`** (`scripts/test_vm_selfhost.py`): the same natively on Apple Silicon, and the fixed point. Boot one: the default image of the board builds all of Malix as above, to the host's four lines, and the image on the disk is the host's to the byte. Boot two: the image Malix built boots, its `/bin` has `mcc`, `make`, `tar`, `cp` and `sha256sum`, and on it `make -C /src` builds all of Malix again, to the same four lines. Nothing is emulated, so the two builds take seconds.
- **`make test-reboot-host`** (`scripts/test_reboot_host.py`): the kernel's side of a restart, under QEMU with `-no-reboot`. With `reboot=host` on the command line, `reboot` says the window's words on the console at once and nothing happens for three seconds, until the firmware's reset ends the machine: the kernel waits for a host that is not there. Without the token a reboot is the firmware's at once.
- **`make test-vm-install`** (`scripts/test_vm_install.py`): Malix installs itself, natively. Boot one: the default image with an empty disk, started with `--kernel`, and the window says the sha256 of the kernel it booted. `make -C /src` builds all of Malix; `make -C /src install` copies the image to `/disk/malix.img` and writes its sha256 beside it, and both are the host's build of the tree. Then `reboot`: the kernel asks, and in the same window the machine comes back from the disk, and the window says the sha256 of what it booted: the host's, the one Malix built. On it `make -C /src` builds the same bytes again, `install` and `reboot` bring the machine back from the disk a second time, and a `poweroff` ends the window. Then what keeps a machine off a kernel that is not whole: started with `--kernel` on a disk whose image does not agree with its sha256, and on one with no kernel, a reboot starts the machine on the `--kernel` file again and says why; with no `--kernel` such a disk is refused before any machine starts. In the end the disk boots by itself, with no `--kernel`; a disk made here by `make vm-disk`'s script boots by itself; and with a window the machine that comes back takes the place of the one before it in the same view.
- **`make test-toolchain`** (`scripts/test_toolchain.py`): Debian's toolchain on Malix.  gcc compiles two files against the C library's headers and links the program, which runs; `gcc -S`, `as`, `objcopy` and `readelf` work on what was built; GNU make builds the project with dash for its recipes and says it is up to date; coreutils make a tree, copy, list, `touch` and remove it, and find and grep look through it.  Every file must be the bytes the host's tools make of the same files, and the kernel must answer every syscall they ask for: an unhandled one in its log fails the test.
- **`make test-gcc-build`** (`scripts/test_gcc_build.py`): the Makefile on Malix.  With the repository's tree beside the toolchain, `make build-gcc` compiles the kernel and every program with Debian's gcc, builds `mcc-host`, stages `/src`, packs the initrd and links the reference `malix.img`, and `make` again has nothing to do.  The lines `sha256sum` prints on Malix for `malix.img`, `malix.elf` and `initrd.tar` must be the host's; the image and the ELF go to the disk with `cp`, are read back and compared to the byte; and the kernel Malix built boots through the smoke suite.
- **`make test-software`** (`scripts/test_software.py`): other software built on Malix.  zlib, lua, tcc and dash go onto the toolchain's disk as their release tarballs; GNU tar unpacks each on Malix, and each builds there by its own build system.  What each built runs there, and must be what the build container's tools build and run from the same script: the same bytes of a compressed file and of Lua bytecode, the same lines from a compiler, a shell and a test suite, the same answers from configure.  Debian's own `/bin/sh` runs the shell script too and must say the same.  Then a program touches all but eight of the megabytes free and gives the pages back, and one that asks for two hundred more is killed as the memory runs out, the kernel living on.
- **`make test-net-stress`** (`scripts/test_net_stress.py`): the network on two CPUs, and the same again on four. The interrupts of the devices come to CPU 0, whose handler answers every segment of TCP that arrives, while threads of other CPUs send and read at the same time. Under QEMU with a network, `netstress` and a partner on the host run an echo and a sink at once for six seconds (the echo in lock step, millions of pieces, while the sink's segments keep arriving), and then 2000 numbered records over UDP: the guest's numbers must be the host's, and no record may come twice, broken or lost. On the kernel from before the locks of the driver this came apart in its first burst ten times out of ten on two CPUs and ten out of ten on four, and on the window's own machine in its third. The exchange keeps inside what the stack gives (the limits below say what): the echo is in lock step, and the sink and the records go no further than the guest's word that they were taken.
- **`make test-gcc-kernel`**: the image `make build-gcc` makes, in place of the default one, through seventeen suites: smoke, job control, SMP, ext2, networking, a datagram nobody reads and the network under traffic both ways, the GPU, the desktop (virtio and USB input, and on two CPUs), the desktop apps, USB, poll and sockets, Debian's busybox, bash, dash and python3, and the raw Image boot. The default image is the self-hosted one, so every suite above runs on it already, and `make test-vm` boots it on the native Apple Silicon VM; this one is the reference held to the same.

**Honest limits**: the kernel and the programs of the default image are Malix's compiler's, and gcc's code is the smaller and the faster (the table above); `make build-gcc` makes gcc's image of the same tree. The compiler's code makes the kernel 56 percent larger than gcc's, and its frames are the deeper, which is why the kernel stacks are 32 KiB. Structs are passed by value through a reference to a copy and returned through a buffer of the caller: mcc's own convention, not the AAPCS64 register one (nothing in the runtime takes or returns a struct). `test-bootstrap` compares stdout and exit status only; the Malix shell cannot redirect stderr. A build on Malix writes its image into a ramfs, or into a disk that was formatted elsewhere and that Malix mounted: nothing on Malix makes a file system.

## Quick Start

Kernel and userland builds run inside Docker (`debian:trixie-slim` plus `make`, `gcc`, `binutils`, `libc6-dev`, `qemu-system-arm`, `python3`, `tar`, `e2fsprogs`, `dosfstools`, `mtools`, `busybox-static`, `curl`, `ca-certificates`, `bzip2`) transparently from macOS or Linux. On a machine that is not AArch64 the container cross-compiles, and runs the host's compiler, an AArch64 binary, through `qemu-user`.  The image also fetches the release tarballs of zlib, lua, tcc and dash, each checked against a pinned hash, for the software built on Malix. Native Apple Silicon VM execution additionally uses Xcode's `swiftc` and `Virtualization.framework`.

```bash
# Default QEMU virt build & interactive run
make build          # -> build/malix.elf and build/malix.img, built by Malix's own compiler (mcc-host)
make build-gcc      # -> build-gcc/malix.img: the reference image of the same tree, built by gcc
make run            # Boot interactively in QEMU ('poweroff' or Ctrl-A X to exit)
                    #   then, on Malix: make -C /src builds the whole system into /src/out

# Other targets
make raspi4b        # -> build-raspi4b/malix.img (Raspberry Pi 4B)
make sdcard         # -> build/sdcard.img: boot card for a Raspberry Pi 4B (MBR, FAT32 /boot, ext2 /disk)
make vm-build       # -> build-applevz/malix.img + build/malix-vm (macOS on Apple Silicon)
make vm-run         # Boot Malix natively on Apple Silicon via Virtualization.framework
                    #   then, on Malix: make -C /src BOARD_FLAGS=-DBOARD_APPLEVZ=1 KERNEL_BASE=0x70000000
make vm-gui         # Same, in a native macOS window: boots into the desktop
make vm-disk         # -> build-applevz/malix.disk: an ext2 disk with this build installed on it
make vm-disk-gui     # The window booting from that disk and nothing else
                    #   then, on Malix: make -C /src BOARD_FLAGS=-DBOARD_APPLEVZ=1 KERNEL_BASE=0x70000000 install
                    #                  and: reboot  (the machine comes back in the kernel Malix built)
make mcc-host       # -> build/mcc-host: the C compiler as a native Linux binary (the one thing gcc compiles)
make selfhost       # -> build-selfhost/src/out/malix.img: the build behind make build, on its own

# Automated test suites
make test           # Tier 1 boot, syscalls, filesystem, pipes, signals, /proc, vi, zero page leaks
make test-vmjob     # Tier 1 demand paging (anonymous and file mappings, page cache) and POSIX job control
make test-smp       # Tier 2 4-core SMP (-smp 4) parallel burn & stress test
make test-ext2      # Tier 2 virtio-blk + ext2 persistence + e2fsck -fn
make test-net       # Tier 2 virtio-net: ICMP ping, outbound wget, inbound httpd
make test-net-unbound # Tier 2 a datagram to a port nothing is bound to: the gateway's address is asked for and the guest goes on
make test-net-stress # Tier 2 the network with traffic both ways at once, on 2 and 4 CPUs: nothing lost, nothing twice, nothing broken
make test-gpu       # Tier 2 virtio-gpu (pinned 640x480): raycaster, rectangle blits, keyboard + tablet
make test-usb       # Tier 2 xHCI + USB HID keyboard and tablet on /dev/input
make test-poll-sock # Tier 2 poll(), named unix sockets, fcntl, tty ioctls, /proc/cmdline
make test-desktop   # Desktop: windows, focus, drag, typing and arrow keys, close box, menu (its button, a right click), cursor (virtio and USB input)
make test-desktop-smp # Desktop on 2 CPUs under a stream of USB input: poll wakes across CPUs, shell stays responsive
make test-busybox   # Tier 3 unmodified Debian busybox-static
make test-dyn       # Tier 3 unmodified Debian bash and dash, dynamically linked
make test-python    # Tier 3 unmodified Debian python3: threads, sockets, subprocess, ptys (1 and 4 vCPUs)
make test-mcc       # Tier 3 /bin/mcc compiling programs inside Malix
make test-bootstrap # Tier 3 self-hosting on Malix: mcc -> mcc2 -> mcc3 byte-identical, the userland rebuilt
make test-mcc-native # Tier 3 the 136 programs of tests/mcc compiled by mcc and by gcc behave the same (native)
make test-mcc-emit   # Tier 3 the instructions the generator emits, run on the CPU against what C makes (native)
make test-as         # Tier 3 the assembler: Malix's assembly and tests/asm byte-identical to GNU as
make test-mcc-kernel # Tier 3 every kernel C source compiles with mcc, for the three boards
make test-ld         # Tier 3 the kernel's link: GNU ld with kernel/linker.ld and mcc -kernel give the same image
make test-make      # Tier 3 Malix's make against GNU make: the same words, status and files in 37 cases (native)
make test-tools     # Tier 3 tar, cp and sha256sum against the GNU tools: the same archive, copy and hash lines (native)
make test-selfhost-build # Tier 3 Malix's make builds the staged tree as GNU make builds it: out/ the same bytes
make test-selfhost-tools # Tier 3 the tools on Malix: a project on a disk built, copied, packed and hashed there
make test-gcc-kernel # Tier 3 the suites that take a kernel, against the reference image gcc builds
make test-selfhost # Tier 3 the claim itself under QEMU: make -C /src on Malix builds malix.img to the host's bytes, and it boots
make test-vm-selfhost # Tier 4 the same natively on Apple Silicon, and the fixed point: the image builds itself
make test-reboot-host # Tier 4 a reboot asked of the host (reboot=host): the kernel says so and waits, and with no host the firmware's reset follows
make test-toolchain # Tier 3 Debian's gcc, binutils, GNU make and coreutils build a program on Malix: the host's bytes
make test-gcc-build # Tier 3 the reference image built on Malix with Debian's gcc: the host's bytes, and it boots
make test-software # Tier 3 zlib, lua, tcc and dash built on Malix by their own build systems and run there
make test-fdt       # Tier 4 FDT/DTB parser (virt, raspi4b, applevz)
make test-image     # Tier 4 ARM64 Image header, EL1/EL2 boot, self-relocation
make test-raspi4    # Tier 4 Raspberry Pi 4B 4-core QEMU boot (defaults + live DTB)
make test-apps      # Desktop apps: Files and Monitor under real input, exit paths, page leaks
make test-sdcard    # Tier 4 Raspberry Pi 4B SD card boot: SDHCI/SD card driver, MBR, FAT /boot, ext2 /disk
make test-vm        # Tier 4 native Apple Silicon VM (2 & 4 vCPUs, USB input, a right click in the desktop)
make test-vm-full   # Tier 4 native Apple Silicon VM with disk, network and GPU, persistence across reboot
make test-vm-install # Tier 4 Malix installs itself: make install puts the image it built on the disk, reboot boots it, in the same window

make test-all       # Every suite above that runs in Docker; on an Apple Silicon Mac also test-vm, test-vm-full,
                    #   test-vm-selfhost and test-vm-install
make clean-all      # Remove every build directory, the reference images' too
```

`test-net` and `test-python` bind host ports (18080, 18000/18181), so run them one at a time.

On GitHub, every push builds Malix and runs every suite above that runs in Docker (`.github/workflows/ci.yml`): an arm64 runner builds the image from the `Dockerfile` and runs `make test-all` in it, on a clean checkout with no build directory of an earlier day in it.  The result is the check on the commit, and the badge at the top of this page is its last run on `main`.  A run took about half an hour there at the outside before the software suite joined it, most of that the one suite in which Debian's gcc builds Malix on Malix under emulation; the four packages of `make test-software`, built on Malix under emulation as well, take about twice as long as that one.  The native suites need a Mac and are not run there.
