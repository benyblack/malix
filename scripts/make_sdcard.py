#!/usr/bin/env python3
"""Build a Raspberry Pi 4B boot SD-card image for Malix.

Layout (MBR):
  partition 1: FAT32 LBA (type 0x0C) at LBA 2048 with the Pi boot files:
      kernel8.img (copy of the kernel image), config.txt, a VFAT
      long-file-name test file and a subdirectory with a multi-KB file.
  partition 2: ext2 (type 0x83) with a few files, mounted at /disk.

A system card (--system KERNEL.ELF) has the tree that ELF carries in its
second partition instead, with cmdline.txt in the first saying that the
partition is the root (root=sd0p2): the firmware of a Raspberry Pi hands
the line to the kernel in the device tree, and what is made on the machine
is kept there.  The same tree is what scripts/install.py puts on a system
disk.

Deterministic: fixed timestamps (1980-01-01), fixed MBR disk signature and
FAT volume id, so identical inputs produce identical images.

The FAT filesystem is written by this script (pure Python, no mtools
needed); the ext2 partition is created with mke2fs (e2fsprogs) and spliced
into place, so run it inside the build container (`make sdcard` does).

Usage:
  python3 scripts/make_sdcard.py <out.img> <kernel8.img>
      [--size-mib N] [--type fat32|fat16|fat12] [--boot-mib N]
      [--firmware-dir DIR] [--extra-dir DIR] [--no-ext2]
      [--system KERNEL.ELF]
"""

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import install  # noqa: E402  (stage_tree: the tree an image carries)

SECTOR = 512
PART1_LBA = 2048  # 1 MiB in: alignment real partitioning tools use

DEFAULT_CONFIG_TXT = """\
# Malix Raspberry Pi 4B boot configuration
# kernel8.img is loaded as an AArch64 image at 0x80000 (the "8" suffix and
# arm_64bit=1 both tell the firmware this is a 64-bit kernel).
arm_64bit=1
# PL011 UART console on the 40-pin header (GPIO14/15).
enable_uart=1
# The Pi 4 wires the PL011 to the Bluetooth chip by default; this overlay
# frees it back to GPIO14/15 so the kernel's PL011 driver (0xFE201000)
# reaches the header pins.
dtoverlay=disable-bt
"""

# What the firmware of a Raspberry Pi reads after config.txt and hands to the
# kernel as its command line: the second partition of the card is the root
CMDLINE_TXT = "root=sd0p2\n"

LONG_NAME = "raspi4b-sdcard-longname-test.txt"
LONG_NAME_CONTENT = (
    "This file has a VFAT long file name (longer than 8.3) stored in LFN\n"
    "slots. Malix reads and writes it through its FAT12/16/32 driver at\n"
    "/boot.\n"
)

NOTES_CONTENT = (
    "Malix Raspberry Pi 4B SD card boot notes\n"
    + ("The quick brown fox jumps over the lazy dog. 0123456789\n" * 200)
)


# ---------------------------------------------------------------- FAT layer

FAT12, FAT16, FAT32 = 12, 16, 32

EOC = {FAT12: 0x0FF8, FAT16: 0xFFF8, FAT32: 0x0FFFFFF8}
FAT_MASK = {FAT12: 0x0FFF, FAT16: 0xFFFF, FAT32: 0x0FFFFFFF}

O83_CHARS = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&()@^_`{}~-")


def to_83(name):
    base, _, ext = name.upper().partition(".")
    base = "".join(c for c in base if c in O83_CHARS)[:8]
    ext = "".join(c for c in ext if c in O83_CHARS)[:3]
    return base.ljust(8) + ext.ljust(3)


def lfn_checksum(short11):
    s = 0
    for c in short11:
        s = (((s << 7) | (s >> 1)) + c) & 0xFF
    return s


def needs_lfn(name):
    base, dot, ext = name.partition(".")
    if not dot:
        base, ext = name, ""
    if len(base) > 8 or len(ext) > 3:
        return True
    if name != name.upper():
        return True
    for part in (base, ext):
        if any(c not in O83_CHARS for c in part):
            return True
    if "." in ext:  # more than one dot
        return True
    # The 8.3 alias must round-trip back to the uppercased name.
    s = to_83(name)
    return s[:8].rstrip() != base.upper() or s[8:].rstrip() != ext.upper()


def dir_entry(name, first_cluster, size, is_dir):
    """Directory records for one file: LFN slots first, then the 8.3
    entry.  Slot layout matches Linux vfat_build_slots()/mtools: the
    highest sequence number is stored first carrying the 0x40 flag, then
    descending slots, then the short entry.  Slot i always holds name
    characters (i-1)*13+1..i*13.  Fixed timestamp 1980-01-01 keeps output
    deterministic."""
    short11 = to_83(name)
    ent = bytearray(32)
    ent[0:11] = short11.encode("ascii")
    ent[11] = 0x10 if is_dir else 0x20
    struct.pack_into("<H", ent, 22, 0)      # time
    struct.pack_into("<H", ent, 24, 0x0021)  # date: 1980-01-01
    struct.pack_into("<H", ent, 26, first_cluster & 0xFFFF)
    struct.pack_into("<H", ent, 20, (first_cluster >> 16) & 0xFFFF)
    struct.pack_into("<I", ent, 28, size)
    out = []
    if needs_lfn(name):
        utf16 = name.encode("utf-16-le") + b"\x00\x00"
        n = (len(utf16) + 25) // 26
        csum = lfn_checksum(short11.encode("ascii"))
        for i in range(n, 0, -1):  # highest sequence number first
            chunk = bytearray(32)
            chunk[0] = i | 0x40 if i == n else i  # 0x40 marks the sequence
                                                  # start (highest slot first)
            chunk[11] = 0x0F                       # ATTR_LONG_NAME
            chunk[12] = 0
            chunk[13] = csum
            frag = utf16[(i - 1) * 26:i * 26]
            frag += b"\xff\xff" * (13 - len(frag) // 2)
            chunk[1:11] = frag[0:10]
            chunk[14:26] = frag[10:22]
            chunk[28:32] = frag[22:26]
            out.append(bytes(chunk))
    out.append(bytes(ent))
    return out


def volume_label_entry(label="MALIXBOOT  "):
    e = bytearray(32)
    e[0:11] = label.encode("ascii")
    e[11] = 0x08  # ATTR_VOLUME_ID
    struct.pack_into("<H", e, 24, 0x0021)
    return bytes(e)


def dot_entries(self_head, parent_head):
    """The '.' and '..' entries every subdirectory starts with."""
    ents = bytearray()
    for name, head in ((b".          ", self_head), (b"..         ", parent_head)):
        e = bytearray(32)
        e[0:11] = name
        e[11] = 0x10
        struct.pack_into("<H", e, 22, 0)
        struct.pack_into("<H", e, 24, 0x0021)
        struct.pack_into("<H", e, 26, head & 0xFFFF)
        struct.pack_into("<H", e, 20, (head >> 16) & 0xFFFF)
        ents += e
    return bytes(ents)


def patch_dots(fat, dir_head, parent_head):
    """Set the '.'/'..' first-cluster fields of an already-written
    subdirectory chain once the real cluster numbers are known."""
    cbytes = fat.spc * SECTOR
    blob = b"".join(fat.cluster_data[c] for c in fat.chain_of(dir_head))
    fixed = bytearray(blob)
    struct.pack_into("<H", fixed, 26, dir_head & 0xFFFF)
    struct.pack_into("<H", fixed, 20, (dir_head >> 16) & 0xFFFF)
    struct.pack_into("<H", fixed, 32 + 26, parent_head & 0xFFFF)
    struct.pack_into("<H", fixed, 32 + 20, (parent_head >> 16) & 0xFFFF)
    for i, c in enumerate(fat.chain_of(dir_head)):
        fat.cluster_data[c] = fixed[i * cbytes:(i + 1) * cbytes]


class FatImage:
    """Minimal FAT writer producing images the Malix /boot driver (and
    mtools/fsck.fat) accept: boot sector, FATs, root area/chain, cluster
    allocation, 8.3 + LFN entries, subdirectories with '.'/'..'."""

    def __init__(self, fat_bits, total_sectors):
        self.fat_bits = fat_bits
        self.total_sectors = total_sectors
        if fat_bits == FAT32:
            self.spc = 4        # 2 KiB clusters
            self.reserved = 32  # room for FSInfo + backup boot sector
        else:
            self.spc = 4
            self.reserved = 1
        self.num_fats = 2
        max_clusters = total_sectors // self.spc
        if fat_bits == FAT12:
            bytes_needed = (max_clusters + 2) * 3 // 2
        elif fat_bits == FAT16:
            bytes_needed = (max_clusters + 2) * 2
        else:
            bytes_needed = (max_clusters + 2) * 4
        self.fat_sectors = (bytes_needed + SECTOR - 1) // SECTOR
        self.root_entries = 512 if fat_bits != FAT32 else 0
        self.root_dir_sectors = (
            (self.root_entries * 32 + SECTOR - 1) // SECTOR
            if fat_bits != FAT32 else 0
        )
        self.first_data_sector = (
            self.reserved + self.num_fats * self.fat_sectors
            + self.root_dir_sectors
        )
        self.total_clusters = (
            (total_sectors - self.first_data_sector) // self.spc
        )
        if fat_bits == FAT12 and self.total_clusters > 4084:
            raise SystemExit("geometry too large for FAT12 "
                             "(%d clusters)" % self.total_clusters)
        if fat_bits == FAT16 and not (4085 <= self.total_clusters <= 65525):
            raise SystemExit("FAT16 needs 4085..65525 clusters, got %d"
                             % self.total_clusters)
        if fat_bits == FAT32 and self.total_clusters <= 65525:
            raise SystemExit("FAT32 needs > 65525 clusters, got %d"
                             % self.total_clusters)

        self.fat = [0] * (self.total_clusters + 2)
        self.fat[0] = EOC[fat_bits]
        self.fat[1] = EOC[fat_bits]
        self.next_free = 2
        self.root_cluster = 0
        self.cluster_data = {}  # cluster -> bytes

    def chain_of(self, head):
        out = []
        cl = head
        while cl >= 2 and (self.fat[cl] & FAT_MASK[self.fat_bits]) != \
                (EOC[self.fat_bits] & FAT_MASK[self.fat_bits]):
            out.append(cl)
            cl = self.fat[cl] & FAT_MASK[self.fat_bits]
        if cl >= 2:
            out.append(cl)
        return out

    def alloc_chain(self, data):
        """Allocate a cluster chain holding `data`; returns head cluster."""
        cbytes = self.spc * SECTOR
        n = max(1, (len(data) + cbytes - 1) // cbytes)
        clusters = list(range(self.next_free, self.next_free + n))
        self.next_free += n
        padded = data + b"\x00" * (n * cbytes - len(data))
        for i, cl in enumerate(clusters):
            self.fat[cl] = (clusters[i + 1] if i + 1 < n else EOC[self.fat_bits]) \
                & FAT_MASK[self.fat_bits]
            self.cluster_data[cl] = padded[i * cbytes:(i + 1) * cbytes]
        return clusters[0]

    def make_dir(self, entries, dots=None, label=None):
        """Build a directory cluster chain (or, for a FAT12/16 root, a raw
        entry blob).  entries: list of (name, cluster, size, is_dir)."""
        blob = bytearray(dots) if dots else bytearray()
        if label:
            blob += volume_label_entry(label)  # first entry of the root only
        for name, cl, size, is_dir in sorted(entries):
            blob += b"".join(dir_entry(name, cl, size, is_dir))
        if self.fat_bits == FAT32:
            return self.alloc_chain(bytes(blob))
        return bytes(blob)  # caller places it in the fixed root area

    def build(self, root_blob):
        bs = bytearray(SECTOR)
        bs[0:3] = b"\xeb\x3c\x90"
        bs[3:11] = b"malixfs "
        struct.pack_into("<H", bs, 11, SECTOR)
        bs[13] = self.spc
        struct.pack_into("<H", bs, 14, self.reserved)
        bs[16] = self.num_fats
        struct.pack_into("<H", bs, 17, self.root_entries)
        if self.total_sectors < 0x10000:
            struct.pack_into("<H", bs, 19, self.total_sectors)
        else:
            struct.pack_into("<I", bs, 32, self.total_sectors)
        bs[21] = 0xF8  # fixed disk media descriptor
        struct.pack_into("<H", bs, 24, 63)    # sectors/track (informational)
        struct.pack_into("<H", bs, 26, 255)   # heads (informational)
        struct.pack_into("<I", bs, 28, 0)     # hidden sectors
        if self.fat_bits == FAT32:
            struct.pack_into("<I", bs, 36, self.fat_sectors)   # FAT size
            struct.pack_into("<H", bs, 40, 0)                  # ext flags
            struct.pack_into("<H", bs, 42, 0)                  # FS version
            struct.pack_into("<I", bs, 44, self.root_cluster)  # root cluster
            struct.pack_into("<H", bs, 48, 1)                  # FSInfo sector
            struct.pack_into("<H", bs, 50, 6)                  # backup boot
            bs[64] = 0x80                                      # drive number
            bs[66] = 0x29                                      # ext boot sig
            struct.pack_into("<I", bs, 67, 0x4D414C49)         # volume id
            bs[71:82] = b"MALIXBOOT  "
            bs[82:90] = b"FAT32   "
        else:
            struct.pack_into("<H", bs, 22, self.fat_sectors)  # FAT size
            bs[36] = 0x80                                     # drive number
            bs[38] = 0x29                                     # ext boot sig
            struct.pack_into("<I", bs, 39, 0x4D414C49)        # volume id
            bs[43:54] = b"MALIXBOOT  "
            bs[54:62] = (b"FAT12   " if self.fat_bits == FAT12
                         else b"FAT16   ")
        bs[510:512] = b"\x55\xaa"

        # FAT tables
        fat_bytes = bytearray(self.fat_sectors * SECTOR)
        if self.fat_bits == FAT12:
            fb = bytearray()
            for i in range(0, len(self.fat), 2):
                v0 = self.fat[i] & 0x0FFF
                v1 = (self.fat[i + 1] & 0x0FFF) if i + 1 < len(self.fat) \
                    else 0x0FF8
                o = i * 3 // 2
                if i % 2 == 0:
                    fb += struct.pack("<BBB",
                                      v0 & 0xFF,
                                      ((v0 >> 8) | ((v1 & 0xF) << 4)) & 0xFF,
                                      v1 >> 4)
            fat_bytes[0:len(fb)] = fb
        else:
            width = 2 if self.fat_bits == FAT16 else 4
            for i, v in enumerate(self.fat):
                struct.pack_into("<H" if width == 2 else "<I",
                                 fat_bytes, i * width, v)

        img = bytearray(self.total_sectors * SECTOR)
        img[0:SECTOR] = bs
        if self.fat_bits == FAT32:
            fsinfo = bytearray(SECTOR)
            struct.pack_into("<I", fsinfo, 0, 0x41615252)  # lead signature
            struct.pack_into("<I", fsinfo, 484, 0x61417272)
            free = self.total_clusters - (self.next_free - 2)
            struct.pack_into("<I", fsinfo, 488, free)     # free clusters
            struct.pack_into("<I", fsinfo, 492, self.next_free)
            struct.pack_into("<I", fsinfo, 508, 0xAA550000)
            img[1 * SECTOR:2 * SECTOR] = fsinfo
            img[6 * SECTOR:7 * SECTOR] = bs
            img[7 * SECTOR:8 * SECTOR] = fsinfo

        for i in range(self.num_fats):
            off = (self.reserved + i * self.fat_sectors) * SECTOR
            img[off:off + len(fat_bytes)] = fat_bytes

        if self.fat_bits != FAT32:
            roff = (self.reserved + self.num_fats * self.fat_sectors) * SECTOR
            img[roff:roff + len(root_blob)] = root_blob
        else:
            off = (self.first_data_sector +
                   (self.root_cluster - 2) * self.spc) * SECTOR
            data = self.cluster_data[self.root_cluster]
            img[off:off + len(data)] = data

        for cl, data in sorted(self.cluster_data.items()):
            if cl == self.root_cluster or cl < 2:
                continue
            off = (self.first_data_sector + (cl - 2) * self.spc) * SECTOR
            assert off + len(data) <= len(img), "cluster overflow"
            img[off:off + len(data)] = data

        return bytes(img)


# ------------------------------------------------------------------ layout

def main():
    ap = argparse.ArgumentParser(
        description="Build a Malix Raspberry Pi 4B SD-card image")
    ap.add_argument("out")
    ap.add_argument("kernel")
    ap.add_argument("--size-mib", type=int, default=512)
    ap.add_argument("--boot-mib", type=int, default=256)
    ap.add_argument("--type", default="fat32",
                    choices=["fat32", "fat16", "fat12"])
    ap.add_argument("--firmware-dir", default=None,
                    help="optional directory with real Pi firmware files "
                         "(bootcode.bin, start4.elf, fixup4.dat) copied to "
                         "the FAT partition")
    ap.add_argument("--no-ext2", action="store_true",
                    help="leave partition 2 unformatted (no mke2fs)")
    ap.add_argument("--extra-dir", default=None,
                    help="optional directory tree copied into the ext2 "
                         "partition (modes preserved), e.g. bin/busybox")
    ap.add_argument("--system", metavar="KERNEL.ELF", default=None,
                    help="a system card: the tree the ELF carries in the "
                         "ext2 partition, which cmdline.txt then names as "
                         "the root")
    args = ap.parse_args()

    total_sectors = args.size_mib * 1024 * 1024 // SECTOR
    boot_sectors = args.boot_mib * 1024 * 1024 // SECTOR
    fat_bits = {"fat12": FAT12, "fat16": FAT16, "fat32": FAT32}[args.type]
    if PART1_LBA + boot_sectors >= total_sectors:
        raise SystemExit("boot partition does not fit in the image")

    fat = FatImage(fat_bits, boot_sectors)
    kernel = open(args.kernel, "rb").read()

    files = [
        ("config.txt", fat.alloc_chain(DEFAULT_CONFIG_TXT.encode()),
         len(DEFAULT_CONFIG_TXT.encode()), False),
        ("kernel8.img", fat.alloc_chain(kernel), len(kernel), False),
        (LONG_NAME, fat.alloc_chain(LONG_NAME_CONTENT.encode()),
         len(LONG_NAME_CONTENT.encode()), False),
    ]
    if args.system:
        files.append(("cmdline.txt", fat.alloc_chain(CMDLINE_TXT.encode()),
                      len(CMDLINE_TXT.encode()), False))
    if args.firmware_dir:
        for fn in sorted(os.listdir(args.firmware_dir)):
            p = os.path.join(args.firmware_dir, fn)
            if os.path.isfile(p):
                data = open(p, "rb").read()
                files.append((fn, fat.alloc_chain(data), len(data), False))

    # Subdirectory 'docs' with a multi-KB file.  Its '.'/'..' entries are
    # patched once the real root cluster (FAT32) is known.
    notes_cl = fat.alloc_chain(NOTES_CONTENT.encode())
    docs_blob = bytes(dot_entries(0, 0)) + b"".join(dir_entry(
        "notes.md", notes_cl, len(NOTES_CONTENT.encode()), False))
    docs_head = fat.alloc_chain(docs_blob)
    files.append(("docs", docs_head, 0, True))

    root_blob = fat.make_dir(files, label="MALIXBOOT  ")
    if fat_bits == FAT32:
        fat.root_cluster = root_blob
    # The parent of /boot/docs is the root directory: per convention (and
    # mtools/dosfstools behaviour, required by fsck.fat) '..' stores first
    # cluster 0 when the parent is the root.
    patch_dots(fat, docs_head, 0)

    # --- Write the image (sparse: seek to each piece, never a full buffer) -
    with open(args.out, "wb") as f:
        f.truncate(total_sectors * SECTOR)

        # MBR
        mbr = bytearray(SECTOR)
        struct.pack_into("<I", mbr, 440, 0x4D414C49)  # disk signature "MALI"
        mbr[510:512] = b"\x55\xaa"
        p1 = bytearray(16)
        p1[0] = 0x00  # not bootable in the MBR sense (the Pi firmware reads
                      # files from the FAT partition, it does not boot the MBR)
        p1[4] = 0x0C  # FAT32 LBA
        struct.pack_into("<II", p1, 8, PART1_LBA, boot_sectors)
        mbr[0x1BE:0x1CE] = p1
        ext2_lba = PART1_LBA + boot_sectors
        ext2_sectors = total_sectors - ext2_lba
        if not args.no_ext2:
            p2 = bytearray(16)
            p2[4] = 0x83  # Linux
            struct.pack_into("<II", p2, 8, ext2_lba, ext2_sectors)
            mbr[0x1CE:0x1DE] = p2
        f.seek(0)
        f.write(mbr)

        # FAT partition
        fat_img = fat.build(root_blob)
        assert len(fat_img) == boot_sectors * SECTOR
        f.seek(PART1_LBA * SECTOR)
        f.write(fat_img)

        # ext2 partition
        if not args.no_ext2:
            fd, ext2_path = tempfile.mkstemp(suffix=".ext2")
            os.close(fd)
            try:
                with open(ext2_path, "wb") as ef:
                    ef.truncate(ext2_sectors * SECTOR)
                rootdir = tempfile.mkdtemp(prefix="ext2root")
                if args.system:
                    # the tree of the system, as a system disk has it, from
                    # the one function that stages it, and the place /boot of
                    # the card is mounted on
                    install.stage_tree(rootdir, args.system, None)
                    os.makedirs(os.path.join(rootdir, "boot"), exist_ok=True)
                else:
                    os.makedirs(os.path.join(rootdir, "notes"))
                    with open(os.path.join(rootdir, "hello.txt"), "w") as hf:
                        hf.write("Hello from the Malix SD card ext2 partition.\n")
                    with open(os.path.join(rootdir, "notes", "readme.md"), "w") as rf:
                        rf.write("# /disk notes\n\nStored on partition 2 (ext2).\n")
                if args.extra_dir:
                    for base, _dirs, names in os.walk(args.extra_dir):
                        for name in names:
                            src = os.path.join(base, name)
                            if not os.path.isfile(src):
                                continue
                            rel = os.path.relpath(src, args.extra_dir)
                            dst = os.path.join(rootdir, rel)
                            os.makedirs(os.path.dirname(dst), exist_ok=True)
                            shutil.copy2(src, dst)
                env = dict(os.environ)
                # Deterministic ext2: fixed UUID, hash seed and mkfs time.
                env["E2FSPROGS_FAKE_TIME"] = "1234567890"
                malix_uuid = "4d414c49-414c-4958-4d41-4c4958424f4f"
                subprocess.run(
                    ["mke2fs", "-t", "ext2", "-b", "4096", "-F", "-q",
                     "-U", malix_uuid, "-E", f"hash_seed={malix_uuid}",
                     "-d", rootdir, ext2_path],
                    check=True,
                    env=env,
                )
                # Stream-copy, skipping all-zero chunks so large (SDHC-size)
                # partitions keep the output file sparse.
                f.seek(ext2_lba * SECTOR)
                copied = 0
                with open(ext2_path, "rb") as ef:
                    while True:
                        chunk = ef.read(1024 * 1024)
                        if not chunk:
                            break
                        if chunk.count(0) == len(chunk):
                            copied += len(chunk)
                            continue
                        f.seek(ext2_lba * SECTOR + copied)
                        f.write(chunk)
                        copied += len(chunk)
                assert copied <= ext2_sectors * SECTOR
            finally:
                os.unlink(ext2_path)
                shutil.rmtree(rootdir, ignore_errors=True)

    print("sdcard: %s (%d MiB, p1 FAT%d %d MiB @ LBA %d, p2 ext2 %d MiB%s)"
          % (args.out, args.size_mib, fat_bits, args.boot_mib, PART1_LBA,
             ext2_sectors * SECTOR // (1024 * 1024),
             ", the system on it" if args.system else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
