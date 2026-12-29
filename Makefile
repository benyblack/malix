DOCKER_IMAGE := malix-dev
BOARD        ?= virt

ifeq ($(BOARD),virt)
  BUILD_DIR        := build
  BOARD_CFLAGS     := -DBOARD_VIRT
  KERNEL_PHYS_BASE := 0x40200000
else ifeq ($(BOARD),raspi4b)
  BUILD_DIR        := build-raspi4b
  BOARD_CFLAGS     := -DBOARD_RASPI4B
  KERNEL_PHYS_BASE := 0x00080000
else ifeq ($(BOARD),applevz)
  BUILD_DIR        := build-applevz
  BOARD_CFLAGS     := -DBOARD_APPLEVZ=1
  KERNEL_PHYS_BASE := 0x70000000
else
  $(error Unsupported BOARD=$(BOARD); expected virt, raspi4b, or applevz)
endif

# The two builds of a board.  BUILD_DIR holds the image, which Malix's own
# compiler makes (make build), and what the host makes it with: mcc-host and
# the runtime objects it compiles for /lib/mcc.  GCC_DIR holds the image gcc
# makes of the same tree (make build-gcc): the reference.
GCC_DIR ?= $(BUILD_DIR)-gcc
LOCKORDER_DIR := $(BUILD_DIR)-lockorder

KERNEL_ELF    := $(BUILD_DIR)/malix.elf
KERNEL_IMG    := $(BUILD_DIR)/malix.img
GCC_ELF       := $(GCC_DIR)/malix.elf
GCC_IMG       := $(GCC_DIR)/malix.img
LOCKORDER_ELF := $(LOCKORDER_DIR)/malix.elf
LOCKORDER_IMG := $(LOCKORDER_DIR)/malix.img
INITRD_TAR   := $(GCC_DIR)/initrd.tar
DISK_IMG     := $(BUILD_DIR)/disk.img
MCC_HOST     := $(BUILD_DIR)/mcc-host
SDCARD_IMG   := build/sdcard.img
# The card of a Raspberry Pi with the system on it, and the image of that
# board the suites of the card take, which another build gives in their place
SDCARD_SYSTEM_IMG := build/sdcard-system.img
PI_ELF       ?= build-raspi4b/malix.elf
PI_IMG       ?= build-raspi4b/malix.img
# The runtime objects a program compiled on Malix is linked with, built by
# mcc-host: the objects the self-hosted build links, to the byte, so that a
# program compiled on Malix is the program a build of Malix makes.  mcc-host
# links with them on the host too.
MCC_RUNTIME := $(BUILD_DIR)/rootfs/lib/mcc/crt0.o \
               $(BUILD_DIR)/rootfs/lib/mcc/syscall.o \
               $(BUILD_DIR)/rootfs/lib/mcc/ulibc.o
MCC_HEADERS := user/lib/ulibc.h $(wildcard sysroot/include/*.h include/malix/*.h)
# Malix built by Malix (selfhost/Makefile): the image of the board
SELFHOST_DIR := $(if $(filter virt,$(BOARD)),build-selfhost,build-selfhost-$(BOARD))
SELFHOST_SRC := $(SELFHOST_DIR)/src
SELFHOST_IMG := $(SELFHOST_SRC)/out/malix.img
SELFHOST_ELF := $(SELFHOST_SRC)/out/malix.elf

QEMU         := qemu-system-aarch64
QEMU_FLAGS   := -M virt,gic-version=2 -cpu cortex-a53 -m 128M -smp 4 -nic none -nographic

HOST_OS      := $(shell uname -s)
HOST_ARCH    := $(shell uname -m)

# Detect whether we can build & run directly, or should delegate into Docker
ifeq ($(MALIX_IN_DOCKER),1)
  USE_DOCKER := 0
else ifeq ($(HOST_OS),Linux)
  ifeq ($(shell command -v $(QEMU) >/dev/null 2>&1 && echo yes),yes)
    USE_DOCKER := 0
  else
    USE_DOCKER := 1
  endif
else
  USE_DOCKER := 1
endif

ifeq ($(shell command -v aarch64-linux-gnu-gcc >/dev/null 2>&1 && echo yes),yes)
  CROSS_COMPILE := aarch64-linux-gnu-
else
  CROSS_COMPILE :=
endif

CC      := $(CROSS_COMPILE)gcc
LD      := $(CROSS_COMPILE)ld
OBJCOPY := $(CROSS_COMPILE)objcopy
OBJDUMP := $(CROSS_COMPILE)objdump

# How the compiler of the host is run where a recipe runs it.  It is a binary
# for AArch64, the machine the image is for.  On a machine of another kind
# the cross compiler makes it, and qemu-user runs it
MCC_RUN := $(if $(filter aarch64 arm64,$(shell uname -m)),,qemu-aarch64 )$(abspath $(MCC_HOST))

COMMON_CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Werror \
                 -MMD -MP \
                 -ffreestanding -nostdlib -nostartfiles \
                 -fno-pie -no-pie -fno-stack-protector \
                 -mgeneral-regs-only -mno-outline-atomics \
                 -fno-omit-frame-pointer -Iinclude

BUILD_EPOCH ?= $(shell date +%s)
EXTRA_KCFLAGS ?=
EXTRA_KERNEL_C_SRCS ?=
KCFLAGS := $(COMMON_CFLAGS) $(BOARD_CFLAGS) -Ikernel/include -DBUILD_EPOCH=$(BUILD_EPOCH) $(EXTRA_KCFLAGS)
UCFLAGS := $(COMMON_CFLAGS) -Iuser/lib
ASFLAGS := -Iinclude -Ikernel/include -I$(GCC_DIR)

# The conduits of psci.c are in psci_conduit.S: a .c and a .S of one name
# would build into one object.
KERNEL_ASM_SRCS := \
	kernel/arch/aarch64/boot.S \
	kernel/arch/aarch64/vectors.S \
	kernel/arch/aarch64/swtch.S \
	kernel/arch/aarch64/psci_conduit.S

# The BCM2711 SDHCI/SD-card driver only exists on the Raspberry Pi 4B board.
ifeq ($(BOARD),raspi4b)
KERNEL_SD_SRCS := kernel/drivers/sdhci.c
else
KERNEL_SD_SRCS :=
endif

KERNEL_C_SRCS := \
	kernel/arch/aarch64/mmu.c \
	kernel/arch/aarch64/psci.c \
		kernel/drivers/uart.c \
		kernel/drivers/rtc.c \
		kernel/drivers/pci.c \
		kernel/drivers/virtio_console.c \
	kernel/drivers/gic.c \
	kernel/drivers/timer.c \
	kernel/drivers/virtio.c \
	kernel/drivers/virtio_blk.c \
	kernel/drivers/virtio_net.c \
	kernel/drivers/virtio_gpu.c \
	kernel/drivers/virtio_input.c \
	kernel/drivers/input.c \
	kernel/drivers/xhci.c \
	kernel/drivers/usbhid.c \
	kernel/net.c \
	kernel/kmain.c \
	kernel/board.c \
	kernel/kprintf.c \
	kernel/kstring.c \
	kernel/fdt.c \
	kernel/spinlock.c \
	kernel/sleeplock.c \
	kernel/smp.c \
	kernel/mm.c \
	kernel/pagecache.c \
	kernel/blkdev.c \
	kernel/vm.c \
	kernel/kmalloc.c \
	kernel/trap.c \
	kernel/proc.c \
	kernel/elf.c \
	kernel/fs.c \
	kernel/filelock.c \
	kernel/tty.c \
	kernel/futex.c \
	kernel/poll.c \
	kernel/ext2.c \
	kernel/fat.c \
	kernel/procfs.c \
	kernel/syscall.c \
	kernel/linux_abi.c

KERNEL_OBJS := \
	$(patsubst %.S,$(GCC_DIR)/obj/%.o,$(KERNEL_ASM_SRCS)) \
	$(patsubst %.c,$(GCC_DIR)/obj/%.o,$(KERNEL_C_SRCS) $(KERNEL_SD_SRCS) $(EXTRA_KERNEL_C_SRCS)) \
	$(GCC_DIR)/obj/kernel/initrd.o

USER_LIB_OBJS := \
	$(GCC_DIR)/obj/user/lib/crt0.o \
	$(GCC_DIR)/obj/user/lib/syscall.o \
	$(GCC_DIR)/obj/user/lib/ulibc.o

# The desktop's client library, and the bitmap font only the desktop draws with
GUI_LIB_OBJS := \
	$(GCC_DIR)/obj/user/lib/gui.o \
	$(GCC_DIR)/obj/user/lib/font8x16.o

# The tools Malix builds itself with: its make, its tar, and cp and sha256sum
# to move what is built and to tell whether two builds are the same
BUILD_TOOLS := make tar cp sha256sum

USER_PROGS := init sh ls cat echo mkdir chmod rm touch ps uname free uptime date ntpdate poweroff reboot mv ln t1test t2test smptest kill sleep vi gfx ping httpd wget mcc cmp socktest netstress desktop gterm gfile gmon gstall \
             $(BUILD_TOOLS)
GUI_PROGS  := desktop gterm gfile gmon gstall
USER_BINS  := $(addprefix $(GCC_DIR)/rootfs/bin/,$(USER_PROGS))
DEPS       := $(KERNEL_OBJS:.o=.d) $(USER_LIB_OBJS:.o=.d) $(GUI_LIB_OBJS:.o=.d) \
              $(patsubst %,$(GCC_DIR)/obj/user/bin/%.d,$(USER_PROGS)) $(BUILD_DIR)/obj/host/mcc.d

.PHONY: all build build-gcc build-lockorder image raspi4b applevz vm-build vm-run vm-gui run sdcard sdcard-system \
        selfhost selfhost-stage test-gcc-kernel test-lockorder \
        vm-disk vm-disk-gui \
        test-selfhost test-vm-selfhost test-vm-install test-toolchain test-gcc-build test-reboot-host \
        test-software test-software-zlib test-software-lua test-software-tcc test-software-dash \
        test-software-memory \
        test test-ext2 test-net test-net-unbound test-net-stress test-net-tcp test-gpu test-desktop test-usb test-poll-sock test-signals test-race test-slowdisk test-desktop-load test-fifo test-leaks test-apps test-smp test-busybox test-mcc test-dyn \
        test-python test-fdt test-image test-raspi4 test-sdcard test-pi-card test-hardlink test-itimer test-git test-filelock test-sqlite test-identity test-posixtimer test-vim test-vm test-vm-full test-vm-net-stress test-vmjob test-bootstrap \
        mcc-host test-mcc-native test-as test-mcc-kernel test-ld test-all test-quick test-quick-core test-quick-tools \
        test-make test-tools test-selfhost-build test-selfhost-tools \
        clean clean-all docker-image docker-shell
.SECONDARY:

all: build

docker-image:
	docker build -t $(DOCKER_IMAGE) .

docker-ensure:
	@docker image inspect $(DOCKER_IMAGE) >/dev/null 2>&1 || docker build -t $(DOCKER_IMAGE) .

docker-shell: docker-ensure
	docker run --rm -it -v "$(CURDIR):/malix" $(DOCKER_IMAGE) bash

ifeq ($(USE_DOCKER),1)

build: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) build

# The image gcc makes of the same tree: the reference
build-gcc: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) build-gcc

# The lock-order witness build: gcc with -DLOCK_ORDER into build-lockorder/
build-lockorder: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) build-lockorder

image: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) image

raspi4b: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=raspi4b build

# Malix built by Malix, the build behind the default image, on its own
selfhost: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) selfhost

sdcard: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make sdcard

sdcard-system: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make sdcard-system

applevz: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=applevz build

vm-build: applevz
	$(MAKE) -C tools/malix-vm

vm-run: vm-build
	./build/malix-vm --kernel build-applevz/malix.img --cpus 4 --mem 128

vm-gui: vm-build
	./build/malix-vm --kernel build-applevz/malix.img --cpus 4 --mem 128 --net --gui

# A disk with Malix installed on it, as make install writes it on Malix: the
# image at the root of an ext2 disk with its sha256 beside it
vm-disk: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=applevz vm-disk

# The window, booting from that disk and nothing else: on it, make install
# and reboot come back in the kernel Malix built
vm-disk-gui: vm-disk
	$(MAKE) -C tools/malix-vm
	./build/malix-vm --disk build-applevz/malix.disk --cpus 4 --mem 128 --net --gui

test-vm: vm-build
	python3 scripts/test_vm.py

# Malix builds all of Malix on Malix, under QEMU: booted from the default
# image, make -C /src builds the kernel, the library and every program, to
# the bytes the host builds from the same tree, which are the bytes of the
# image it runs on
test-selfhost: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=virt test-selfhost

# The same natively on Apple Silicon, where it is quick, and the fixed
# point: the image built on Malix boots and builds the same bytes again
test-vm-selfhost: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=applevz build
	$(MAKE) -C tools/malix-vm
	python3 scripts/test_vm_selfhost.py

# Malix installs itself, natively: make install puts the image Malix built
# on the disk, a reboot starts the machine again from the disk, and what
# comes back is that image
# The network under the stress suite on the window's own machine: two CPUs
# and the NAT network, without the window
test-vm-net-stress: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=applevz build
	$(MAKE) -C tools/malix-vm
	python3 scripts/test_vm_net_stress.py

test-vm-install: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=applevz build
	$(MAKE) -C tools/malix-vm
	python3 scripts/test_vm_install.py

# Debian's toolchain on Malix: gcc, binutils, GNU make and coreutils, from
# the build container onto a disk, build a program there to the host's bytes
test-toolchain: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) test-toolchain

# The reference image built on Malix, with Debian's gcc: to the host's
# bytes, and the image boots.  The build takes three minutes under
# emulation
test-gcc-build: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) test-gcc-build

# Other software built on Malix with Debian's gcc: zlib, lua, tcc and dash,
# each by its own build system, to what the build host's tools build and run.
# The four builds take five minutes under emulation, one after another
test-software: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) test-software

# One package of them, or only what a build takes of the memory: the four
# take as long apart as together, so a CI runs them on machines of their own
test-software-zlib test-software-lua test-software-tcc test-software-dash test-software-memory: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) $@

# Every suite of make test-all but the two that are minutes of building
# under emulation; test-quick-core and test-quick-tools are its two halves,
# which CI runs on runners of their own beside the heavy builds
test-quick test-quick-core test-quick-tools: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) $@

# A reboot asked of the host (reboot=host): the kernel says so on the
# console and waits; with no host coming, the firmware's reset follows
test-reboot-host: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) test-reboot-host

test-vm-full: vm-build
	python3 scripts/test_vm_full.py

run: build
	docker run --rm -it -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) run

test: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test

test-ext2: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-ext2

test-vmjob: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-vmjob

test-net: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-net

test-net-unbound: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-net-unbound

test-net-stress: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-net-stress

test-net-tcp: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-net-tcp

test-gpu: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-gpu

test-desktop: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-desktop

test-desktop-smp: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-desktop-smp

test-apps: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-apps

test-usb: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-usb

test-poll-sock: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-poll-sock

test-signals: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-signals

test-race: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-race

test-fifo: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-fifo

# The clock of the machine at the boot, and the clock set from inside by
# Malix's date and by busybox's through the Linux ABI; the calendar against
# the host's own; ntpdate asking a time server on the host; and the time
# kept by the clock of the machine over a reboot
test-rtc: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-rtc

# The system on a disk: the disk is the root (root=vblk0), and /dev and /tmp
# the tree in RAM; a file made under /root is there when the machine is
# started again from the disk, and what was left in /tmp is not; the system
# builds itself on itself and installs the image to /boot, keeping the one
# before; that image is read from the disk on the host and booted from it;
# and the way back: a disk with no /bin/init, and a root= naming no disk
test-system: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-system

# Links on a disk: the host's, of every form, read by the guest, and the
# guest's, read by the host's debugfs; gone through at the end of a path and
# in the middle, with a relative target and an absolute one; ln -s, ls -l,
# cp -r and tar with them, and busybox's ln and readlink through the Linux
# ABI; e2fsck of the disk after links were made and removed; and a link of
# the tree of a system disk, built into the next image
test-symlink: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-symlink

# Hard links on a disk of ext2, with Debian's coreutils on the disk: Malix's
# ln and Debian's, through linkat; the count of a file's names as stat tells
# it; a descriptor holding a file whose names all went; and e2fsck -fn and
# debugfs read the disk after the stop
test-hardlink: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-hardlink

# The interval timers of a process, setitimer and getitimer: a program of the
# container's gcc, static, sets each of the three on Malix and counts the
# signals that come
test-itimer: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-itimer

# Debian's git, at the paths Debian gives it, on a system disk with the tree
# the image carries: /src, the source of Malix, becomes a repository on
# Malix (init, add, commit), status, log, fsck and ls-files say what they say
# of it, a file changed comes back from its object, and the host's debugfs
# reads the commit out of the disk after the stop; started again, a second
# commit is made on it
test-git: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-git

# File locks: fcntl's record locks, a process's on a range of a file, let go
# by the closing of any descriptor of it and by its death, with F_SETLKW
# waiting and a signal cutting the wait; and flock, the open file
# description's.  A program of the container's gcc, static, asks for what
# POSIX and Linux promise, between processes, threads, a fork and an exec
test-filelock: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-filelock

# The identity of a process: who it is, real, effective, saved and for files;
# what a user and what root may make of themselves by setuid and its kind;
# the bits of a file answering a user by its class on a disk and in the tree
# in RAM; a set-user-id file, access(2) by the real user, and the idiom of
# ncurses; and what the disk says of who owns what after the stop
test-identity: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-identity

# The timers of POSIX, and a signal that carries something: what timer_create
# refuses, SIGEV_NONE, one expiry and an interval, overruns counted while the
# signal is blocked, absolute times, SIGEV_THREAD_ID, glibc's own
# timer_create with its helper thread as vim uses it, sigqueue in order,
# rt_sigtimedwait's EAGAIN and EINTR, timer_delete, a timer dying with its
# process
test-posixtimer: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-posixtimer

# Debian's sqlite3, at the paths Debian gives it, on a system disk with the
# tree the image carries: tables, WAL, the interactive shell, blobs, FTS5,
# ATTACH and VACUUM; two processes on one database kept apart by the locks,
# one told database is locked; and the host's own sqlite reads the database
# after the stop
test-sqlite: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-sqlite

# Debian's vim on a system disk with the tree the image carries, its runtime
# and the entries of two terminals: in ex mode, on the screen (a command of
# the shell from the editor, the swap file, the syntax in colours, the help,
# recovery from the swap file, diff mode, Ctrl-Z and fg, viminfo, a file of
# 9880 lines); e2fsck -fn after the stop, and the files as the container's
# own vim makes them
test-vim: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-vim

# The disk starts the machine by itself: Debian's U-Boot (the package
# u-boot-qemu) as the firmware of QEMU's machine, the disk, and no kernel on
# the command line.  Its own boot flow finds the script in /boot of the system
# disk and starts the kernel; make -C /src install and reboot bring the
# machine back from the disk; and where the new image has no sum beside it,
# the script takes the one before
test-boot-disk: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-boot-disk

# No call keeps a page of the kernel's: each kind of call made thousands of
# times over, and the free pages the same after as before
test-leaks: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-leaks

test-slowdisk: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-slowdisk

test-desktop-load: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-desktop-load

test-smp: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-smp

test-busybox: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-busybox

test-dyn: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-dyn

test-python: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-python

test-bootstrap: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-bootstrap

mcc-host: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make mcc-host

test-mcc-native: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-mcc-native

test-as: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-as

test-mcc-kernel: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-mcc-kernel

test-ld: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-ld

test-make: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-make

test-tools: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-tools

test-selfhost-build: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-selfhost-build

test-selfhost-tools: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-selfhost-tools

# The suites that take a kernel, against the image gcc builds: the reference
test-gcc-kernel: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) test-gcc-kernel

# The kernel suites against the lock-order witness build (-DLOCK_ORDER)
test-lockorder: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=$(BOARD) test-lockorder

test-mcc: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-mcc

test-fdt: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-fdt

test-image: build
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-image

test-raspi4: raspi4b
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-raspi4

test-sdcard: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-sdcard

test-pi-card: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-pi-card

test-all: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make test-all
	@if [ "$(HOST_OS)" = "Darwin" ] && [ "$(HOST_ARCH)" = "arm64" ]; then \
		$(MAKE) test-vm test-vm-full test-vm-net-stress test-vm-selfhost test-vm-install; \
	fi

clean:
	rm -rf $(BUILD_DIR) $(GCC_DIR) $(LOCKORDER_DIR) $(SELFHOST_DIR)

clean-all:
	rm -rf build build-gcc build-lockorder build-raspi4b build-raspi4b-gcc build-raspi4b-lockorder \
	       build-applevz build-applevz-gcc build-applevz-lockorder \
	       build-selfhost build-selfhost-raspi4b build-selfhost-applevz

else

build: $(KERNEL_ELF) $(KERNEL_IMG)

build-gcc: $(GCC_ELF) $(GCC_IMG)

build-lockorder:
	$(MAKE) BOARD=$(BOARD) GCC_DIR=$(LOCKORDER_DIR) EXTRA_KCFLAGS=-DLOCK_ORDER EXTRA_KERNEL_C_SRCS=kernel/lockorder.c build-gcc

image: $(KERNEL_IMG)

raspi4b:
	$(MAKE) BOARD=raspi4b build

# Boot cards for the Raspberry Pi 4B: an MBR with a FAT32 boot partition
# (kernel8.img + config.txt) at LBA 2048 and an ext2 partition after it,
# with a few files at /disk on the one, and the tree of the system, as its
# root, on the other.  The directory of the image is made here: on a tree
# nothing was built in yet it does not exist.
sdcard: raspi4b
	@mkdir -p $(dir $(SDCARD_IMG))
	python3 scripts/make_sdcard.py $(SDCARD_IMG) build-raspi4b/malix.img

sdcard-system: raspi4b
	@mkdir -p $(dir $(SDCARD_SYSTEM_IMG))
	python3 scripts/make_sdcard.py $(SDCARD_SYSTEM_IMG) $(PI_IMG) --system $(PI_ELF)

applevz:
	$(MAKE) BOARD=applevz build

# A disk with the system on it: a partition table, the tree the image carries
# as files of the ext2 filesystem of its first partition, the image in the
# /boot of it and a boot script beside it.  The window boots it as it is, the
# partition being the root of what it boots; under QEMU, Debian's U-Boot as
# the firmware starts it by the script; and what is made in it is kept
vm-system: docker-ensure
	docker run --rm -v "$(CURDIR):/malix" $(DOCKER_IMAGE) make BOARD=applevz system

vm-system-gui: vm-system vm-build
	./build/malix-vm --disk build-applevz/malix-system.img --cpus 4 --mem 128 --net --gui

vm-build: applevz
	@if [ "$(HOST_OS)" = "Darwin" ]; then $(MAKE) -C tools/malix-vm; else echo "Note: tools/malix-vm requires macOS host"; fi

vm-run:
	./build/malix-vm --kernel build-applevz/malix.img --cpus 4 --mem 128

vm-gui:
	./build/malix-vm --kernel build-applevz/malix.img --cpus 4 --mem 128 --net --gui

vm-disk: applevz
	python3 scripts/make_disk.py build-applevz/malix.disk build-applevz/malix.img

vm-disk-gui: vm-disk
	$(MAKE) -C tools/malix-vm
	./build/malix-vm --disk build-applevz/malix.disk --cpus 4 --mem 128 --net --gui

# The system on a disk, build/malix-system.img: the tree the image carries,
# read out of the image itself, and the image in its /boot with its sha256.
# Booted with root=vblk0 (make vm-system-gui does it on a Mac; under QEMU,
# -append root=vblk0) the disk is the root, and what is made on the machine
# is kept there
system: build
	python3 scripts/install.py $(KERNEL_ELF) $(KERNEL_IMG) $(BUILD_DIR)/malix-system.img

test-vm:
	python3 scripts/test_vm.py

test-vm-selfhost:
	$(MAKE) BOARD=applevz build
	$(MAKE) -C tools/malix-vm
	python3 scripts/test_vm_selfhost.py

test-vm-install:
	$(MAKE) BOARD=applevz build
	$(MAKE) -C tools/malix-vm
	python3 scripts/test_vm_install.py

test-vm-full:
	python3 scripts/test_vm_full.py

test-vm-net-stress:
	$(MAKE) BOARD=applevz build
	$(MAKE) -C tools/malix-vm
	python3 scripts/test_vm_net_stress.py

# The kernel's side of a restart asked of the host (reboot=host), under QEMU
# with -no-reboot, where the firmware's reset ends the machine: the words
# come at once, the reset three seconds after them
test-reboot-host: $(KERNEL_ELF)
	python3 scripts/test_reboot_host.py $(KERNEL_ELF)

# The image has no time of its own in it: the kernel's clock counts from the
# epoch the command line names, so QEMU is given the time of now
run: $(KERNEL_ELF)
	@echo "Booting Malix in QEMU (Ctrl-A then X to exit, or run 'poweroff')..."
	$(QEMU) $(QEMU_FLAGS) -kernel $(KERNEL_ELF) -append "epoch=$(shell date +%s)"

test: $(KERNEL_ELF)
	python3 scripts/smoke_test.py $(KERNEL_ELF)

test-ext2: $(KERNEL_ELF) $(DISK_IMG)
	python3 scripts/test_ext2.py $(KERNEL_ELF)

test-vmjob: $(KERNEL_ELF)
	python3 scripts/test_vmjob.py $(KERNEL_ELF)

test-net: $(KERNEL_ELF)
	python3 scripts/test_net.py $(KERNEL_ELF)

# A datagram to a port nothing is bound to, from a host on another network:
# the answer needs the gateway's address, and the receive path must not wait
# for it.  The other end of the guest's network is the script's own socket.
test-net-unbound: $(KERNEL_ELF)
	python3 scripts/test_net_unbound.py $(KERNEL_ELF)

# Traffic both ways at once, on two CPUs and then on four: the handler of
# CPU 0 answers what arrives while threads of other CPUs send and read, and
# what crosses must come through whole
test-net-stress: $(KERNEL_ELF)
	python3 scripts/test_net_stress.py $(KERNEL_ELF)

# The sender of the guest's TCP against a host whose behaviour is scripted
# (scripts/netwire.py is the other end of the wire): a segment, an answer, a
# FIN or a SYN lost on the way, a window shut and opened, a segment or a FIN
# sent twice, a segment past the window, a peer gone silent
test-net-tcp: $(KERNEL_ELF)
	python3 scripts/test_net_tcp.py $(KERNEL_ELF)

test-gpu: $(KERNEL_ELF)
	python3 scripts/test_gpu.py $(KERNEL_ELF)

# The desktop, once with virtio keyboard and tablet and once with qemu-xhci
# and USB keyboard and tablet: the same /dev/input stream either way
test-desktop: $(KERNEL_ELF)
	python3 scripts/test_desktop.py $(KERNEL_ELF) --input virtio
	python3 scripts/test_desktop.py $(KERNEL_ELF) --input usb

# The desktop under -smp 4 with a stream of USB input: every poll wake from
# one CPU must let a poller on another sleep again (a livelock here froze
# the system), and the shell must keep answering throughout
test-desktop-smp: $(KERNEL_ELF)
	python3 scripts/test_desktop_smp.py $(KERNEL_ELF)

test-apps: $(KERNEL_ELF)
	python3 scripts/test_apps.py $(KERNEL_ELF)

test-usb: $(KERNEL_ELF)
	python3 scripts/test_usb.py $(KERNEL_ELF)

test-poll-sock: $(KERNEL_ELF)
	python3 scripts/test_poll_sock.py $(KERNEL_ELF)

# Linux signal masks and waits (rt_sigprocmask, rt_sigaction sa_mask,
# rt_sigpending, sigsuspend, pselect6, ppoll, epoll_pwait, nanosleep and
# SIGSTOP/SIGCONT) and GNU make -j4's pipe job server, on 1 and 4 CPUs
test-signals: $(KERNEL_ELF)
	python3 scripts/test_signals.py $(KERNEL_ELF)

# Races on four CPUs: eight processes over one filesystem (files made,
# truncated, removed and renamed; the same files read and mapped cold;
# checked appends; fork and exec in a storm, reaped out of sigsuspend; a
# pipe and a socketpair under pselect and a storm of signals), GNU make
# -j4 over all of it, and the disk read back here with debugfs and e2fsck
test-race: $(KERNEL_ELF)
	python3 scripts/test_race.py $(KERNEL_ELF)

# Named pipes: mknod and mkfifo, what a program, a shell script and GNU
# make's job server see of a fifo in the tree in RAM and on the disk
test-fifo: $(KERNEL_ELF)
	python3 scripts/test_fifo.py $(KERNEL_ELF)

test-leaks: $(KERNEL_ELF)
	python3 scripts/test_leaks.py $(KERNEL_ELF)

# The time: QEMU's PL031 clock, which says the host's time, at the boot; the
# clock set by date -s and by busybox's date -s (clock_settime); a file's
# time under ls -l; six days of the calendar against datetime's; what date
# refuses; ntpdate against a server of the suite on the host, on 10.0.2.2;
# the clock of the machine keeping the time over a reboot; and ntp=<address>
# on the command line, which makes init ask at the boot
test-rtc: $(KERNEL_ELF)
	python3 scripts/test_rtc.py $(KERNEL_ELF)

# A disk is made with the tree the kernel under test carries, read out of its
# ELF between the two symbols the kernel unpacks from, so that it is the
# system of that very image on whichever of the three builds; it is booted
# with root=vblk0 twice, make -C /src install runs on it, the image it put in
# /boot is read back with debugfs and booted, and two disks that are no root
# are booted for the way back
test-system: $(KERNEL_ELF) $(KERNEL_IMG)
	python3 scripts/test_system.py $(KERNEL_ELF) $(KERNEL_IMG)

# A disk is made on the host with links of every form on it: one with its
# target in the inode and one with a block of its own, one naming a
# directory, one gone through in the middle of a path, one with an absolute
# target, one naming nothing and one naming another link.  The guest reads
# them and makes its own with ln -s, cp -r copies them as links and tar
# archives them as GNU tar does, to the byte; links are removed, one with a
# target of one character whose word is the number of a block the disk uses,
# and e2fsck -fn and debugfs read the disk.  A
# link made in the tree of a system disk is built into the next image, and
# is a link in the tree that image carries
test-symlink: $(KERNEL_ELF) $(KERNEL_IMG)
	python3 scripts/test_symlink.py $(KERNEL_ELF) $(KERNEL_IMG)

# Hard links on a disk of ext2, with Debian's coreutils on the disk: Malix's
# own ln and Debian's through linkat, the count told by stat, a link of a link
# with and without the flag that follows, a descriptor holding a file whose
# names all went, and the disk read by the host after two stops
test-hardlink: $(KERNEL_ELF)
	python3 scripts/test_hardlink.py $(KERNEL_ELF)

# The interval timers of a process: the real one raises SIGALRM when due and
# again every interval; the virtual and the profiling ones count the ticks the
# process runs.  A program of the container's gcc, linked static, goes on a
# disk with the toolchain and runs on Malix
test-itimer: $(KERNEL_ELF)
	python3 scripts/test_itimer.py $(KERNEL_ELF)

# Debian's git on a system disk: the source of Malix is made a git repository
# on Malix.  git init, add -A and commit of the 154 files of /src; status
# clean, log, fsck, count-objects and ls-files; a file changed is seen and
# comes back from its object; e2fsck -fn and debugfs after the stop; a second
# boot finds the repository and commits to it
test-git: $(KERNEL_ELF) $(KERNEL_IMG)
	python3 scripts/test_git.py $(KERNEL_ELF) $(KERNEL_IMG)

# File locks on a disk of ext2 and on the tree in RAM: a lock of the
# process's own, one set over another, a range unlocked inside one, a length
# of zero; F_GETLK telling another process's lock; a waiter let in by a
# close, by a death, by the closing of a dup; a child of fork with none; the
# threads of a process sharing them; F_SETLKW waiting and cut short by a
# signal; flock shared and exclusive, through dup and fork, gone with the
# last descriptor; exec; and what is EINVAL and EBADF
test-filelock: $(KERNEL_ELF)
	python3 scripts/test_filelock.py $(KERNEL_ELF)

test-identity: $(KERNEL_ELF)
	python3 scripts/test_identity.py $(KERNEL_ELF)

test-posixtimer: $(KERNEL_ELF)
	python3 scripts/test_posixtimer.py $(KERNEL_ELF)

# Debian's sqlite3 on a system disk: arithmetic and a recursive query; a
# table on the disk, read by the next process, integrity_check; WAL and a
# checkpoint; the locks between two processes, in the rollback journal and in
# WAL; a sort of 1.2 million rows, FTS5, ATTACH, VACUUM, blobs; the
# interactive shell; e2fsck -fn after the stop and the host's sqlite on it
test-sqlite: $(KERNEL_ELF) $(KERNEL_IMG)
	python3 scripts/test_sqlite.py $(KERNEL_ELF) $(KERNEL_IMG)

# Debian's vim on a system disk: --version; edits in ex mode, one as the
# container's own vim makes it byte for byte; the screen with a command of
# the shell from the editor and its swap file, a line put in and :w; the
# syntax of C in colours; the help in a split; recovery from the swap file of
# a vim killed; diff mode; Ctrl-Z, jobs and fg; viminfo; a file of 9880
# lines; e2fsck -fn after the stop and the files read back
test-vim: $(KERNEL_ELF) $(KERNEL_IMG)
	python3 scripts/test_vim.py $(KERNEL_ELF) $(KERNEL_IMG)

# A system disk as make system makes it, started with U-Boot as the firmware
# and nothing else on the command line, and no key pressed: U-Boot's own boot
# flow finds /boot/boot.scr, and the kernel comes up with the partition as
# the root.  make -C /src install and a reboot bring the machine back from the
# disk in the image the system built, and e2fsck is clean after the stop.
# Where the new image has no sum beside it, the script takes the one before,
# though the new one be no image; where a sum stands beside the new one, it
# is taken, and nothing comes up where it is no image: the sum is not
# computed there
test-boot-disk: $(KERNEL_ELF) $(KERNEL_IMG)
	python3 scripts/test_boot_disk.py $(KERNEL_ELF) $(KERNEL_IMG)

# The desktop under a build on four CPUs: GNU make -j4 with Debian's gcc has
# all four, and meanwhile keys, pointer moves and clicks go into the desktop,
# the shell is pinged without a pause, and a program says how late each of its
# sleeps of ten milliseconds was.  The same is measured first with nothing
# else running, and is what the times under the build are held to
test-desktop-load: $(KERNEL_ELF)
	python3 scripts/test_desktop_load.py $(KERNEL_ELF)

# A disk that answers slowly: QEMU's monitor lets the drive do one block in
# two seconds, and a file of it is hashed in the guest; and one block in
# sixteen, past what the block driver waits, after which nothing more is
# asked of the disk and the machine still stops
test-slowdisk: $(KERNEL_ELF)
	python3 scripts/test_slowdisk.py $(KERNEL_ELF)

test-smp: $(KERNEL_ELF)
	python3 scripts/test_smp.py $(KERNEL_ELF)

test-busybox: $(KERNEL_ELF)
	python3 scripts/test_busybox.py $(KERNEL_ELF)

test-dyn: $(KERNEL_ELF)
	python3 scripts/test_dyn.py $(KERNEL_ELF)

# The threading stages only reveal their races with real parallelism: the
# suite runs on one vCPU and again on four.
test-python: $(KERNEL_ELF)
	python3 scripts/test_python.py $(KERNEL_ELF)
	python3 scripts/test_python.py $(KERNEL_ELF) --smp4

# Self-hosting: boot the system and rebuild the compiler on it.  On the host
# mcc-host links what Malix built against the runtime objects of /lib/mcc,
# which the default build keeps in its own tree and not under build/: they
# are made for this suite.
test-bootstrap: $(KERNEL_ELF) $(MCC_HOST) $(MCC_RUNTIME)
	python3 scripts/test_bootstrap.py $(KERNEL_ELF) $(MCC_HOST) $(SELFHOST_SRC)/include

# mcc-host: the same compiler as a native Linux binary, a cross-compiler for
# the Malix target (tools/mcc-host is the freestanding runtime it runs on)
mcc-host: $(MCC_HOST)

$(BUILD_DIR)/obj/host/mcc.o: user/bin/mcc.c $(MCC_HEADERS)
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -c $< -o $@

$(BUILD_DIR)/obj/host/rt_linux.o: tools/mcc-host/rt_linux.c user/lib/ulibc.h sysroot/include/*.h \
                                     include/malix/*.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -Wall -Wextra -Werror -ffreestanding -fno-builtin -mgeneral-regs-only \
		-fno-stack-protector -Iuser/lib -Isysroot/include -Iinclude -c $< -o $@

$(BUILD_DIR)/obj/host/crt0_linux.o: tools/mcc-host/crt0_linux.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@

$(MCC_HOST): $(BUILD_DIR)/obj/host/mcc.o $(BUILD_DIR)/obj/host/rt_linux.o $(BUILD_DIR)/obj/host/crt0_linux.o
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -Wl,--build-id=none -Wl,-z,noexecstack -o $@ $^
	@ls -lh $@

# Every tests/mcc/*.c built by mcc-host and by gcc, run natively: same output
test-mcc-native: $(MCC_HOST)
	python3 scripts/test_mcc_native.py --mcc $(MCC_HOST)

# The compiler's emitters on the CPU of the build host: the compiler is
# compiled into tests/mcc-emit/emit_test.c, which makes every instruction
# form its generator emits, runs each and compares with what C makes
test-mcc-emit: user/bin/mcc.c user/lib/ulibc.h sysroot/include/*.h include/malix/*.h \
               tests/mcc-emit/emit_test.c
	@mkdir -p $(BUILD_DIR)
	$(CC) -O1 -Wall -Wextra -Werror -ffreestanding -fno-builtin -std=gnu11 \
		-Iuser/lib -Isysroot/include -Iinclude -Iuser/bin tests/mcc-emit/emit_test.c \
		-o $(BUILD_DIR)/mcc-emit-test
	$(BUILD_DIR)/mcc-emit-test

# The assembler against GNU as: the same files both ways, the same bytes
test-as: $(MCC_HOST)
	python3 scripts/test_as.py --mcc $(MCC_HOST)

# Every C source of the kernel reads with mcc, for every board
test-mcc-kernel: $(MCC_HOST)
	python3 scripts/test_mcc_kernel.py --mcc $(MCC_HOST)

# The kernel's link against GNU ld: the kernel compiled by mcc and linked by
# both, the same image, sections, segments and symbols
# A program is linked with the runtime objects of the image, built by mcc-host
test-ld: $(MCC_HOST) $(MCC_RUNTIME)
	python3 scripts/test_ld.py --mcc $(MCC_HOST)

# The tools Malix builds itself with, against the GNU tools of their names,
# natively: each built by gcc and by mcc on the host runtime
test-make: $(MCC_HOST)
	python3 scripts/test_make.py --mcc $(MCC_HOST)

test-tools: $(MCC_HOST)
	python3 scripts/test_tools.py --mcc $(MCC_HOST)

# Malix's make builds the tree an image carries as GNU make builds it: the
# same words, and out/ the same bytes, after every kind of step.  What the
# reference image carries for a build on Malix is held against the build
test-selfhost-build: selfhost-stage build-gcc $(MCC_HOST) $(MCC_RUNTIME)
	python3 scripts/test_selfhost_build.py --mcc $(MCC_HOST)

# The tools on Malix: a project on a disk is built there by make and
# /bin/mcc, copied by cp, packed by tar and hashed by sha256sum, and comes
# to what the host's tools come to
test-selfhost-tools: $(KERNEL_ELF) $(MCC_HOST) $(MCC_RUNTIME)
	python3 scripts/test_selfhost_tools.py $(KERNEL_ELF) $(BUILD_DIR)/rootfs/lib/mcc $(MCC_HOST)

test-mcc: $(KERNEL_ELF)
	python3 scripts/test_mcc.py $(KERNEL_ELF)

test-fdt:
	sh scripts/test_fdt.sh

test-image: $(KERNEL_IMG)
	python3 scripts/test_image.py $(KERNEL_IMG)

test-raspi4:
	$(MAKE) BOARD=raspi4b build
	python3 scripts/test_raspi4.py build-raspi4b/malix.img

test-sdcard: sdcard
	python3 scripts/test_sdcard.py $(SDCARD_IMG) build-raspi4b/malix.img

# The card of a Raspberry Pi as the system of the machine: the suite makes
# its own card of the two images, so that another build of them is asked for
# by PI_ELF and PI_IMG.
test-pi-card: raspi4b
	python3 scripts/test_pi_card.py $(PI_IMG) $(PI_ELF)

# The suites of test-all, by what a run of them costs.  Everything but the
# two that are minutes of building under emulation is TEST_QUICK, split into
# two balanced halves (TEST_QUICK_CORE and TEST_QUICK_TOOLS) so CI
# (.github/workflows/ci.yml) runs jobs of similar length side by side
TEST_QUICK_CORE  := test test-vmjob test-smp test-ext2 test-net test-net-unbound test-net-stress test-net-tcp \
                    test-gpu test-desktop test-desktop-smp test-apps test-usb test-poll-sock test-signals test-race test-slowdisk \
                    test-desktop-load test-fifo test-leaks test-rtc test-system test-symlink \
                    test-boot-disk
TEST_QUICK_TOOLS := test-busybox test-mcc test-dyn test-python test-bootstrap test-mcc-native test-as \
                    test-mcc-kernel test-ld test-make test-tools test-selfhost-build test-selfhost-tools \
                    test-selfhost test-toolchain test-hardlink test-itimer test-git test-filelock test-sqlite test-identity test-posixtimer test-vim test-reboot-host test-fdt test-image test-raspi4 test-sdcard \
                    test-pi-card
TEST_QUICK       := $(TEST_QUICK_CORE) $(TEST_QUICK_TOOLS)

test-quick-core: $(TEST_QUICK_CORE)
test-quick-tools: $(TEST_QUICK_TOOLS)
test-quick: $(TEST_QUICK)

test-all: test-quick test-gcc-build test-software

$(DISK_IMG):
	@mkdir -p $(dir $@)
	dd if=/dev/zero of=$@ bs=1M count=16 status=none
	mke2fs -t ext2 -b 4096 -F -q $@

clean:
	rm -rf $(BUILD_DIR) $(GCC_DIR) $(LOCKORDER_DIR)

clean-all:
	rm -rf build build-gcc build-lockorder build-raspi4b build-raspi4b-gcc build-raspi4b-lockorder \
	       build-applevz build-applevz-gcc build-applevz-lockorder

# --- The reference build, by gcc ---

$(GCC_DIR)/obj/user/lib/%.o: user/lib/%.S
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -c $< -o $@

$(GCC_DIR)/obj/user/lib/%.o: user/lib/%.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -c $< -o $@

$(GCC_DIR)/obj/user/bin/%.o: user/bin/%.c
	@mkdir -p $(dir $@)
	$(CC) $(UCFLAGS) -c $< -o $@

# Beyond ulibc, the desktop's clients link the client library and the desktop
# links the font as well
PROGRAM_LIBS = $(if $(filter $(notdir $@),$(GUI_PROGS)),$(GCC_DIR)/obj/user/lib/gui.o )\
               $(if $(filter $(notdir $@),desktop),$(GCC_DIR)/obj/user/lib/font8x16.o )

$(addprefix $(GCC_DIR)/rootfs/bin/,$(GUI_PROGS)): $(GCC_DIR)/obj/user/lib/gui.o
$(GCC_DIR)/rootfs/bin/desktop: $(GCC_DIR)/obj/user/lib/font8x16.o

# An executable of Malix's says so in its ELF header, in the byte for the
# OS's ABI (ELFOSABI, at offset 7): the kernel takes a file without it for a
# Linux program's.  The compiler writes the byte itself (user/bin/mcc.c); ld
# has no word for it, so it is written over the header ld wrote.  255 is
# \377, which is ELFOSABI_STANDALONE
$(GCC_DIR)/rootfs/bin/%: $(GCC_DIR)/obj/user/bin/%.o $(USER_LIB_OBJS) user/user.ld
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -T user/user.ld -Wl,--build-id=none -Wl,-z,noexecstack -Wl,-z,max-page-size=4096 -Wl,--no-warn-rwx-segments \
		$(GCC_DIR)/obj/user/lib/crt0.o \
		$< \
		$(GCC_DIR)/obj/user/lib/syscall.o \
		$(GCC_DIR)/obj/user/lib/ulibc.o \
		$(PROGRAM_LIBS) \
		-o $@
	printf '\377' | dd of=$@ bs=1 seek=7 count=1 conv=notrunc status=none

# --- The initrd of the reference image ---

# Debian's dynamic loader (PT_INTERP target of every Debian binary) ships in
# the initrd at the exact interp path when the build environment provides it;
# libraries themselves stay on the ext2 disk (found via LD_LIBRARY_PATH).
# It is where Debian has it, where the cross C library of a machine of
# another kind has it, or where an image of Malix's has it, so that a build on
# Malix carries it on from the image it runs
LD_LINUX_SRC ?= $(firstword $(wildcard /lib/aarch64-linux-gnu/ld-linux-aarch64.so.1 \
                              /lib/ld-linux-aarch64.so.1 \
                              /usr/aarch64-linux-gnu/lib/ld-linux-aarch64.so.1))

# --- What the reference image carries for a build on Malix: the tree in /src ---
# Guest layout:  /src/Makefile  /src/bin/*.c  /src/lib/*  /src/include/*.h
#                /src/include/malix/*.h  /src/kernel/**  /src/etc/*  /lib/mcc/*.o
# The tree is the one selfhost/Makefile builds, staged by the script that
# stages it for the host's build of it: an image holds what a build on
# Malix starts from.  It is staged again, into an empty directory, when
# any of the sources changes.
PAYLOAD := $(GCC_DIR)/rootfs/src
PAYLOAD_SRCS := $(shell find kernel -type f) $(wildcard user/bin/*.c user/lib/*.c user/lib/*.S \
                sysroot/include/*.h include/malix/*.h) \
                user/lib/ulibc.h user/lib/gui.h rootfs/etc/motd rootfs/etc/hostname \
                selfhost/Makefile scripts/stage-src.sh scripts/stage-tree.sh

$(GCC_DIR)/payload.staged: $(PAYLOAD_SRCS)
	rm -rf $(PAYLOAD)
	sh scripts/stage-src.sh $(PAYLOAD) $(BOARD)
	@touch $@

# The reference image carries the runtime objects too, a copy of each among
# its own files
GCC_RUNTIME := $(patsubst $(BUILD_DIR)/%,$(GCC_DIR)/%,$(MCC_RUNTIME))

$(GCC_RUNTIME): $(GCC_DIR)/rootfs/lib/mcc/%.o: $(BUILD_DIR)/rootfs/lib/mcc/%.o
	@mkdir -p $(dir $@)
	cp $< $@

$(BUILD_DIR)/rootfs/lib/mcc/%.o: user/lib/%.c $(MCC_HOST) $(MCC_HEADERS)
	@mkdir -p $(dir $@)
	$(MCC_RUN) -c -Iuser/lib -Isysroot/include -Iinclude $< -o $@

$(BUILD_DIR)/rootfs/lib/mcc/%.o: user/lib/%.S $(MCC_HOST)
	@mkdir -p $(dir $@)
	$(MCC_RUN) -c -Iuser/lib -Isysroot/include -Iinclude $< -o $@

# The archive is the same for the same files: the names in their order, and
# every file at the epoch.  Malix's clock is the epoch the kernel was built
# in plus its uptime, so a file of the initrd that kept the time the host
# built it would be from after a program linked against it the moment it
# was linked, and make would link it again.
$(INITRD_TAR): $(USER_BINS) rootfs/etc/motd rootfs/etc/hostname $(GCC_DIR)/payload.staged $(GCC_RUNTIME)
	@mkdir -p $(GCC_DIR)/rootfs/etc $(GCC_DIR)/rootfs/tmp $(GCC_DIR)/rootfs/dev
	cp rootfs/etc/motd $(GCC_DIR)/rootfs/etc/motd
	cp rootfs/etc/hostname $(GCC_DIR)/rootfs/etc/hostname
	@if [ -f "$(LD_LINUX_SRC)" ]; then \
		mkdir -p $(GCC_DIR)/rootfs/lib && \
		cp $(LD_LINUX_SRC) $(GCC_DIR)/rootfs/lib/ld-linux-aarch64.so.1 && \
		echo "initrd: /lib/ld-linux-aarch64.so.1 included (dynamic ELF exec enabled)"; \
	else \
		echo "initrd: NOTE $(LD_LINUX_SRC) not present; dynamic ELF exec disabled (static binaries only)"; \
	fi
	tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner --format=ustar \
		-C $(GCC_DIR)/rootfs bin dev etc lib src tmp -cf $@

# --- What an image carries for a build on Malix: the runtime objects in /lib/mcc ---

# selfhost/Makefile builds the system out of the tree an image carries in
# /src, so that the build on Malix runs from the same file.  On the host
# the tree is staged under build-selfhost/src by scripts/stage-src.sh, as
# the image's is, with Debian's loader beside it where /lib has it, and
# built there by GNU make with mcc-host: nothing of the system is compiled
# by gcc.
# A tar that writes the same archive from the same files every time, as
# Malix's own tar does.  A file the archive holds twice, as the payload's
# etc and /etc are one file, is written out twice and not linked to itself.
SELFHOST_TAR := tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner --format=ustar \
                --hard-dereference

selfhost-stage:
	sh scripts/stage-src.sh $(SELFHOST_SRC) $(BOARD)
	@if [ -f "$(LD_LINUX_SRC)" ]; then \
		mkdir -p $(SELFHOST_DIR)/lib && \
		cp $(LD_LINUX_SRC) $(SELFHOST_DIR)/lib/ld-linux-aarch64.so.1; \
	else \
		echo "selfhost: NOTE $(LD_LINUX_SRC) not present; dynamic ELF exec disabled (static binaries only)"; \
	fi

selfhost: selfhost-stage $(MCC_HOST)
	$(MAKE) -C $(SELFHOST_SRC) CC='$(MCC_RUN)' TAR='$(SELFHOST_TAR)' \
		BOARD_FLAGS='$(BOARD_CFLAGS)' KERNEL_BASE=$(KERNEL_PHYS_BASE) BOARD_SRCS='$(KERNEL_SD_SRCS)'
	@ls -lh $(SELFHOST_IMG)

# The image of the default build is the one above, where every suite and the
# tools of the VM read a kernel from.  The build is asked every time, for it
# knows what it has to do, and what it made is copied when it differs: a
# build that changed nothing copies nothing.
# The two files are named by their path here and not as KERNEL_ELF and
# KERNEL_IMG: the targets below that run the suites on another build
# (test-gcc-kernel, test-lockorder) give those two the kernel of that build,
# and a rule written with them would copy the default image over it.
$(SELFHOST_ELF) $(SELFHOST_IMG): selfhost

$(BUILD_DIR)/malix.elf: selfhost $(SELFHOST_ELF)
	@cmp -s $(SELFHOST_ELF) $@ || cp $(SELFHOST_ELF) $@

$(BUILD_DIR)/malix.img: selfhost $(SELFHOST_IMG)
	@cmp -s $(SELFHOST_IMG) $@ || cp $(SELFHOST_IMG) $@

# Every suite that takes a kernel, against the image gcc builds of the same
# tree: what tells a fault of the kernel's from one of the compiler's code.
# test-mcc and test-bootstrap read the payload of the default image and are
# not among them.
KERNEL_TESTS := test test-vmjob test-smp test-ext2 test-net test-net-unbound test-net-stress test-net-tcp test-gpu test-desktop test-desktop-smp \
                test-apps test-usb test-poll-sock test-signals test-race test-slowdisk test-desktop-load test-busybox test-dyn \
                test-python test-image test-fifo test-leaks test-rtc test-system test-symlink \
                test-hardlink test-itimer test-git test-filelock test-sqlite test-identity test-posixtimer test-vim test-boot-disk

# The reference is built first and told from the default image: it is gcc
# that makes it, and it is never the same file
test-gcc-kernel: $(GCC_ELF) $(GCC_IMG)
	@! cmp -s $(GCC_ELF) $(KERNEL_ELF) || { \
		echo "test-gcc-kernel: $(GCC_ELF) is the default image, not the one gcc builds" >&2; exit 1; }
	$(MAKE) KERNEL_ELF=$(GCC_ELF) KERNEL_IMG=$(GCC_IMG) $(KERNEL_TESTS)

LOCK_TESTS := $(KERNEL_TESTS)

# The kernel is the witness build or the target stops: it is asked for a
# symbol of the witness before (one the kernel calls, so the compiler keeps
# it), and it is the same file after, for a rule that wrote another kernel
# over it under the suites would have them run that one.
test-lockorder: build-lockorder
	@$(CROSS_COMPILE)nm $(LOCKORDER_ELF) | grep -q ' lo_check_swtch$$' || { \
		echo "test-lockorder: $(LOCKORDER_ELF) does not have the witness in it" >&2; exit 1; }
	@set -e; before=$$(md5sum < $(LOCKORDER_ELF)); \
	echo "test-lockorder: the suites run $(LOCKORDER_ELF), md5 $$before"; \
	$(MAKE) KERNEL_ELF=$(LOCKORDER_ELF) KERNEL_IMG=$(LOCKORDER_IMG) $(LOCK_TESTS); \
	[ "$$before" = "$$(md5sum < $(LOCKORDER_ELF))" ] || { \
		echo "test-lockorder: $(LOCKORDER_ELF) was written over while the suites ran: they did not all run the witness" >&2; \
		exit 1; }

# The claim itself.  The default image carries the tree in /src, the tools
# in /bin and the runtime objects in /lib/mcc.  Booted with a disk, it runs
# make -C /src, and builds the kernel, the library and every program with
# /bin/mcc, to the bytes the host builds from the tree (selfhost, above),
# which are the bytes the image it runs on was built of.  The image it built
# is read back from the disk and booted through the smoke suite.  Under
# emulation the build takes a quarter of a minute
test-selfhost: build
	python3 scripts/test_selfhost.py $(KERNEL_ELF) $(SELFHOST_SRC)/out

# Debian's toolchain on Malix.  The compiler, binutils, GNU make and
# coreutils of the build container go onto a disk with a small project, and
# build it there: every file the bytes the host's tools make, and no
# syscall of theirs left unanswered
test-toolchain: $(KERNEL_ELF)
	python3 scripts/test_toolchain.py $(KERNEL_ELF)

# The toolchain's claim on Malix itself: the Makefile runs on Malix, with
# Debian's gcc and GNU make, and builds the kernel and every program to the
# bytes the host builds with the same compiler; the image boots
test-gcc-build: $(KERNEL_ELF)
	python3 scripts/test_gcc_build.py $(KERNEL_ELF)

# Other software on Malix: zlib, lua, tcc and dash, built by their own build
# systems and run there, to the host's bytes and the host's lines; and the
# memory a build may take
test-software: $(KERNEL_ELF)
	python3 scripts/test_software.py $(KERNEL_ELF)

# One package of them, or only the memory a build takes: make test-software-zlib,
# test-software-lua, test-software-tcc, test-software-dash, test-software-memory
test-software-zlib test-software-lua test-software-tcc test-software-dash test-software-memory: $(KERNEL_ELF)
	python3 scripts/test_software.py $(KERNEL_ELF) $(patsubst test-software-%,%,$@)

# --- Kernel ---

# --- Kernel ---

$(GCC_DIR)/obj/kernel/initrd.o: kernel/initrd.S $(INITRD_TAR)
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

$(GCC_DIR)/obj/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) $(KCFLAGS) -c $< -o $@

$(GCC_DIR)/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(KCFLAGS) -c $< -o $@

$(GCC_ELF): $(KERNEL_OBJS) kernel/linker.ld
	@mkdir -p $(dir $@)
	$(CC) -nostdlib -static -no-pie -T kernel/linker.ld -Wl,--defsym=KERNEL_PHYS_BASE=$(KERNEL_PHYS_BASE) -Wl,--build-id=none -Wl,-z,noexecstack -Wl,-z,max-page-size=4096 -Wl,--no-warn-rwx-segments \
		$(KERNEL_OBJS) -o $@
	@ls -lh $@

$(GCC_IMG): $(GCC_ELF)
	$(OBJCOPY) -O binary $< $@
	@ls -lh $@

-include $(DEPS)

endif
