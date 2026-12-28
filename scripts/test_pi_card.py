#!/usr/bin/env python3
"""The card of a Raspberry Pi is the system of the machine.

A card has two partitions, as the card of a Raspberry Pi has: a FAT one the
firmware reads kernel8.img and cmdline.txt from, and an ext2 one.  On a
system card the ext2 one holds the tree of the system (scripts/make_sdcard.py
--system), and cmdline.txt says that it is the root.

Under QEMU nothing of that firmware is there: the machine of a Raspberry Pi
that QEMU has starts whatever -kernel names, reads nothing from the card
and hands the kernel no device tree.  So the suite does what the firmware
does, and only that: before every start it takes kernel8.img off the FAT
partition of the card, and makes the device tree a firmware hands to an
ARM64 kernel, with the command line of cmdline.txt in it.  Everything after
is the machine's own.

  1.  Started that way, the machine comes up with the second partition as
      the root and the first as /boot, told so by cmdline.txt, and a file
      made in /root is there after a poweroff and a second start.
  2.  make -C /src install on it builds the kernel of the Raspberry Pi on
      the machine (the tree in /src says its board) and puts it on the card:
      /boot/kernel8.img is the image built, with its sha256 beside it, and
      the one before is kernel8.old.  A build of one tree is one file, the
      one the card was made with, so a file is added to the tree of /src
      first: it is in the image built, and the machine says at its next
      start how many files it unpacked from it, 203 where the card's kernel
      said 201.  fsck.fat and e2fsck say
      both partitions are clean after the stop, and the image taken off
      the card is the one the machine built.
  3.  Started again with what the card carries now, the machine unpacks
      more files from the image than the card's kernel did: it is the
      kernel made on it.  The root is on the card and the file of /root
      still there.  A second install keeps the first as kernel8.old
      with the sum it was made with; and a copy that stops before it takes
      its name, kernel8.new, is left alone.
  4.  Started a last time from that card, the machine is in kernel8.img
      still: the firmware reads that name, and nothing under another.

usage: test_pi_card.py <kernel.img (raspi4b)> <kernel.elf>
"""

import hashlib
import importlib.util
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import fatread  # noqa: E402
import qemu_hang  # noqa: E402
import install as installer  # noqa: E402

spec = importlib.util.spec_from_file_location(
    "make_sdcard", os.path.join(HERE, "make_sdcard.py"))
mk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk)

PROMPT = "malix:/# "
SIZE_MIB = 512
BOOT_MIB = 256
SECTOR = 512
FAT_TYPES = {0x01, 0x04, 0x06, 0x0B, 0x0C, 0x0E}


def sha256_of(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def hash_word(out: str) -> str:
    """the sha256 of the first line sha256sum or its file wrote"""
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 2 and len(parts[0]) == 64 and all(c in "0123456789abcdef" for c in parts[0]):
            return parts[0]
    return ""


def said(out: str) -> str:
    """what the shell printed of a command: without its echo and the prompt after"""
    if "\r\n" in out:
        out = out.split("\r\n", 1)[1]
    return out.rsplit(PROMPT, 1)[0].strip()


# --- The card, read and written by the host ----------------------------------

def partitions(card: str):
    """the MBR's partitions of CARD: (number, type, first sector, sectors)"""
    with open(card, "rb") as f:
        mbr = f.read(SECTOR)
    assert mbr[510:512] == b"\x55\xaa", f"{card} has no MBR signature"
    out = []
    for i in range(4):
        entry = mbr[0x1BE + 16 * i:0x1BE + 16 * (i + 1)]
        lba, count = struct.unpack_from("<II", entry, 8)
        if entry[4] != 0:
            out.append((i + 1, entry[4], lba, count))
    return out


def partition_bytes(card: str, number: int) -> bytes:
    for n, _type, lba, count in partitions(card):
        if n == number:
            with open(card, "rb") as f:
                f.seek(lba * SECTOR)
                return f.read(count * SECTOR)
    raise AssertionError(f"{card} has no partition {number}")


def the_fat(card: str) -> fatread.Fat:
    return fatread.Fat(partition_bytes(card, 1))


def firmware_takes(card: str, name: str, where: str) -> bytes:
    """What the firmware of a Raspberry Pi reads at every start: the file
    NAME off the FAT partition of CARD, written to WHERE for -kernel.  The
    bytes of it."""
    data = the_fat(card).read(name)
    assert data is not None, f"{name} is not on the FAT partition of the card"
    with open(where, "wb") as f:
        f.write(data)
    return data


def firmware_device_tree(cmdline_txt: bytes, where: str) -> str:
    """The device tree a Raspberry Pi's firmware hands an ARM64 kernel, in
    x0: the command line of cmdline.txt in /chosen/bootargs.  Nothing else
    of the hardware is in it: the kernel takes the board as it was compiled
    for it, which is the layout QEMU has too.  The path of the file."""
    bootargs = cmdline_txt.decode().strip()
    strings = bytearray()
    body = bytearray()

    def word(v):
        return struct.pack(">I", v)

    def prop(name, value):
        offset = strings.find(name.encode() + b"\0")
        if offset < 0:
            offset = len(strings)
            strings.extend(name.encode() + b"\0")
        body.extend(struct.pack(">III", 3, len(value), offset))
        body.extend(value + b"\0" * (-len(value) % 4))

    def node(name, props, children):
        """a node begun, its properties, its children, and its end: the
        order the flat format is read in"""
        body.extend(struct.pack(">I", 1))
        body.extend(name.encode() + b"\0")
        body.extend(b"\0" * (-(len(name) + 1) % 4))
        for pname, value in props:
            prop(pname, value)
        for cname, cprops, cchildren in children:
            node(cname, cprops, cchildren)
        body.extend(struct.pack(">I", 2))

    node("", [("#address-cells", word(2)), ("#size-cells", word(1)),
              ("model", b"Malix, the card of a Raspberry Pi\0"), ("compatible", b"malix,card\0")],
         [("memory", [("device_type", b"memory\0"), ("reg", word(0) + word(0) + word(0))], []),
          ("chosen", [("bootargs", bootargs.encode() + b"\0")], [])])
    body.extend(struct.pack(">I", 9))
    off_rsv = 40
    off_struct = off_rsv + 16
    off_strings = off_struct + len(body)
    total = off_strings + len(strings)
    head = struct.pack(">10I", 0xD00DFEED, total, off_struct, off_strings, off_rsv, 17, 16, 0,
                       len(strings), len(body))
    with open(where, "wb") as f:
        f.write(head + b"\0" * 16 + bytes(body) + bytes(strings))
    return where


def host_checks(card: str, work: str, check) -> None:
    """The host's own filesystem checkers over both partitions of the card"""
    fsck_fat = shutil.which("fsck.fat") or shutil.which("dosfsck")
    results = []
    for number, ptype, lba, count in partitions(card):
        path = os.path.join(work, f"partition-{number}.img")
        with open(card, "rb") as src, open(path, "wb") as dst:
            src.seek(lba * SECTOR)
            left = count * SECTOR
            while left > 0:
                chunk = src.read(min(8 << 20, left))
                assert chunk, "the card ends before its partition does"
                dst.write(chunk)
                left -= len(chunk)
        if ptype == 0x83:
            rc, out, _ = run(["e2fsck", "-fn", path])
            check(rc == 0, f"e2fsck -fn of the ext2 partition: clean", out[-400:])
            results.append("e2fsck")
        elif ptype in FAT_TYPES and fsck_fat:
            rc, out, _ = run([fsck_fat, "-n", path])
            check(rc == 0, f"fsck.fat -n of the FAT partition: clean", out[-600:])
            results.append("fsck.fat")
        os.unlink(path)
    if not fsck_fat:
        print("[note] fsck.fat not installed; the FAT partition was not checked by the host "
              "(dosfstools in the build image adds this)")
    check("e2fsck" in results, "the host checked the ext2 partition", results)


def run(cmd):
    p = subprocess.run(cmd, capture_output=True, text=True)
    return p.returncode, p.stdout + p.stderr, None


# --- The machine -------------------------------------------------------------

class PiSession:
    """QEMU's machine of a Raspberry Pi 4B, started as its firmware would
    start it: with the kernel taken off the card and the firmware's device
    tree, both made before by the suite."""

    def __init__(self, kernel: str, card: str, dtb: str) -> None:
        import pty
        import tty
        self.kernel = kernel
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "raspi4b",
            "-kernel", kernel,
            "-dtb", dtb,
            "-drive", f"file={card},format=raw,if=sd",
            "-nographic",
            "-monitor", "none",
            *qemu_hang.gdb_args(self.gdb_port),
        ]
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd,
            close_fds=True)
        os.close(slave_fd)
        self.transcript: list = []

    def read_until(self, marker: str, timeout: float = 30.0) -> str:
        import select
        buf = ""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.0, deadline - time.monotonic())
            rlist, _, _ = select.select([self.master_fd], [], [], min(remaining, 0.2))
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 8192)
                except OSError:
                    break
                if not chunk:
                    break
                text = chunk.decode("utf-8", errors="replace")
                buf += text
                self.transcript.append(text)
                if marker in buf:
                    return buf
            elif self.proc.poll() is not None:
                break
        raise RuntimeError(qemu_hang.format_timeout(
            f"Timed out waiting for {marker!r}.\n--- Captured ---\n{buf}\n"
            f"--- Full transcript ---\n{''.join(self.transcript)}",
            self.gdb_port, kernel_path=self.kernel, proc=self.proc,
        ))

    def send(self, line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.002)

    def run(self, cmd: str, timeout: float = 60.0) -> str:
        self.send(cmd)
        return self.read_until(PROMPT, timeout=timeout)

    def poweroff(self) -> None:
        """poweroff, and the machine's halt waited for"""
        self.send("poweroff")
        self.read_until("[power] System halted.", timeout=30.0)

    def close(self) -> None:
        import signal
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        os.close(self.master_fd)


def start(check, card: str, work: str, what: str, timeout: float = 120.0):
    """The machine started as the firmware starts it: kernel8.img taken off
    CARD, the device tree made of cmdline.txt, and what it said to its
    prompt.  (The session is left open for the caller to use and close.)"""
    kernel = os.path.join(work, "kernel8.img")
    taken = firmware_takes(card, "kernel8.img", kernel)
    cmdline = the_fat(card).read("cmdline.txt")
    assert cmdline is not None, "cmdline.txt is not on the card"
    dtb = firmware_device_tree(cmdline, os.path.join(work, "firmware.dtb"))
    print(f"[test-pi-card] {what}: kernel8.img of {len(taken)} bytes taken off the card, "
          f"the firmware's device tree made of cmdline.txt ({cmdline.decode().strip()!r})...", flush=True)
    sess = PiSession(kernel, card, dtb)
    started = time.monotonic()
    try:
        out = sess.read_until(PROMPT, timeout=timeout)
    except RuntimeError:
        sess.close()
        raise
    print(f"[time] {what}: to the prompt in {time.monotonic() - started:.1f} s", flush=True)
    check("[KERNEL PANIC]" not in out, f"{what}: the machine came up without a kernel panic", out[-2000:])
    return sess, out


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <kernel.img (raspi4b)> <kernel.elf>", file=sys.stderr)
        return 2
    kernel_img, kernel_elf = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    for p in (kernel_img, kernel_elf):
        if not os.path.exists(p):
            print(f"error: not found: {p}", file=sys.stderr)
            return 2
    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message +
              ("" if cond else "  " + str(detail)[-1800:]), flush=True)
        if not cond:
            failures += 1

    work = tempfile.mkdtemp(prefix="malix-pi-card-")
    sess = None
    try:
        # --- the card
        card = os.path.join(work, "card.img")
        subprocess.run(["python3", os.path.join(HERE, "make_sdcard.py"), card, kernel_img,
                        "--system", kernel_elf, "--size-mib", str(SIZE_MIB), "--boot-mib", str(BOOT_MIB)],
                       check=True, stdout=subprocess.DEVNULL)
        host_sum = sha256_of(firmware_takes(card, "kernel8.img", os.path.join(work, "probe.img")))
        check(host_sum == sha256_of(open(kernel_img, "rb").read()),
              "the card was made with the kernel image on its FAT partition, as kernel8.img")

        # --- 1. started as the firmware starts it
        sess, out = start(check, card, work, "Boot 1, the card as made")
        first = next((l.strip() for l in out.splitlines() if l.strip()), "")
        check(first.startswith("[boot] Malix"), "the first thing the machine said was the kernel's own line", first)
        check("[fdt]  model=\"Malix, the card of a Raspberry Pi\"" in out and "(defaults)" not in out,
              "the kernel read the device tree the firmware hands over, and the command line in it", out[-1500:])
        check("[vfs]  the root is on the disk" in out and "[ext2] mounted / from sd0p2" in out,
              "the second partition of the card is the root", out[-1500:])
        check("[fat] mounted /boot from sd0p1" in out and "[blkdev] sd0p1: type 0x0c" in out,
              "and the first is /boot", out[-1500:])
        cmdline = said(sess.run("cat /proc/cmdline"))
        check(cmdline == "root=sd0p2", "told so by cmdline.txt, in the kernel's own name for it", cmdline)
        root_ls = said(sess.run("ls /")).split()
        check(all(n in root_ls for n in ("bin/", "src/", "root/", "boot/")),
              "the root has the tree of the system: its programs, its sources, the home of the one user and the place /boot is mounted on", root_ls)
        boot_ls = said(sess.run("ls /boot")).split()
        check(all(n in boot_ls for n in ("kernel8.img", "config.txt", "cmdline.txt")),
              "and /boot has the kernel, config.txt and cmdline.txt", boot_ls)
        line = next((l.split() for l in said(sess.run("ls -l /boot")).splitlines() if l.endswith(" kernel8.img")), None)
        check(line is not None and int(line[1]) == os.path.getsize(kernel_img),
              "the kernel on the card is as long as the image it was made from", line)
        free_before = int(re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", sess.run("free")).group(3))
        sess.run("echo kept over a poweroff > /root/kept.txt")
        got = said(sess.run("cat /root/kept.txt"))
        check(got == "kept over a poweroff", "a file is made in /root, on the card", got)
        sess.run("echo written to the boot partition > /boot/written-on-the-card.txt")
        got = said(sess.run("cat /boot/written-on-the-card.txt"))
        check(got == "written to the boot partition", "and one in /boot, the FAT partition, which can be written now", got)
        # A page the cache of the disk keeps is never free, and one it lets go
        # becomes free again: so the count may rise over the work, and must not fall
        free_after = int(re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", sess.run("free")).group(3))
        check(free_after >= free_before, f"no page is lost across the card's work ({free_before} free pages before, {free_after} after)",
              (free_before, free_after))
        sess.poweroff()
        full = "".join(sess.transcript)
        check("[KERNEL PANIC]" not in full, "no kernel panic in the whole of the first start", full[-1500:])
        host_checks(card, work, check)
        sess.close()
        sess = None

        # --- 2. the same card again, and an install
        sess, out = start(check, card, work, "Boot 2, the same card again")
        check("[vfs]  the root is on the disk" in out, "the root is on the card again", out[-1500:])
        got = said(sess.run("cat /root/kept.txt"))
        check(got == "kept over a poweroff", "and the file of /root is there after the poweroff", got)
        got = said(sess.run("cat /boot/written-on-the-card.txt"))
        check(got == "written to the boot partition", "and the one in /boot too", got)
        # A build of one tree is one file: the kernel the card was made with
        # is the one /src builds, to the byte.  A file added to the tree of
        # /src is in the image built, and the machine says at its next start
        # how many files it unpacked from it: more than the card's kernel did.
        sess.run("echo Made on the card, by the machine itself. > /src/etc/made-on-the-card.txt")
        got = said(sess.run("cat /src/etc/made-on-the-card.txt"))
        check(got == "Made on the card, by the machine itself.", "a file is added to the tree of /src on the card", got[-200:])
        unpacked = re.search(r"unpacked (\d+) files from initrd \((\d+) bytes\)", "".join(sess.transcript))
        files_before = int(unpacked.group(1))
        print("[test-pi-card] make -C /src install ...", flush=True)
        started = time.monotonic()
        out = sess.run("make -C /src install", timeout=1800.0)
        took = time.monotonic() - started
        faults = [l for l in out.splitlines()
                  if "***" in l or "Stop." in l or ("make:" in l and "directory" not in l)
                  or "No such file" in l or "cannot" in l or "differ" in l or "No space" in l]
        check(not faults, f"make -C /src install ended well, in {took:.0f} s in the guest", faults[-10:] or out[-1500:])
        print(f"[time] make -C /src install took {took:.0f} s in the guest", flush=True)
        built_sum = hash_word(sess.run("sha256sum /boot/kernel8.img"))
        check(built_sum != "" and built_sum == hash_word(sess.run("cat /boot/kernel8.img.sha256")),
              "the image built is /boot/kernel8.img, with the sha256 of it beside it", built_sum)
        check(built_sum != host_sum, "and it is not the image the card was made with: the file added to the tree is in it", built_sum)
        kept = hash_word(sess.run("sha256sum /boot/kernel8.old"))
        check(kept == host_sum, "and the one before is kernel8.old, the image the card was made with", kept)
        names = said(sess.run("ls /boot")).split()
        check("kernel8.new" not in names and "kernel8.old" in names and "kernel8.img.sha256" in names,
              "nothing is left under the name the image is written at first", names)
        sess.poweroff()
        sess.close()
        sess = None
        host_checks(card, work, check)
        taken = firmware_takes(card, "kernel8.img", os.path.join(work, "after.img"))
        check(sha256_of(taken) == built_sum,
              "kernel8.img taken off the card by the host is the image built on the machine, to the byte")
        check(b"Made on the card, by the machine itself." in taken and
              b"Made on the card, by the machine itself." not in open(kernel_img, "rb").read(),
              "and has in it the file added to the tree, which the image the card was made with has not")
        old = the_fat(card).read("kernel8.old")
        check(old is not None and sha256_of(old) == host_sum, "and kernel8.old off the card is the one before, whole")
        check(the_fat(card).read("kernel8.new") is None, "and nothing is left on the card under the name written first")

        # --- 3. started with what the card carries now
        sess, out = start(check, card, work, "Boot 3, the card after the install")
        check("[vfs]  the root is on the disk" in out,
              "the machine comes up in the kernel made on it, with the root on the card", out[-1500:])
        unpacked = re.search(r"unpacked (\d+) files from initrd", out)
        check(unpacked is not None and int(unpacked.group(1)) > files_before,
              f"and it unpacked more files from the image than the card's kernel did, "
              f"{unpacked.group(1) if unpacked else '?'} against {files_before}: it is the kernel made there",
              (files_before, unpacked.group(1) if unpacked else None))
        got = said(sess.run("cat /root/kept.txt"))
        check(got == "kept over a poweroff", "and what was made in /root is still there", got)
        cmdline = said(sess.run("cat /proc/cmdline"))
        check(cmdline == "root=sd0p2", "told so by cmdline.txt again", cmdline)
        # A second install: the one before is the first image built, with its sum
        out = sess.run("make -C /src install", timeout=600.0)
        faults = [l for l in out.splitlines() if "***" in l or "Stop." in l or "cannot" in l or "differ" in l]
        check(not faults, "a second install ends well", faults[-10:] or out[-1500:])
        first_sum = built_sum
        built_sum = hash_word(sess.run("sha256sum /boot/kernel8.img"))
        check(built_sum == first_sum and hash_word(sess.run("cat /boot/kernel8.old.sha256")) == first_sum,
              "and keeps the image of the first as kernel8.old, under the sum it was made with",
              (built_sum, said(sess.run("cat /boot/kernel8.old.sha256"))))
        # An install that stops after its copy: the image lies under the name
        # it is written at, and takes nothing
        sess.run("cp /src/out/malix.img /boot/kernel8.new")
        names = said(sess.run("ls /boot")).split()
        check("kernel8.new" in names, "a copy that stops before it takes its name lies as kernel8.new", names)
        sess.poweroff()
        sess.close()
        sess = None
        host_checks(card, work, check)
        left = the_fat(card).read("kernel8.new")
        check(left is not None and sha256_of(left) == first_sum, "and is whole on the card, as the host reads it")
        check(sha256_of(firmware_takes(card, "kernel8.img", os.path.join(work, "third.img"))) == first_sum,
              "while kernel8.img, which the firmware reads, is the image of the second install")

        # --- 4. the card with that copy lying on it
        sess, out = start(check, card, work, "Boot 4, the card with a copy that stopped")
        unpacked = re.search(r"unpacked (\d+) files from initrd", out)
        check(unpacked is not None and int(unpacked.group(1)) > files_before and "[vfs]  the root is on the disk" in out,
              "the machine comes up in kernel8.img, the image installed: the firmware reads that name, and nothing under another",
              (files_before, unpacked.group(1) if unpacked else None))
        sess.run("rm /boot/kernel8.new")
        sess.poweroff()
        sess.close()
        sess = None
        host_checks(card, work, check)
    except Exception as exc:  # noqa: BLE001  (every failure is the suite's to say)
        failures += 1
        print(f"[fail] the suite stopped on an error: {exc!r}", flush=True)
    finally:
        if sess:
            sess.close()
        subprocess.run(["rm", "-rf", work])

    if failures:
        print(f"test-pi-card: {failures} check(s) failed")
        return 1
    print("test-pi-card: all checks passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
