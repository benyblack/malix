#!/usr/bin/env python3
"""SD card boot end-to-end test for Malix on QEMU raspi4b.

Boots `qemu-system-aarch64 -M raspi4b -kernel build-raspi4b/malix.img -sd
build/sdcard.img` and verifies: card identification (controller, capacity,
SDSC/SDHC), the MBR partitions, /boot mounted FAT32 with files (including a
VFAT long file name and a subdirectory), exact file contents, the kernel
copy on the FAT partition, /disk ext2 write+read-back, files made, renamed
and removed in /boot (the FAT driver writes: scripts/fatread.py reads what
it wrote back on the host), stable page counts and a clean poweroff.
Smaller FAT16/FAT12 cards are written to as well, and an SDHC-sized (>2 GiB,
sparse) card is read; the partitions are checked with the host's checkers
and the host's reader after each.

Both partitions of the card are then checked with the host's own filesystem
checkers (e2fsck always; fsck.fat when dosfstools is installed), and a card
with Debian's static busybox on its ext2 partition verifies that Linux-ABI
programs read and write /boot through the FAT driver.
"""

import importlib.util
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
PROMPT = "malix:/# "
sys.path.insert(0, HERE)
import qemu_hang  # noqa: E402
import fatread  # noqa: E402

spec = importlib.util.spec_from_file_location(
    "make_sdcard", os.path.join(HERE, "make_sdcard.py"))
mk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mk)


class QemuSession:
    def __init__(self, kernel_img: str, sd_img: str) -> None:
        import pty
        import tty
        self.kernel_img = kernel_img
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "raspi4b",
            "-kernel", kernel_img,
            "-sd", sd_img,
            "-nographic",
            "-monitor", "none",
            *qemu_hang.gdb_args(self.gdb_port),
        ]
        import subprocess
        import time
        self._time = time
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd,
            close_fds=True)
        os.close(slave_fd)
        self.transcript: list[str] = []

    def read_until(self, marker: str, timeout: float = 30.0) -> str:
        import select
        buf = ""
        deadline = self._time.monotonic() + timeout
        while self._time.monotonic() < deadline:
            remaining = max(0.0, deadline - self._time.monotonic())
            rlist, _, _ = select.select([self.master_fd], [], [],
                                        min(remaining, 0.2))
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 4096)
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
            self.gdb_port, kernel_path=self.kernel_img, proc=self.proc,
        ))

    def send(self, line: str) -> None:
        import time
        for ch in (line + "\n").encode("utf-8"):
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.001)

    def run_cmd(self, cmd: str, expect: list[str], timeout: float = 30.0) -> str:
        self.send(cmd)
        out = self.read_until(PROMPT, timeout=timeout)
        if "[KERNEL PANIC]" in out:
            raise AssertionError(f"Kernel panic during {cmd!r}:\n{out}")
        for needle in expect:
            if needle not in out:
                raise AssertionError(
                    f"Command {cmd!r}: expected {needle!r} in output:\n{out}")
        return out

    def close(self) -> None:
        import signal
        import time
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        os.close(self.master_fd)


def parse_free_pages(free_output: str) -> int:
    m = re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", free_output)
    if not m:
        raise AssertionError(
            f"Could not parse Pages(4K) from free output:\n{free_output}")
    return int(m.group(3))


def parse_ls_size(ls_output: str, filename: str) -> int:
    m = re.search(rf"-\s+(\d+)\s+{re.escape(filename)}\b", ls_output)
    if not m:
        raise AssertionError(
            f"Could not find file {filename!r} in ls output:\n{ls_output}")
    return int(m.group(1))


def assert_sd_boot(boot: str, expect_type: str = "SDSC",
                   expect_ext2: bool = True) -> None:
    assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
    assert "[sdhci] emmc at 0xfe300000 (irq 158): SD card ready:" in boot, \
        f"Missing SD card identification:\n{boot}"
    assert f"{expect_type} " in boot or f"{expect_type}," in boot, \
        f"Card not reported as {expect_type}:\n{boot}"
    assert "[sdhci] emmc2 at 0xfe340000 (irq 94): no card present" in boot, \
        f"EMMC2 should report no card:\n{boot}"
    assert "[blkdev] sd0:" in boot, f"Missing blkdev registration:\n{boot}"
    assert "[blkdev] sd0p1: type 0x0c" in boot, \
        f"Missing FAT partition in MBR scan:\n{boot}"
    if expect_ext2:
        assert "[blkdev] sd0p2: type 0x83" in boot, \
            f"Missing ext2 partition in MBR scan:\n{boot}"
        assert "[ext2] mounted /disk from sd0p2" in boot, \
            f"ext2 /disk not mounted:\n{boot}"
    else:
        # A card built with --no-ext2 lists no second partition at all.
        assert "sd0p2" not in boot, f"unexpected second partition:\n{boot}"
    assert "[fat] mounted /boot from sd0p1" in boot, \
        f"FAT /boot not mounted:\n{boot}"
    # A controller whose identification failed (here: EMMC2, no card) must
    # not keep its error status latched: Error Interrupt Status bit 15 masks
    # every later completion.
    assert "error status left latched" not in boot, \
        f"SDHCI error status survived a failed sequence:\n{boot}"


def run_main_card(kernel_img: str, sdcard_img: str) -> None:
    kernel_size = os.path.getsize(kernel_img)
    sess = QemuSession(kernel_img, sdcard_img)
    try:
        print("[test-sdcard] Boot 1: main FAT32 card (SDSC addressing)...")
        boot = sess.read_until(PROMPT, timeout=45.0)
        assert_sd_boot(boot, "SDSC")
        assert "(FAT32," in boot, f"FAT type not reported:\n{boot}"
        print("[pass] Card identified on EMMC (SDSC), MBR parsed, "
              "/boot FAT32 + /disk ext2 mounted")

        free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))

        ls_boot = sess.run_cmd("ls /boot", [
            "config.txt", "kernel8.img",
            "raspi4b-sdcard-longname-test.txt", "docs/"])
        print("[pass] ls /boot lists files including the VFAT long file name "
              "and the docs/ subdirectory")

        sess.run_cmd("cat /boot/config.txt",
                     ["arm_64bit=1", "enable_uart=1", "dtoverlay=disable-bt"])
        flat = "".join(sess.transcript).replace("\r", "")
        assert mk.DEFAULT_CONFIG_TXT.strip() in flat, \
            f"config.txt content mismatch:\n...{flat[-600:]}"
        print("[pass] cat /boot/config.txt reproduces the file exactly")

        sess.run_cmd("cat /boot/raspi4b-sdcard-longname-test.txt",
                     ["VFAT long file name", "FAT12/16/32 driver"])
        print("[pass] long-name file content read back")

        notes_out = sess.run_cmd("cat /boot/docs/notes.md", [
            "Malix Raspberry Pi 4B SD card boot notes"], timeout=45.0)
        expected_notes = mk.NOTES_CONTENT
        flat = "".join(sess.transcript).replace("\r", "")
        assert expected_notes.strip() in flat, \
            f"multi-KB notes.md content mismatch:\n{flat[-600:]}"
        print(f"[pass] multi-KB text file ({len(expected_notes)} bytes) "
              "read back exactly from a subdirectory")

        ls_size = parse_ls_size(ls_boot, "kernel8.img")
        assert ls_size == kernel_size, (
            f"FAT kernel copy size {ls_size} != kernel image {kernel_size}")
        print(f"[pass] FAT copy of the kernel has the right size "
              f"({kernel_size} bytes)")

        sess.run_cmd("echo persistent_hello > /disk/hello", [])
        sess.run_cmd("cat /disk/hello", ["persistent_hello"])
        sess.run_cmd("ls /disk", ["hello.txt", "lost+found/", "notes/"])
        sess.run_cmd("ls /disk/notes", ["readme.md"])
        print("[pass] /disk ext2 write + read back (incl. mke2fs-seeded files)")

        fat_write_checks(sess)
        # Many files at once: each long name takes three entries, so forty of
        # them take more than the root directory of a FAT32 has in the cluster
        # it is made with, and the directory grows by a cluster to hold them.
        for i in range(40):
            sess.run_cmd("echo %d > /boot/many-files-number-%02d.txt" % (i, i), [])
        sess.run_cmd("ls /boot", ["many-files-number-00.txt", "many-files-number-39.txt"])
        sess.run_cmd("cat /boot/many-files-number-37.txt", ["37"])
        for i in range(40):
            sess.run_cmd("rm /boot/many-files-number-%02d.txt" % i, [])
        out = sess.run_cmd("ls /boot", ["config.txt", "kernel8.img"])
        assert "many-files" not in out, f"a file removed from /boot is still listed:\n{out}"
        print("[pass] forty files with long names at once in /boot: the directory "
              "grows to hold them, and they go again")

        free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_before == free_after, (
            f"Page leak across the SD workload: before={free_before}, "
            f"after={free_after}")
        print(f"[pass] zero leaked pages ({free_after} free pages)")

        sess.send("poweroff")
        halt = sess.read_until("[power] System halted.", timeout=15.0)
        full = "".join(sess.transcript)
        assert "[KERNEL PANIC]" not in full, f"Kernel panic on poweroff:\n{full}"
        assert "[power] System halted." in halt
        assert "error status left latched" not in full, \
            f"SDHCI error status survived the workload:\n{full}"
        print("[pass] clean poweroff")
    finally:
        sess.close()

    host_fsck_checks(sdcard_img)
    host_read_back(sdcard_img)
    run_busybox_variant(kernel_img, sdcard_img)


def fat_write_checks(sess: QemuSession) -> None:
    """The FAT driver writes: a file is made, read back, renamed under a
    long name and removed; a directory is made with a file in it"""
    sess.run_cmd("echo written by Malix > /boot/written-by-malix.txt", [])
    sess.run_cmd("cat /boot/written-by-malix.txt", ["written by Malix"])
    sess.run_cmd("mv /boot/written-by-malix.txt /boot/renamed-by-malix.txt", [])
    sess.run_cmd("rm /boot/renamed-by-malix.txt", [])
    out = sess.run_cmd("ls /boot", ["config.txt", "kernel8.img"])
    assert "written-by-malix" not in out and "renamed-by-malix" not in out, \
        f"a file removed from /boot is still listed:\n{out}"
    sess.run_cmd("mkdir /boot/made-by-malix", [])
    sess.run_cmd("echo inside > /boot/made-by-malix/inside.txt", [])
    sess.run_cmd("cat /boot/made-by-malix/inside.txt", ["inside"])
    print("[pass] /boot is written: a file made, read back, renamed and "
          "removed, and a directory made with a file in it")


def host_read_back(sdcard_img: str) -> None:
    """what the kernel wrote in /boot, read by the host's own reader: the
    directory with its file, the files that were removed not there, and
    config.txt as the card was made with"""
    fat = fatread.Fat(partition_bytes(sdcard_img, 1))
    names = {name: attr for name, _size, _cl, attr in fat.ls()}
    assert "made-by-malix" in names and names["made-by-malix"] & 0x10, \
        f"the directory made in /boot is not on the partition as the host reads it: {sorted(names)}"
    assert "written-by-malix.txt" not in names and "renamed-by-malix.txt" not in names, \
        f"a removed file is on the partition as the host reads it: {sorted(names)}"
    assert not any(n.startswith("many-files") for n in names), \
        f"a file of the forty is on the partition as the host reads it: {sorted(names)}"
    assert fat.read("config.txt") == mk.DEFAULT_CONFIG_TXT.encode(), \
        "config.txt as the host reads it is not what the card was made with"
    print("[pass] the host's own reader of FAT sees the directory made and "
          "the files removed, and config.txt as it was")


def run_variant(kernel_img: str, sd_img: str, fat_type: str,
                card_type: str, label: str, write: bool = False) -> None:
    sess = QemuSession(kernel_img, sd_img)
    try:
        print(f"[test-sdcard] Boot: {label}...")
        boot = sess.read_until(PROMPT, timeout=45.0)
        assert_sd_boot(boot, card_type, expect_ext2=False)
        assert f"(FAT{fat_type}," in boot, \
            f"Expected FAT{fat_type} mount, got:\n{boot[-2000:]}"
        if card_type == "SDHC":
            assert "SDHC block-addressed" in boot, \
                f"SDHC addressing not reported:\n{boot}"
            m = re.search(r"SD card ready: (\d+) sectors", boot)
            assert m and int(m.group(1)) > 2 * 1024 * 1024 * 1024 // 512, \
                f"SDHC capacity not > 2 GiB:\n{boot}"
        sess.run_cmd("ls /boot", ["config.txt", "kernel8.img"])
        sess.run_cmd("cat /boot/config.txt", ["arm_64bit=1"])
        print(f"[pass] {label}")
        if not write:
            return
        # the same writes as on the main card, through the FAT of this type
        free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        fat_write_checks(sess)
        free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_before == free_after, (
            f"Page leak across the writes on the FAT{fat_type} card: "
            f"before={free_before}, after={free_after}")
        print(f"[pass] zero leaked pages over the writes ({free_after} free pages)")
        sess.send("poweroff")
        sess.read_until("[power] System halted.", timeout=15.0)
        full = "".join(sess.transcript)
        assert "[KERNEL PANIC]" not in full, f"Kernel panic on poweroff:\n{full}"
        assert "error status left latched" not in full, \
            f"SDHCI error status survived the workload:\n{full}"
        print("[pass] clean poweroff")
    finally:
        sess.close()


def build_image(out: str, kernel: str, *extra: str) -> None:
    subprocess.run(
        ["python3", os.path.join(HERE, "make_sdcard.py"), out, kernel, *extra],
        check=True,
    )


FAT_TYPES = {0x01, 0x04, 0x06, 0x0B, 0x0C, 0x0E}


def host_fsck_checks(sdcard_img: str) -> None:
    """Run the host's read-only filesystem checkers over every partition of
    the card (after the guest has used it)."""
    with open(sdcard_img, "rb") as f:
        mbr = f.read(512)
    assert mbr[510:512] == b"\x55\xaa", "missing MBR signature"
    parts = []
    for i in range(4):
        entry = mbr[0x1BE + 16 * i:0x1BE + 16 * (i + 1)]
        ptype = entry[4]
        lba, count = struct.unpack_from("<II", entry, 8)
        if ptype != 0:
            parts.append((i + 1, ptype, lba, count))
    assert parts, "the MBR lists no partitions"

    fsck_fat = shutil.which("fsck.fat") or shutil.which("dosfsck")
    checked = []
    with open(sdcard_img, "rb") as img:
        for number, ptype, lba, count in parts:
            img.seek(lba * 512)
            with tempfile.NamedTemporaryFile(suffix=".part", delete=False) as tf:
                remaining = count * 512
                while remaining > 0:
                    chunk = img.read(min(1 << 20, remaining))
                    assert chunk, "image shorter than its partition table"
                    tf.write(chunk)
                    remaining -= len(chunk)
                part_path = tf.name
            try:
                if ptype == 0x83:
                    rc = subprocess.run(["e2fsck", "-fn", part_path],
                                        capture_output=True, text=True).returncode
                    assert rc == 0, f"e2fsck on partition {number} rc={rc}"
                    checked.append(f"p{number} e2fsck clean")
                elif ptype in FAT_TYPES and fsck_fat:
                    rc = subprocess.run([fsck_fat, "-n", part_path],
                                        capture_output=True, text=True).returncode
                    assert rc == 0, f"fsck.fat on partition {number} rc={rc}"
                    checked.append(f"p{number} fsck.fat clean")
            finally:
                os.unlink(part_path)
    assert checked, f"no partition of {parts!r} could be checked"
    if not fsck_fat:
        print("[note] fsck.fat not installed; FAT partition not fsck'ed "
              "(dosfstools in the build image adds this)")
    print(f"[pass] host filesystem checkers clean ({', '.join(checked)})")


WRITE_TEST_SH = """\
/disk/bin/busybox echo written by busybox > /boot/busybox.txt
/disk/bin/busybox cat /boot/busybox.txt
/disk/bin/busybox mkdir /boot/busybox-dir
/disk/bin/busybox ls /boot
"""


def partition_bytes(sdcard_img: str, number: int) -> bytes:
    """the bytes of partition NUMBER of the card, for the host's readers"""
    with open(sdcard_img, "rb") as f:
        mbr = f.read(512)
    entry = mbr[0x1BE + 16 * (number - 1):0x1BE + 16 * number]
    lba, count = struct.unpack_from("<II", entry, 8)
    assert entry[4] != 0, f"the card has no partition {number}"
    with open(sdcard_img, "rb") as f:
        f.seek(lba * 512)
        return f.read(count * 512)


def run_busybox_variant(kernel_img: str, sdcard_img: str, fat_type: str = "32",
                        size_mib: int = 512, boot_mib: int = 256) -> None:
    """Linux-ABI programs on the card: busybox reads and writes /boot through
    the FAT driver, and fsck.fat says the partition is clean after."""
    busybox = shutil.which("busybox")
    if not busybox:
        print("[note] no static busybox available; skipping Linux-ABI /boot check")
        return
    extra = tempfile.mkdtemp(prefix="sdcard-extra")
    img = os.path.join(os.path.dirname(os.path.abspath(sdcard_img)) or ".",
                       f"sdcard-busybox-test.img")
    try:
        os.makedirs(os.path.join(extra, "bin"))
        shutil.copy2(busybox, os.path.join(extra, "bin", "busybox"))
        with open(os.path.join(extra, "write_test.sh"), "w") as f:
            f.write(WRITE_TEST_SH)
        build_image(img, kernel_img, "--size-mib", str(size_mib),
                    "--boot-mib", str(boot_mib), "--extra-dir", extra)
        sess = QemuSession(kernel_img, img)
        try:
            print("[test-sdcard] Boot: card with static busybox (Linux ABI)...")
            boot = sess.read_until(PROMPT, timeout=45.0)
            assert_sd_boot(boot, "SDSC")
            assert f"(FAT{fat_type}," in boot, f"Expected FAT{fat_type}:\n{boot}"
            sess.run_cmd("/disk/bin/busybox cat /boot/config.txt", ["arm_64bit=1"])
            sess.run_cmd("/disk/bin/busybox ls /boot",
                         ["config.txt", "docs", "kernel8.img",
                          "raspi4b-sdcard-longname-test.txt"])
            out = sess.run_cmd("/disk/bin/busybox sh /disk/write_test.sh",
                               ["written by busybox", "busybox-dir", "busybox.txt",
                                "config.txt", "kernel8.img", "docs"])
            print("[pass] Linux-ABI busybox reads /boot and writes to it: a "
                  "file and a directory made")
        finally:
            sess.close()
        host_fsck_checks(img)
        fat = fatread.Fat(partition_bytes(img, 1))
        assert fat.read("busybox.txt") == b"written by busybox\n", \
            "the file busybox wrote is not on the partition as the host reads it"
        print("[pass] the file busybox wrote is on the partition as the host reads it")
    finally:
        shutil.rmtree(extra, ignore_errors=True)
        if os.path.exists(img):
            os.unlink(img)


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <build/sdcard.img> "
              f"<build-raspi4b/malix.img>", file=sys.stderr)
        return 2

    sdcard_img = sys.argv[1]
    kernel_img = sys.argv[2]
    for p in (sdcard_img, kernel_img):
        if not os.path.exists(p):
            print(f"error: image not found: {p}", file=sys.stderr)
            return 2

    here = os.path.dirname(os.path.abspath(sdcard_img)) or "."

    run_main_card(kernel_img, sdcard_img)

    sdhc_img = os.path.join(here, "sdcard-sdhc-test.img")
    fat16_img = os.path.join(here, "sdcard-fat16-test.img")
    fat12_img = os.path.join(here, "sdcard-fat12-test.img")
    try:
        build_image(sdhc_img, kernel_img, "--size-mib", "4096",
                    "--no-ext2")
        host_fsck_checks(sdhc_img)
        run_variant(kernel_img, sdhc_img, "32", "SDHC",
                    "SDHC-sized card (4 GiB sparse, block addressing)")
        build_image(fat16_img, kernel_img, "--size-mib", "64",
                    "--boot-mib", "32", "--type", "fat16", "--no-ext2")
        host_fsck_checks(fat16_img)
        run_variant(kernel_img, fat16_img, "16", "SDSC", "FAT16 small card", write=True)
        host_fsck_checks(fat16_img)
        host_read_back(fat16_img)
        build_image(fat12_img, kernel_img, "--size-mib", "16",
                    "--boot-mib", "8", "--type", "fat12", "--no-ext2")
        host_fsck_checks(fat12_img)
        run_variant(kernel_img, fat12_img, "12", "SDSC", "FAT12 small card", write=True)
        host_fsck_checks(fat12_img)
        host_read_back(fat12_img)
    finally:
        for p in (sdhc_img, fat16_img, fat12_img):
            if os.path.exists(p):
                os.unlink(p)

    print("\nAll Malix SD card boot tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
