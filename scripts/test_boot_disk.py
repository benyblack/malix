#!/usr/bin/env python3
"""The disk starts the machine by itself.

Under QEMU the kernel came from the command line, -kernel, and on a Mac the
window read the kernel out of the disk and started it itself: no machine
started from the disk alone.  A system disk has a partition table now, and a
boot script in the /boot of its partition (scripts/install.py).  Debian's
U-Boot, as the package u-boot-qemu keeps it, is started here as the firmware
of QEMU's virt machine with that disk and nothing else, and no key is
pressed.

  1.  U-Boot's own boot flow finds the script and starts the kernel it names:
      the machine comes up with the partition as the root, as the script told
      the kernel, and U-Boot's banner is the first thing the machine said.
  2.  make -C /src install on it, then reboot: U-Boot starts again, the script
      takes the image the system built, and the machine comes back with the
      root on the disk.  e2fsck says the partition is clean after the stop.
  3.  The two of an install.  Where the new image has no sum beside it, it is
      not taken and the one before is, though the new one be no image at all;
      where a sum stands beside the new one it is taken, though it be no
      image: the sum is not computed by the script, and nothing comes up.  So
      the kernel comes from /boot of the disk, and from nowhere else.

usage: test_boot_disk.py <kernel.elf> <kernel.img>
"""

import hashlib
import os
import re
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import debian_toolchain as dt  # noqa: E402
import install as installer  # noqa: E402

SIZE_MIB = 128
NOT_AN_IMAGE = 1 << 20      # how much of no image the new kernel is, where it is none
FOUND = re.compile(r"Booting bootflow '\S+' with script")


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
        parts = line.split()
        if len(parts) == 2 and len(parts[0]) == 64 and all(c in "0123456789abcdef" for c in parts[0]):
            return parts[0]
    return ""


def to_prompt(sess, timeout: float) -> str:
    """what the machine said to its prompt, or to the end of the time"""
    try:
        sess.read_until("malix:/# ", timeout)
    except RuntimeError:
        pass
    return sess.said()


def disk_with(work: str, name: str, elf: str, img: str, new_is_an_image: bool, new_sum: bool,
              old: bool) -> str:
    """A system disk whose /boot holds what an install can leave.  The new image
    is the image under test, or NOT_AN_IMAGE bytes that are no image where
    NEW_IS_AN_IMAGE is false; a sum stands beside it where NEW_SUM is; and
    where OLD is, the image under test is the one before, malix.old.img, with
    its sum."""
    stage = os.path.join(work, name)
    installer.stage_tree(stage, elf, img)
    boot = os.path.join(stage, "boot")
    image, total = os.path.join(boot, "malix.img"), os.path.join(boot, "malix.img.sha256")
    host_sum = sha256_of(img)
    if old:
        os.replace(image, os.path.join(boot, "malix.old.img"))
        with open(os.path.join(boot, "malix.old.img.sha256"), "w") as f:
            f.write(f"{host_sum}  malix.old.img\n")
    if not new_is_an_image:
        with open(image, "wb") as f:
            f.write(os.urandom(NOT_AN_IMAGE))
    if new_sum:
        with open(total, "w") as f:
            f.write(f"{sha256_of(image)}  malix.img\n")
    else:
        os.remove(total)
    disk = os.path.join(work, name + ".img")
    installer.write_disk(disk, stage, SIZE_MIB)
    return disk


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

    work = tempfile.mkdtemp(prefix="malix-boot-")
    sess = None
    try:
        # --- 1. by itself
        print("[test-boot-disk] Boot 1, the disk and U-Boot, and no kernel on the command line...", flush=True)
        disk = os.path.join(work, "system.img")
        installer.make_disk(elf, img, disk, SIZE_MIB)
        sess = dt.QemuFirmwareSession(disk)
        out = to_prompt(sess, 75.0)
        check("malix:/# " in out,
              "with U-Boot as the firmware and no kernel given, the machine comes up from the disk by itself",
              out[-2500:])
        first = next((l.strip() for l in out.splitlines() if l.strip()), "")
        check(first.startswith("U-Boot 20"),
              "and the first thing the machine said was U-Boot's banner, for no kernel was given", first)
        check(FOUND.search(out) is not None,
              "U-Boot's own boot flow found the script in /boot and ran it", [l for l in out.splitlines() if "bootflow" in l][-4:])
        check("[vfs]  the root is on the disk" in out, "and the kernel took the partition as the root", out[-1500:])
        cmdline = said(sess.run("cat /proc/cmdline"))
        check(cmdline == "root=vblk0p1", "told so by the script, in the kernel's own name for it", cmdline)
        bootfiles = said(sess.run("ls /boot")).split()
        check(all(name in bootfiles for name in ("boot.scr", "malix.img", "malix.img.sha256")),
              "and /boot has the script, the image and its sum", bootfiles)

        # --- 2. install, and reboot
        print("[test-boot-disk] make -C /src install, then reboot...", flush=True)
        started = time.monotonic()
        out = sess.run("make -C /src install", timeout=1200)
        took = time.monotonic() - started
        faults = [l for l in out.splitlines()
                  if ("make:" in l and "directory" not in l) or "No such file" in l or "cannot" in l]
        check(not faults, f"make -C /src install ended well, in {took:.0f} s in the guest", faults[-10:] or out[-1500:])
        print(f"[time] make -C /src install took {took:.0f} s in the guest")
        built_sum = hash_word(sess.run("sha256sum /boot/malix.img"))
        check(built_sum != "" and built_sum == hash_word(sess.run("cat /boot/malix.img.sha256")),
              "the image built is /boot/malix.img, with the sha256 of it beside it", built_sum)
        kept = said(sess.run("cat /boot/malix.old.img.sha256"))
        check(kept == f"{host_sum}  malix.img", "and the one before is malix.old.img, under the sum it was made with", kept)
        sess.transcript = []
        started = time.monotonic()
        sess.send("reboot")
        out = to_prompt(sess, 120.0)
        came_back = "malix:/# " in out
        check(came_back and "U-Boot 20" in out,
              f"reboot: U-Boot starts the machine again from the disk, and it comes back, in {time.monotonic() - started:.0f} s",
              out[-2500:])
        check(came_back and FOUND.search(out) is not None and "[vfs]  the root is on the disk" in out,
              "by the script again, with the partition as the root", out[-1500:])
        if came_back:
            cmdline = said(sess.run("cat /proc/cmdline"))
            check(cmdline == "root=vblk0p1", "as before", cmdline)
        sess.check_kernel_log("the second boot")
        sess.poweroff()
        sess.close()
        sess = None
        partition = os.path.join(work, "partition.img")
        installer.partition_image(disk, partition)
        rc, o, _ = dt.run(["e2fsck", "-fn", partition])
        check(rc == 0, "e2fsck -fn of the partition after the install and the stop: clean", o[-400:])

        # --- 3. the two of an install
        print("[test-boot-disk] Boot 3, a new image that is no image, with no sum beside it, and the one before...",
              flush=True)
        disk = disk_with(work, "old-one", elf, img, new_is_an_image=False, new_sum=False, old=True)
        sess = dt.QemuFirmwareSession(disk)
        out = to_prompt(sess, 75.0)
        # U-Boot says of a file it could not load and not of one it could: the sum
        # of the new one is not there to be loaded, the one before comes up
        check("malix:/# " in out and "Failed to load '/boot/malix.img.sha256'" in out and
              "Failed to load '/boot/malix.old.img'" not in out and "Bad Linux ARM64 Image magic!" not in out and
              "[vfs]  the root is on the disk" in out,
              "where the new image has no sum beside it, it is not taken and the one before is: the machine comes up",
              out[-2500:])
        sess.poweroff()
        sess.close()
        sess = None

        print("[test-boot-disk] Boot 4, a new image that is no image, with a sum beside it...", flush=True)
        disk = disk_with(work, "under-a-sum", elf, img, new_is_an_image=False, new_sum=True, old=True)
        sess = dt.QemuFirmwareSession(disk)
        try:
            sess.read_until("Bad Linux ARM64 Image magic!", 75.0)
        except RuntimeError:
            pass
        out = to_prompt(sess, 5.0)
        check("malix:/# " not in out and "Bad Linux ARM64 Image magic!" in out,
              "where a sum stands beside the new image, it is taken, and as it is no image nothing comes up: "
              "the sum is not computed by the script, and the one before is not taken in its place", out[-1500:])
        sess.close()
        sess = None
    finally:
        if sess:
            sess.close()
        subprocess.run(["rm", "-rf", work])

    if failures:
        print(f"test-boot-disk: {failures} check(s) failed")
        return 1
    print("test-boot-disk: all checks passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
