#!/usr/bin/env python3
"""A disk with the system on it, to boot from.

The tree an image carries, which the kernel unpacks into memory at every boot
and which goes with the power, is put on an ext2 disk as files; and the image
itself is put in its /boot.  Booted with root=vblk0 (scripts/test_system.py
does, and the window of a Mac does for a disk of its own), the disk is the
root: what is made on the machine is kept there.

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


def stage_tree(stage: str, kernel_elf: str, kernel_img: str) -> int:
    """The directory STAGE, made if it is not there, holding the tree KERNEL_ELF
    carries and, where KERNEL_IMG is not None, that image in its /boot with its
    sha256 beside it: what goes on a system disk, as mke2fs -d takes a
    directory.  How many files the tree has, the image and its sum among them."""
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
    return sum(len(names) for _, _, names in os.walk(stage))


def make_disk(kernel_elf: str, kernel_img: str, disk_img: str, size_mib: int = 128) -> int:
    """DISK_IMG, of SIZE_MIB, with the tree KERNEL_ELF carries and, where
    KERNEL_IMG is not None, that image in its /boot.  How many files the tree
    has, the image and its sum among them.  Takes mke2fs on this computer."""
    work = tempfile.mkdtemp(prefix="malix-system-")
    try:
        files = stage_tree(os.path.join(work, "stage"), kernel_elf, kernel_img)
        with open(disk_img, "wb") as f:
            f.truncate(size_mib << 20)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", os.path.join(work, "stage"),
                        "-F", "-q", disk_img], check=True)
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
    print(f"install: {args.disk_img} is {args.size_mib} MiB, with the {files} files of the tree "
          f"{os.path.basename(args.kernel_elf)} carries{' and its image in /boot' if args.kernel_img else ''}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
