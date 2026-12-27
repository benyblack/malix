#!/usr/bin/env python3
"""A disk with the system on it, to boot from.

The tree an image carries, which the kernel unpacks into memory at every boot
and which goes with the power, is put on an ext2 disk as files; and the image
itself is put in its /boot.  Booted with root=vblk0p1 (scripts/test_system.py
does, and the window of a Mac does for a disk of its own), the partition is
the root: what is made on the machine is kept there.

The disk has a partition table, as the card of a Raspberry Pi has, with the
filesystem in its first partition, and /boot of it has a boot script beside
the image: U-Boot, started as the firmware of QEMU's machine with this disk
and no kernel, finds the script by itself and starts the kernel it names, the
new one where its sum stands beside it and the one before where it does not.

The tree is read out of the kernel's ELF, between the two symbols the kernel
unpacks from, so that a disk is the system of the very image it is made with,
whichever build made the image.

usage: install.py <kernel.elf> <kernel.img> <disk.img> [--size-mib N] [--no-kernel]
"""

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

SECTOR = 512
# where the partition of the system begins, a MiB in, as on the card of a
# Raspberry Pi; and the kind of it in the table, Linux
FIRST_SECTOR = 2048
LINUX_PARTITION = 0x83

# What starts the machine when a firmware looks at the disk: U-Boot runs it
# from /boot, having named the disk and the partition it was found on, and the
# kernel is told which is the root by the names the kernel gives them, which
# are its own: the first partition of a virtio disk, and the second of an SD
# card, where the first is the one the Raspberry Pi starts by.  An install
# writes the new image under another name and gives it its own when its sum is
# written, so the new one is taken where its sum stands beside it, and where it
# does not, the one before.  The sum itself is not computed here: Debian's
# U-Boot has no command for it, and the window of a Mac, which reads the same
# files, checks it.
BOOT_SCRIPT = """# Malix: the kernel of this disk.
if test "${devtype}" = "mmc"; then
    setenv malixroot root=sd0p2
else
    setenv malixroot root=vblk0p1
fi
if load ${devtype} ${devnum}:${distro_bootpart} ${ramdisk_addr_r} /boot/malix.img.sha256; then
    load ${devtype} ${devnum}:${distro_bootpart} ${kernel_addr_r} /boot/malix.img
else
    load ${devtype} ${devnum}:${distro_bootpart} ${kernel_addr_r} /boot/malix.old.img
fi
setenv bootargs "${malixroot}"
booti ${kernel_addr_r} - ${fdtcontroladdr}
"""


def archive_of(elf_path: str) -> bytes:
    """what the ELF carries between __initrd_start and __initrd_end"""
    with open(elf_path, "rb") as f:
        data = f.read()
    assert data[:5] == b"\x7fELF\x02" and data[5] == 1, f"{elf_path} is not a 64-bit ELF of a little-endian machine"
    e_phoff, e_shoff = struct.unpack_from("<QQ", data, 0x20)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHHHH", data, 0x36)
    sections = [struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + i * e_shentsize) for i in range(e_shnum)]

    def string(table, offset):
        end = data.index(b"\0", table[4] + offset)
        return data[table[4] + offset:end].decode()

    by_name = {string(sections[e_shstrndx], sh[0]): sh for sh in sections}
    symtab = by_name[".symtab"]
    strtab = sections[symtab[6]]
    symbols = {}
    for i in range(symtab[5] // symtab[9]):
        st_name, _, _, _, st_value, _ = struct.unpack_from("<IBBHQQ", data, symtab[4] + i * symtab[9])
        symbols[string(strtab, st_name)] = st_value

    def where(vaddr):
        for i in range(e_phnum):
            p_type, _, p_offset, p_vaddr, _, p_filesz, _, _ = struct.unpack_from(
                "<IIQQQQQQ", data, e_phoff + i * e_phentsize)
            # a loadable segment; its end is in it, where the archive ends with it
            if p_type == 1 and p_vaddr <= vaddr <= p_vaddr + p_filesz:
                return p_offset + (vaddr - p_vaddr)
        raise AssertionError(f"no segment of {elf_path} holds {vaddr:#x}")

    start, end = where(symbols["__initrd_start"]), where(symbols["__initrd_end"])
    archive = data[start:end]
    assert end > start and archive[257:262] == b"ustar", "what lies between the two symbols is no archive"
    return archive


def boot_script() -> bytes:
    """BOOT_SCRIPT as an image of U-Boot's first format, the kind its source
    command runs: a header of 64 bytes, with the sum of itself and of what
    follows it in it, and the script as a container, the lengths of its parts
    as words of four bytes ended by a zero word, and the parts after them"""
    text = BOOT_SCRIPT.encode()
    data = struct.pack(">II", len(text), 0) + text
    # the magic, the sum of the header, the time, the size of the data, where it
    # loads, where it starts, the sum of the data, the system, the architecture
    # (AArch64 is 22), the kind (a script is 6), no compression, and a name
    head = struct.pack(">7IBBBB32s", 0x27051956, 0, 0, len(data), 0, 0,
                       zlib.crc32(data) & 0xFFFFFFFF, 0, 22, 6, 0, b"Malix")
    head = head[:4] + struct.pack(">I", zlib.crc32(head) & 0xFFFFFFFF) + head[8:]
    return head + data


def partition_table(sectors: int) -> bytes:
    """The first sector of a disk of SECTORS sectors: one partition, of the kind
    Linux, from the FIRST_SECTORth to the last"""
    first, count = FIRST_SECTOR, sectors - FIRST_SECTOR
    assert count > 0

    def chs(lba):
        cylinder, rest = divmod(lba, 255 * 63)
        head, sector = divmod(rest, 63)
        return bytes([head, (sector + 1) | ((cylinder & 0x300) >> 2), cylinder & 0xFF])

    m = bytearray(SECTOR)
    m[446], m[447:450], m[450], m[451:454] = 0x80, chs(first), LINUX_PARTITION, chs(first + count - 1)
    m[454:458], m[458:462] = struct.pack("<I", first), struct.pack("<I", count)
    m[510:512] = b"\x55\xaa"
    return bytes(m)


def stage_tree(stage: str, kernel_elf: str, kernel_img: str) -> int:
    """The directory STAGE, made if it is not there, holding the tree KERNEL_ELF
    carries and, where KERNEL_IMG is not None, that image in its /boot with its
    sha256 beside it and the boot script: what goes on a system disk, as mke2fs
    -d takes a directory.  How many files the tree has, the image, its sum and
    the script among them."""
    os.makedirs(stage, exist_ok=True)
    work = tempfile.mkdtemp(prefix="malix-system-")
    try:
        archive = os.path.join(work, "initrd.tar")
        with open(archive, "wb") as f:
            f.write(archive_of(kernel_elf))
        subprocess.run(["tar", "-xf", archive, "-C", stage], check=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)

    # what a root on the disk needs beside the tree: the places of what is
    # mounted over it, and the home of the one user
    for d in ("proc", "root"):
        os.makedirs(os.path.join(stage, d), exist_ok=True)
    if kernel_img:
        boot = os.path.join(stage, "boot")
        os.makedirs(boot, exist_ok=True)
        image = os.path.join(boot, "malix.img")
        shutil.copy2(kernel_img, image)
        with open(image, "rb") as f:
            digest = hashlib.sha256(f.read()).hexdigest()
        with open(os.path.join(boot, "malix.img.sha256"), "w") as f:
            f.write(f"{digest}  malix.img\n")
        with open(os.path.join(boot, "boot.scr"), "wb") as f:
            f.write(boot_script())
    return sum(len(names) for _, _, names in os.walk(stage))


def write_disk(disk_img: str, stage: str, size_mib: int = 128) -> None:
    """DISK_IMG, of SIZE_MIB, with a partition table and the directory STAGE as
    the ext2 filesystem of its first partition.  Takes mke2fs on this computer."""
    size = size_mib << 20
    assert size % SECTOR == 0
    sectors = size // SECTOR
    with open(disk_img, "wb") as f:
        f.truncate(size)
    count = sectors - FIRST_SECTOR
    subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", stage,
                    "-E", f"offset={FIRST_SECTOR * SECTOR}", "-F", "-q", disk_img, str(count // 8)],
                   check=True)
    with open(disk_img, "r+b") as f:
        f.write(partition_table(sectors))


def partition_image(disk_img: str, out_img: str) -> int:
    """The filesystem of the first partition of DISK_IMG, as a file of its own
    at OUT_IMG, for e2fsck and debugfs read a filesystem from its first byte.
    How many bytes it is."""
    with open(disk_img, "rb") as src, open(out_img, "wb") as dst:
        table = src.read(SECTOR)
        assert table[510:512] == b"\x55\xaa" and table[450] == LINUX_PARTITION, \
            f"{disk_img} is not a disk with a Linux partition first"
        first = struct.unpack_from("<I", table, 454)[0]
        src.seek(first * SECTOR + 1024)
        superblock = src.read(1024)
        assert superblock[56:58] == b"\x53\xef", f"the first partition of {disk_img} is not ext2"
        blocks, block_size = struct.unpack_from("<I", superblock, 4)[0], 1024 << superblock[24]
        src.seek(first * SECTOR)
        left = blocks * block_size
        while left > 0:
            chunk = src.read(min(left, 8 << 20))
            assert chunk, f"{disk_img} ends before its filesystem does"
            dst.write(chunk)
            left -= len(chunk)
    return blocks * block_size


def make_disk(kernel_elf: str, kernel_img: str, disk_img: str, size_mib: int = 128) -> int:
    """DISK_IMG, of SIZE_MIB, with the tree KERNEL_ELF carries in its first
    partition and, where KERNEL_IMG is not None, that image in the /boot of it.
    How many files the tree has, the image, its sum and the boot script among
    them.  Takes mke2fs on this computer."""
    work = tempfile.mkdtemp(prefix="malix-system-")
    try:
        stage = os.path.join(work, "stage")
        files = stage_tree(stage, kernel_elf, kernel_img)
        write_disk(disk_img, stage, size_mib)
        return files
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="A disk with the system on it, to boot from.")
    ap.add_argument("kernel_elf")
    ap.add_argument("kernel_img", nargs="?")
    ap.add_argument("disk_img")
    ap.add_argument("--size-mib", type=int, default=128)
    args = ap.parse_args()

    files = make_disk(args.kernel_elf, args.kernel_img, args.disk_img, args.size_mib)
    print(f"install: {args.disk_img} is {args.size_mib} MiB, with a partition table and the {files} "
          f"files of the tree {os.path.basename(args.kernel_elf)} carries in its first partition"
          f"{', its image in /boot of it' if args.kernel_img else ''} and the boot script")
    return 0


if __name__ == "__main__":
    sys.exit(main())
