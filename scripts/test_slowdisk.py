#!/usr/bin/env python3
"""A disk that answers slowly, for Malix.

The machine is often a machine on a machine, and when the host is busy the
disk's answers are late.  The block driver waited for an answer with a count
of polls, ten million: a third of a second on a machine under emulation.
An answer later than that failed the read, and the request the driver had
given up on was still the device's, so that the next request took its
answer for its own, and its data for its own data.  In the race suite, on a
slow evening, that was a rename that failed with EIO, a directory that was
not there, and two processes dead on pages of another file's bytes.

QEMU is told over its monitor how much I/O the drive may do a second, and
the guest hashes a file of the disk with sha256sum:

  with one block every two seconds, the hash is the host's, and the machine
  says on the console that each answer was slow;
  with one block every sixteen seconds, past the ten seconds the driver
  waits, the machine says once that the disk did not answer and that
  nothing more is asked of it, a second read comes back at once, and the
  machine still powers off.

On the kernel before the change, the first read of the file failed in each
of the two, and the machine said nothing.

Runs inside the build container:  make test-slowdisk
  or directly:  python3 scripts/test_slowdisk.py <build/malix.elf>
"""

import hashlib
import os
import pty
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402
from test_desktop_smp import qmp_cmd  # noqa: E402

# Five blocks of the file's own: the suite asks for four reads answered late,
# and on a kernel that keeps the metadata of the disk in memory the reads of
# a file are its blocks alone
FILE_KB = 20
# how much I/O the drive may do a second (QEMU's block_set_io_throttle)
SLOW = {"iops": 1, "bps": 2048}    # one block every two seconds
DEAD = {"iops": 100, "bps": 256}   # one block every sixteen seconds
FREE = {"iops": 0, "bps": 0}
ANSWERED = re.compile(r"\[virtio-blk\] a read of \d+ sectors at \d+ was answered after (\d+) ms")
GAVE_UP = re.compile(r"\[virtio-blk\] a read of 8 sectors at \d+ had no answer in (\d+) ms: "
                     r"nothing more is asked of the disk")


class Guest:
    """A machine with the disk on a virtio-blk device QEMU's monitor can slow"""

    def __init__(self, kernel_elf: str, disk_img: str, qmp_sock: str) -> None:
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", "128M",
            "-smp", "4",
            "-nic", "none",
            "-nographic",
            "-monitor", "none",
            "-qmp", f"unix:{qmp_sock},server,nowait",
            *qemu_hang.gdb_args(self.gdb_port),
            "-drive", f"file={disk_img},if=none,format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
            "-kernel", kernel_elf,
        ]
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
        )
        os.close(slave_fd)
        self.text = ""  # everything the serial line printed since the boot
        # the socket is there once QEMU has started
        deadline = time.monotonic() + 10.0
        while not os.path.exists(qmp_sock):
            if time.monotonic() > deadline:
                raise RuntimeError(f"QEMU made no monitor socket at {qmp_sock}")
            time.sleep(0.05)

    def read_chunk(self) -> bytes:
        # nothing more once QEMU is gone (EIO on the pty), and the pty master
        # can briefly answer EAGAIN after select said ready
        try:
            return os.read(self.master_fd, 65536)
        except OSError:
            return b""

    def read_until(self, marker: str, timeout: float) -> str:
        """Reads until `marker` shows up in what arrives from here on."""
        start = len(self.text)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                chunk = self.read_chunk()
                if not chunk:
                    break
                self.text += chunk.decode("utf-8", errors="replace")
                if marker in self.text[start:]:
                    return self.text[start:]
            elif self.proc.poll() is not None:
                break
        raise AssertionError(qemu_hang.format_timeout(
            f"the guest stopped answering: no {marker!r} within {timeout:.0f}s. "
            f"Last serial output:\n{self.text[-1500:]}",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def send(self, line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.001)

    def run(self, cmd: str, timeout: float = 30.0):
        """One command of the shell: what it printed until the prompt, and
        how long that took"""
        self.send(cmd)
        t = time.monotonic()
        out = self.read_until("malix:/# ", timeout)
        # without the echo of the command itself
        return (out.split("\r\n", 1)[1] if "\r\n" in out else out), time.monotonic() - t

    def throttle(self, speed: dict) -> None:
        iops, bps = speed["iops"], speed["bps"]
        qmp_cmd(self.qmp_sock, ("block_set_io_throttle", {
            "device": "hd0",
            "iops": iops, "iops_rd": 0, "iops_wr": 0,
            "bps": bps, "bps_rd": 0, "bps_wr": 0,
            "iops_max": iops, "iops_max_length": 1,
            "bps_max": bps, "bps_max_length": 1,
        }))

    def poweroff(self) -> int:
        """The machine is stopped: its exit code, 0 as a clean stop"""
        self.send("poweroff")
        deadline = time.monotonic() + 30.0
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                return self.proc.returncode
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                chunk = self.read_chunk()
                if chunk:
                    self.text += chunk.decode("utf-8", errors="replace")
        raise AssertionError(qemu_hang.format_timeout(
            "QEMU did not exit after poweroff",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        os.close(self.master_fd)


def boot(kernel_elf: str, disk_img: str, qmp_sock: str) -> Guest:
    g = Guest(kernel_elf, disk_img, qmp_sock)
    g.qmp_sock = qmp_sock
    out = g.read_until("malix:/# ", 30.0)
    assert "[ext2] mounted /disk" in out, f"the disk was not mounted:\n{out[-1500:]}"
    assert "[KERNEL PANIC]" not in out, out[-3000:]
    return g


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = os.path.abspath(sys.argv[1])
    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message + ("" if cond else "  " + str(detail)[-1200:]),
              flush=True)
        if not cond:
            failures += 1

    workdir = tempfile.mkdtemp(prefix="malix-slowdisk-")
    disk_img = os.path.join(workdir, "slow.img")
    qmp_sock = os.path.join(workdir, "qmp.sock")
    content = bytes((i * 7 + (i >> 9) * 13 + 3) & 0xFF for i in range(FILE_KB * 1024))
    want = hashlib.sha256(content).hexdigest()
    g = None
    try:
        root = os.path.join(workdir, "root")
        os.makedirs(root)
        with open(os.path.join(root, "big.bin"), "wb") as f:
            f.write(content)
        subprocess.run(["dd", "if=/dev/zero", f"of={disk_img}", "bs=1M", "count=16", "status=none"],
                       check=True)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", root, "-F", "-q", disk_img],
                       check=True)

        # --- a disk that answers once in two seconds ---
        print("[test-slowdisk] Booting with the disk, then one block every two seconds...", flush=True)
        g = boot(kernel_elf, disk_img, qmp_sock)
        g.throttle(SLOW)
        out, took = g.run("sha256sum /disk/big.bin", timeout=180.0)
        answered = [int(ms) for ms in ANSWERED.findall(g.text)]
        check(want in out, f"sha256sum on Malix of a file of {FILE_KB} KB read from the slow disk is "
              "the host's", out[-800:])
        check(len(answered) >= 4 and all(ms >= 1000 for ms in answered),
              f"the machine says each of the {len(answered)} reads was answered after more than a second",
              f"{len(answered)} lines, the shortest wait {min(answered) if answered else '-'} ms")
        print(f"[time] {len(answered)} reads, "
              f"{min(answered) if answered else 0}-{max(answered) if answered else 0} ms each, "
              f"and the hash took {took:.1f} s")
        check(not GAVE_UP.search(g.text), "no read was given up on", g.text[-800:])
        g.throttle(FREE)
        check(g.poweroff() == 0, "clean poweroff")
        g.close()
        g = None

        # --- a disk past the driver's patience ---
        print("[test-slowdisk] Booting again, then one block every sixteen seconds...", flush=True)
        g = boot(kernel_elf, disk_img, qmp_sock)
        g.throttle(DEAD)
        out, took = g.run("sha256sum /disk/big.bin", timeout=120.0)
        gave_up = GAVE_UP.findall(g.text)
        check(want not in out and len(gave_up) == 1 and took >= 10.0,
              "a read the disk does not answer in ten seconds is given up on, and the machine says so once",
              f"{len(gave_up)} lines say so, and the read took {took:.1f} s")
        print(f"[time] the first read came back after {took:.1f} s")
        out, took = g.run("sha256sum /disk/big.bin", timeout=60.0)
        gave_up = GAVE_UP.findall(g.text)
        check(want not in out and len(gave_up) == 1 and took < 5.0,
              "nothing more is asked of that disk: a second read comes back at once, and nothing new is said",
              f"{len(gave_up)} lines say so, and the read took {took:.1f} s")
        g.throttle(FREE)
        check(g.poweroff() == 0, "the machine still powers off, with a disk it has given up on")
        g.close()
        g = None
    finally:
        if g:
            g.close()
        shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"test-slowdisk: {failures} check(s) failed")
        return 1
    print("test-slowdisk: all checks passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
