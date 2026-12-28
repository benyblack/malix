#!/usr/bin/env python3
"""The system on a disk: what is made on the machine is kept.

An image carries its tree and unpacks it into memory at every boot, so
everything made on a machine went with the power, unless it was put on the
disk by hand.  Here a disk is made with the tree of the image itself on it,
as files of an ext2 filesystem in the first partition of the disk
(scripts/install.py), and the kernel is told, root=vblk0p1, to take that
partition as its root.

  1.  The root is the disk: ls / is the tree, /dev and /tmp are the tree in
      RAM, a file made under /root is a write of the disk.  The machine is
      switched off, e2fsck says the disk is clean, and it is started again
      from the same disk: the file is there, and what was left in /tmp is
      not, the tree in RAM being made anew at every boot.
  2.  The system builds itself on itself and installs what it built: make -C
      /src install writes the image to /boot/malix.img with its sha256, and
      keeps the one there as malix.old.img; a second install keeps the first.
      The image under /boot is read from the partition on the host with
      debugfs and is what Malix said it wrote; it boots, from that disk, and
      finds the file of the first boot.
  3.  The way back: root=vblk0 on the same disk names the whole of it, which
      is no filesystem, and the tree in the image is booted with the partition
      at /disk; a disk with no /bin/init is no root to boot from, and the tree
      in the image is booted with the disk at /disk; and a root= that names no
      disk as well.

usage: test_system.py <kernel.elf> <kernel.img>
"""

import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import debian_toolchain as dt  # noqa: E402
import install as installer  # noqa: E402

SIZE_MIB = 128
HASH_LINE = re.compile(r"^([0-9a-f]{64})  (.+)$")


def sha256_of(path: str) -> str:
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def said(out: str) -> str:
    """what the shell printed of a command: without its echo and the prompt after"""
    if "\r\n" in out:
        out = out.split("\r\n", 1)[1]
    return out.rsplit("malix:/# ", 1)[0].strip()


def hash_word(out: str) -> str:
    """the sha256 of the first line sha256sum or its file wrote"""
    for line in out.splitlines():
        m = HASH_LINE.match(line.strip())
        if m:
            return m.group(1)
    return ""


def partition(disk: str, work: str) -> str:
    """the filesystem of the first partition of DISK as a file of its own, for
    e2fsck and debugfs, as the disk is after whatever the machine has done"""
    path = os.path.join(work, "partition.img")
    installer.partition_image(disk, path)
    return path


def boot(elf: str, disk: str, cmdline: str, mem_mb: int):
    """the machine started, up to its prompt: its session and what it said"""
    sess = dt.QemuDiskSession(elf, disk, mem_mb=mem_mb, cmdline=cmdline, ncpus=4)
    out = sess.read_until("malix:/# ", 30.0)
    assert "[KERNEL PANIC]" not in out, f"Kernel panic at the boot with {cmdline!r}:\n{out[-3000:]}"
    return sess, out


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <kernel.elf> <kernel.img>", file=sys.stderr)
        return 2
    elf, img = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    host_sum = sha256_of(img)
    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message +
              ("" if cond else "  " + str(detail)[-1500:]), flush=True)
        if not cond:
            failures += 1

    work = tempfile.mkdtemp(prefix="malix-system-")
    sess = None
    try:
        print(f"[test-system] Making a disk with the tree {os.path.basename(elf)} carries...", flush=True)
        disk = os.path.join(work, "system.img")
        files = installer.make_disk(elf, img, disk, SIZE_MIB)

        # --- 1. the root is the disk ---
        print("[test-system] Boot 1, with root=vblk0p1...", flush=True)
        sess, out = boot(elf, disk, "root=vblk0p1", 256)
        check("[vfs]  mounted ext2 at /" in out and "[ext2] mounted / from vblk0p1" in out,
              "the partition the command line names is mounted as the root", out[-1200:])
        check("[vfs]  the root is on the disk, and /dev and /tmp are the tree in RAM" in out,
              "and /dev and /tmp are kept for the tree in RAM", out[-600:])
        check("[ext2] mounted /disk" not in out, "and the disk is not /disk as well")
        listing = said(sess.run("ls /")).split()
        check(all(name in listing for name in
                  ("bin/", "boot/", "dev/", "etc/", "lib/", "proc/", "root/", "src/", "tmp/")),
              f"ls / is the tree of the disk, {files} files under nine directories", listing)
        devs = said(sess.run("ls /dev"))
        check(all(name in devs for name in ("console", "null", "zero", "ptmx", "tty")),
              "/dev is the tree in RAM: its devices are there", devs)
        motd = said(sess.run("cat /etc/motd"))
        check("Welcome to Malix" in motd, "a file of the system is read from the disk", motd[:300])
        # back to / in the same command: the prompt says the working directory
        out = said(sess.run("cd /root; touch here; pwd; ls; cd /")).split()
        check("/root" in out and "here" in out, "a working directory on the disk, and a name relative to it", out)
        sess.run("echo kept over a power cycle > /root/note")
        note = said(sess.run("cat /root/note"))
        check(note == "kept over a power cycle", "a file made under /root is read back from the disk", note)
        sess.run("echo gone with the power > /tmp/left")
        check("left" in said(sess.run("ls /tmp")), "and one made in /tmp, which is the tree in RAM")
        check(hash_word(sess.run("sha256sum /boot/malix.img")) == host_sum,
              "the image in /boot is the one the disk was made with, by sha256sum on Malix")
        bootfiles = said(sess.run("ls -l /boot")).split()
        check("boot.scr" in bootfiles and "malix.img.sha256" in bootfiles,
              "and the boot script stands beside it in /boot, for a firmware to find and start the kernel by",
              bootfiles)
        counts = dt.disk_counts(sess.run("free"))
        check(counts is not None and counts[1] > 0,
              "the file under /root was a write of the disk", counts)
        sess.check_kernel_log("the first boot")
        sess.poweroff()
        sess.close()
        sess = None
        rc, o, _ = dt.run(["e2fsck", "-fn", partition(disk, work)])
        check(rc == 0, "e2fsck -fn of the partition after the first stop: clean", o[-400:])

        # --- the same disk again ---
        print("[test-system] Boot 2, the same disk...", flush=True)
        sess, _ = boot(elf, disk, "root=vblk0p1", 256)
        note = said(sess.run("cat /root/note"))
        check(note == "kept over a power cycle", "started again from the disk, the file of /root is there", note)
        check("here" in said(sess.run("ls /root")).split(), "and the one made with a name relative to a directory of the disk")
        left = said(sess.run("ls /tmp"))
        check("left" not in left, "and /tmp is new: what was left in it is not there", left)

        # --- 2. the system builds itself on itself, and installs it ---
        print("[test-system] make -C /src install: the system builds itself on itself...", flush=True)
        started = time.monotonic()
        out = sess.run("make -C /src install", timeout=1200)
        took = time.monotonic() - started
        # what make says of a directory it enters or leaves is no word of a fault
        faults = [l for l in out.splitlines()
                  if ("make:" in l and "directory" not in l) or "No such file" in l or "cannot" in l]
        check(not faults, f"make -C /src install ended well, in {took:.0f} s", faults[-10:] or out[-1500:])
        print(f"[time] make -C /src install took {took:.0f} s in the guest")
        booted = said(sess.run("ls /boot")).split()
        check(all(name in booted for name in ("malix.img", "malix.img.sha256", "malix.old.img", "malix.old.img.sha256")),
              "the image built is /boot/malix.img with its sha256, and the one there before is malix.old.img with its",
              booted)
        built_sum = hash_word(sess.run("sha256sum /boot/malix.img"))
        check(built_sum != "" and built_sum == hash_word(sess.run("cat /boot/malix.img.sha256")),
              "the sha256 beside it is the sha256 of the image", built_sum)
        kept = said(sess.run("cat /boot/malix.old.img.sha256"))
        check(kept == f"{host_sum}  malix.img",
              "and the one kept is the image the disk was made with, under the sum it was made with", kept)
        counts = dt.disk_counts(sess.run("free"))
        print(f"[time] the build and the install: the disk has {counts[0]} reads and {counts[1]} writes in all")
        out = sess.run("make -C /src install", timeout=300)
        check("make: ***" not in out and "cp out/malix.img /boot/malix.new.img" in out and
              "cmp out/malix.img /boot/malix.new.img" in out and "cp /boot/malix.img /boot/malix.old.img" in out,
              "installed again, with nothing to build: the image is copied and read back, and the one there copied to malix.old.img",
              out[-800:])
        kept = said(sess.run("cat /boot/malix.old.img.sha256"))
        check(kept == f"{built_sum}  /boot/malix.new.img",
              "and the one kept is the image installed before, under the sum Malix wrote for it", kept)
        sess.check_kernel_log("the build and the installs")
        sess.poweroff()
        sess.close()
        sess = None
        rc, o, _ = dt.run(["e2fsck", "-fn", partition(disk, work)])
        check(rc == 0, "e2fsck -fn of the partition after the build and the installs: clean", o[-400:])

        built = os.path.join(work, "built.img")
        rc, o, _ = dt.run(["debugfs", "-R", f"dump /boot/malix.img {built}", partition(disk, work)])
        on_host = sha256_of(built) if rc == 0 and os.path.exists(built) else ""
        check(on_host == built_sum,
              "the image under /boot, read from the partition on the host, is what Malix said it wrote", o[-400:])
        print(f"[test-system] the image Malix built on itself is "
              + ("the bytes of the image under test" if on_host == host_sum else
                 "not the image under test's bytes: it is the build of the compiler its image carries"))

        # --- it boots, the kernel it installed ---
        print("[test-system] Boot 3, the disk, from the kernel it installed...", flush=True)
        sess, out = boot(built, disk, "root=vblk0p1", 128)
        check("[vfs]  the root is on the disk" in out,
              "the kernel the system installed boots, and takes the partition as its root", out[-1200:])
        note = said(sess.run("cat /root/note"))
        check(note == "kept over a power cycle", "and finds what was kept", note)
        check("malix.old.img" in said(sess.run("ls /boot")), "and what it installed")
        sess.poweroff()
        sess.close()
        sess = None

        # --- 3. the way back ---
        print("[test-system] Boot 4, the same disk, with root=vblk0, which names the whole of it...", flush=True)
        sess, out = boot(elf, disk, "root=vblk0", 256)
        check("[ext2] root=vblk0: no filesystem of the kind this kernel reads on it" in out and
              "[ext2] mounted /disk from vblk0p1" in out,
              "root=vblk0 names the whole disk, which is no filesystem: it is said, and the partition is at /disk",
              out[-1500:])
        check("init" in said(sess.run("ls /bin")).split() and "boot/" not in said(sess.run("ls /")).split() and
              "malix.img" in said(sess.run("ls /disk/boot")).split(),
              "the system runs from the image, with the partition of the disk at /disk")
        sess.poweroff()
        sess.close()
        sess = None

        print("[test-system] Boot 5, a disk with nothing on it, with root=vblk0...", flush=True)
        empty = os.path.join(work, "empty.img")
        with open(empty, "wb") as f:
            f.truncate(16 << 20)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-F", "-q", empty], check=True)
        sess, out = boot(elf, empty, "root=vblk0", 128)
        check("[vfs]  the root on the disk has no /bin/init: the tree in the image is booted" in out and
              "[ext2] mounted /disk from vblk0" in out,
              "a disk with no /bin/init is no root: the tree in the image is booted, and the disk is at /disk",
              out[-1500:])
        check("init" in said(sess.run("ls /bin")).split() and
              "lost+found/" in said(sess.run("ls /disk")).split(),
              "the system runs from the image, with the disk at /disk")
        sess.poweroff()
        sess.close()
        sess = None

        print("[test-system] Boot 6, the same disk, with root=nope...", flush=True)
        sess, out = boot(elf, empty, "root=nope", 128)
        check("[ext2] root=nope: no disk of that name" in out and "[ext2] mounted /disk from vblk0" in out,
              "a root that names no disk is said, and the tree in the image is booted with the disk at /disk",
              out[-1500:])
        sess.poweroff()
        sess.close()
        sess = None
    finally:
        if sess:
            sess.close()
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        print(f"test-system: {failures} check(s) failed")
        return 1
    print("test-system: all checks passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
