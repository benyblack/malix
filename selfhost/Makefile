# Malix, built by Malix.
#
# This makefile builds the whole system out of the tree its own directory is
# the root of:
#   Makefile    this file
#   kernel/     the kernel, with its headers and the layout of its link
#   lib/        the C library and the start of a program
#   bin/        the programs
#   include/    the headers of the system's interface, and of lib
#   etc/        the files of /etc
# and puts what it makes under $(OUT), by default out/:
#   obj/             the objects
#   rootfs/          the files of the initrd that are made here: /bin, /lib/mcc
#   initrd.tar       the root file system, and the payload: this tree as /src
#   malix.elf        the kernel with its symbols, malix.img and malix.map with it
#
# The same file builds on two systems.  On a host, the top-level Makefile
# stages the tree under build-selfhost/src and runs it with GNU make and
# mcc-host.  On Malix, the tree sits in /src just as the initrd carries it,
# and runs with make and /bin/mcc.  So it keeps to what both makes have.
#
# With the image made, make install puts it on the disk, where the window of
# an Apple Silicon Mac reads it whenever it starts the machine.

# GNU make comes with a CC of its own, so this one is not left to a default
CC          := /bin/mcc
TAR         ?= /bin/tar
# One directory below the tree: the initrd's recipe counts on it
OUT         ?= out
# Where make install puts the image: /boot on a system whose root is on the
# disk, and on the disk itself, as /malix.img, on one whose root is the tree in
# the image, which has no /boot
INSTALL_DIR ?= $(if $(wildcard /boot),/boot,/disk)

# The board: what the kernel is compiled with, where the loader puts it,
# and the files of the kernel that only it has
BOARD_FLAGS ?= -DBOARD_VIRT
KERNEL_BASE ?= 0x40200000
BOARD_SRCS  ?=

# The tree as the initrd carries it: the name of this directory seen from
# the one above it.  The payload is taken from the tree itself, so that an
# image built here carries the sources it was built from, again as /src.
TREE ?= src

# Debian's dynamic loader, which the binaries on the disk need, from the
# directory above the tree: there the host puts it beside the tree, and on
# Malix it is /lib
LOADER := $(if $(wildcard ../lib/ld-linux-aarch64.so.1),lib/ld-linux-aarch64.so.1)

CFLAGS := -Iinclude -Ikernel/include -DBUILD_EPOCH=0 $(BOARD_FLAGS)

# The runtime objects a program is linked with on Malix, as the payload
# carries them in /lib/mcc, and the rest of the library, which the desktop's
# programs link
RUNTIME_SRCS := lib/crt0.S lib/syscall.S lib/ulibc.c
LIB_SRCS     := lib/gui.c lib/font8x16.c

PROGS := init sh ls cat echo mkdir rm touch ps uname free uptime date ntpdate poweroff reboot mv ln \
         t1test t2test smptest kill sleep vi gfx ping httpd wget mcc cmp socktest netstress \
         desktop gterm gfile gmon gstall make tar cp sha256sum

# The programs that link the desktop's client library, and the one that
# draws with the font as well
GUI_PROGS := desktop gterm gfile gmon gstall

# In the order of the link, which is the order of the kernel: the boot code
# is what lies first in the image, and the initrd is its last bytes
KERNEL_SRCS := \
	kernel/arch/aarch64/boot.S \
	kernel/arch/aarch64/vectors.S \
	kernel/arch/aarch64/swtch.S \
	kernel/arch/aarch64/psci_conduit.S \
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
	kernel/tty.c \
	kernel/futex.c \
	kernel/poll.c \
	kernel/ext2.c \
	kernel/fat.c \
	kernel/procfs.c \
	kernel/syscall.c \
	kernel/linux_abi.c \
	$(BOARD_SRCS) \
	kernel/initrd.S

KERNEL_OBJS  := $(patsubst %.c,$(OUT)/obj/%.o,$(patsubst %.S,$(OUT)/obj/%.o,$(KERNEL_SRCS)))
LIB_OBJS     := $(patsubst %.c,$(OUT)/obj/%.o,$(patsubst %.S,$(OUT)/obj/%.o,$(LIB_SRCS)))
BIN_OBJS     := $(addprefix $(OUT)/obj/bin/,$(addsuffix .o,$(PROGS)))
BINS         := $(addprefix $(OUT)/rootfs/bin/,$(PROGS))
RUNTIME_OBJS := $(addprefix $(OUT)/rootfs/lib/mcc/,crt0.o syscall.o ulibc.o)

# What every object is built against: every header, this file, which may
# carry other flags since it changed, and the compiler where it is a file,
# as it is on the host and in the image (on the host of another kind the
# word before it is qemu's).  A change to one rebuilds all: a compiler
# changed and a tree not rebuilt is how a build of the old one comes to be
# compared with a build of the new.
COMMON := $(wildcard include/*.h include/malix/*.h kernel/include/*.h) Makefile $(wildcard $(lastword $(CC)))

# The directories the files are made in, each recipe run after they are
DIRS := $(OUT)/obj/bin $(OUT)/obj/lib $(OUT)/obj/kernel/arch/aarch64 $(OUT)/obj/kernel/drivers \
        $(OUT)/rootfs/bin $(OUT)/rootfs/lib/mcc $(OUT)/rootfs/etc $(OUT)/rootfs/tmp $(OUT)/rootfs/dev

all: $(OUT)/malix.img

# The objects on their own.  GNU make throws away what it made on its way
# through one rule to another unless the makefile names it, so the programs'
# objects are named here.
objects: $(KERNEL_OBJS) $(LIB_OBJS) $(BIN_OBJS) $(RUNTIME_OBJS)

$(OUT)/obj/%.o: %.c $(COMMON) | dirs
	$(CC) -c $(CFLAGS) $< -o $@

# The initrd is included from $(OUT), where it is made
$(OUT)/obj/%.o: %.S $(COMMON) | dirs
	$(CC) -c $(CFLAGS) -I$(OUT) $< -o $@

# A program is the start of a program, its own code, and the library
$(OUT)/rootfs/bin/%: $(OUT)/rootfs/lib/mcc/crt0.o $(OUT)/obj/bin/%.o \
                     $(OUT)/rootfs/lib/mcc/syscall.o $(OUT)/rootfs/lib/mcc/ulibc.o | dirs
	$(CC) -nostdlib $^ -o $@

$(addprefix $(OUT)/rootfs/bin/,$(GUI_PROGS)): $(OUT)/obj/lib/gui.o
$(OUT)/rootfs/bin/desktop: $(OUT)/obj/lib/font8x16.o

$(OUT)/rootfs/lib/mcc/%.o: lib/%.c $(COMMON) | dirs
	$(CC) -c $(CFLAGS) $< -o $@

$(OUT)/rootfs/lib/mcc/%.o: lib/%.S $(COMMON) | dirs
	$(CC) -c $(CFLAGS) $< -o $@

# The root file system, then the loader, then this tree as the payload;
# its etc is /etc as well.  The payload is the tree, and the archive is
# packed again when anything in it that the archive takes is newer: the
# sources, the headers of COMMON among them, the files of /etc and the
# layout of the kernel's link.  An archive that kept the tree as it was
# would put in the image a /src its kernel was not built from, and a build
# on Malix would come to other bytes than the host's.
PAYLOAD := $(KERNEL_SRCS) $(LIB_SRCS) $(RUNTIME_SRCS) $(wildcard bin/*.c etc/* kernel/*.ld) \
           $(COMMON) $(wildcard ../lib/ld-linux-aarch64.so.1)

$(OUT)/initrd.tar: $(BINS) $(RUNTIME_OBJS) $(PAYLOAD) | dirs
	$(TAR) -cf $@ -C $(OUT)/rootfs . -C ../../.. $(LOADER) \
		$(TREE)/Makefile $(TREE)/bin $(TREE)/lib $(TREE)/kernel $(TREE)/include $(TREE)/etc \
		-C $(TREE) etc

$(OUT)/obj/kernel/initrd.o: $(OUT)/initrd.tar

# The kernel, at the address the loader puts it: the flat image and the ELF
# with its symbols are written from one link
$(OUT)/malix.img: $(KERNEL_OBJS)
	$(CC) -kernel $(KERNEL_BASE) -o $(OUT)/malix.elf $(KERNEL_OBJS)

# The image installed, where the loader reads it: the image with its sha256
# beside it, and the window of an Apple Silicon Mac boots an image only when
# the two agree.  The image of before is kept as malix.old.img, with its sum:
# it is the one to go back to where the new one does not start.  The new one
# is written under another name and takes its own only when its sum is
# written, so that an install cut short leaves either the image of before or
# the new one, each whole and under its own sum, and never an image under the
# sum of another.  sha256sum writes its line to the file itself: a recipe has
# no shell here to redirect with.
install: $(OUT)/malix.img
	$(if $(wildcard $(INSTALL_DIR)/malix.img),mv $(INSTALL_DIR)/malix.img $(INSTALL_DIR)/malix.old.img)
	$(if $(wildcard $(INSTALL_DIR)/malix.img.sha256),mv $(INSTALL_DIR)/malix.img.sha256 $(INSTALL_DIR)/malix.old.img.sha256)
	cp $(OUT)/malix.img $(INSTALL_DIR)/malix.new.img
	sha256sum -o $(INSTALL_DIR)/malix.new.img.sha256 $(INSTALL_DIR)/malix.new.img
	mv $(INSTALL_DIR)/malix.new.img $(INSTALL_DIR)/malix.img
	mv $(INSTALL_DIR)/malix.new.img.sha256 $(INSTALL_DIR)/malix.img.sha256

dirs:
	mkdir -p $(DIRS)

.PHONY: all dirs objects install
