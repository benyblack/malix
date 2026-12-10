#!/usr/bin/env python3
"""Malix builds all of Malix on Malix, and the bytes are the host's.

The default image carries the tree selfhost/Makefile builds in /src, the
build tools in /bin, and the runtime objects in /lib/mcc.  Malix is booted
with an empty disk, and from its shell

    make -C /src

builds the kernel, the library and every program with /bin/mcc, packs the
initrd and links malix.img.  make again compiles nothing, and a file of
the payload touched has the initrd packed again and the kernel linked
again, with nothing else compiled.  sha256sum on Malix then tells what malix.img, malix.elf, initrd.tar and
malix.map came to, and its lines must be the lines coreutils prints for the
tree the host built with GNU make and mcc-host (make selfhost): the same
bytes, out of Malix's own tools, on Malix.  The image is copied to the
disk, and on the host it is compared with the host's to the byte and
booted through the smoke suite.

Runs inside the build container:  make test-selfhost
  or directly:  python3 scripts/test_selfhost.py <build/malix.elf> \\
                  <build-selfhost/src/out>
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

NAMES = ["malix.img", "malix.elf", "initrd.tar", "malix.map"]
HASH_LINE = re.compile(r"^([0-9a-f]{64})  (.+)$")
BUILD_TIMEOUT = 3600     # a quarter of a minute under emulation; the rest is room for a slow host
COPY_TIMEOUT = 600       # four MB and more to ext2 under emulation: a dozen seconds, more on a busy host


class QemuDiskSession:
    def __init__(self, kernel_elf: str, disk_img: str) -> None:
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", "128M",
            "-smp", str(qemu_hang.default_cpus()),
            "-nic", "none",
            "-nographic",
            "-monitor", "none",
            *qemu_hang.gdb_args(self.gdb_port),
            "-kernel", kernel_elf,
            "-drive", f"file={disk_img},if=none,format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
        ]
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
        )
        os.close(slave_fd)
        self.transcript: list[str] = []

    def read_until(self, marker: str, timeout: float = 15.0) -> str:
        buf = ""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.0, deadline - time.monotonic())
            rlist, _, _ = select.select([self.master_fd], [], [], min(remaining, 0.2))
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 65536)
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
            f"Timed out or died waiting for {marker!r}.\n--- Last of what came ---\n{buf[-3000:]}\n",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def send(self, line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.001)

    def run(self, cmd: str, timeout: float = 30.0) -> str:
        """what the shell said of a command, up to the prompt after it"""
        self.send(cmd)
        out = self.read_until("malix:/# ", timeout=timeout)
        if "[KERNEL PANIC]" in out:
            raise AssertionError(f"Kernel panic during {cmd!r}:\n{out[-3000:]}")
        return out

    def wait_exit(self, timeout: float = 10.0) -> int:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rc = self.proc.poll()
            if rc is not None:
                return rc
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 65536)
                    if chunk:
                        self.transcript.append(chunk.decode("utf-8", errors="replace"))
                except OSError:
                    pass
        msg = qemu_hang.format_timeout(
            "QEMU did not exit after poweroff",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        )
        self.proc.kill()
        raise RuntimeError(msg)

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        os.close(self.master_fd)


def run(cmd, cwd=None, timeout=300):
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
    return proc.returncode, proc.stdout, proc.stderr


def hash_lines(text: str, strip: str) -> list[str]:
    """the lines of sha256sum in what the shell said, the echo of the command
    and the prompt left out, and STRIP taken off the front of each name"""
    lines = []
    for line in text.splitlines():
        m = HASH_LINE.match(line)
        if m:
            name = m.group(2)
            lines.append("%s  %s" % (m.group(1), name[len(strip):] if name.startswith(strip) else name))
    return lines


def dump(disk: str, path: str, to: str) -> None:
    code, _, err = run(["debugfs", "-R", 'dump /%s "%s"' % (path, to), disk])
    if code or not os.path.exists(to):
        raise AssertionError("debugfs could not dump /%s:\n%s" % (path, err))


def digest(path: str) -> str:
    return hashlib.sha256(open(path, "rb").read()).hexdigest()


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <build/malix.elf> <build-selfhost/src/out>", file=sys.stderr)
        return 2
    kernel_elf, host_out = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    for name in NAMES:
        if not os.path.exists(os.path.join(host_out, name)):
            print(f"error: the host's build of the tree has no {name} in {host_out}", file=sys.stderr)
            return 2
    # what the host's tools make of the same tree
    code, want, err = run(["sha256sum"] + NAMES, cwd=host_out)
    if code:
        print("error: sha256sum failed on the host:\n" + err, file=sys.stderr)
        return 2

    workdir = tempfile.mkdtemp(prefix="malix-test-selfhost-")
    disk_img = os.path.join(workdir, "disk.img")
    sess = None
    try:
        run(["dd", "if=/dev/zero", f"of={disk_img}", "bs=1M", "count=32", "status=none"])
        code, _, err = run(["mke2fs", "-t", "ext2", "-b", "4096", "-F", "-q", disk_img])
        if code:
            raise AssertionError("mke2fs failed:\n" + err)

        sess = QemuDiskSession(kernel_elf, disk_img)
        print("[test-selfhost] Booting Malix, the default image, with an empty disk...")
        boot = sess.read_until("malix:/# ", timeout=20.0)
        assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
        assert "[ext2]" in boot, f"The disk was not mounted:\n{boot}"

        print("[test-selfhost] make -C /src: Malix builds all of Malix (seconds, under emulation)...",
              flush=True)
        started = time.monotonic()
        out = sess.run("make -C /src", timeout=BUILD_TIMEOUT)
        assert "make: Entering directory '/src'" in out, out[-3000:]
        assert "mkdir -p out/obj/bin" in out, out[-3000:]
        assert "-kernel 0x40200000 -o out/malix.elf" in out, out[-3000:]
        assert "make: Leaving directory '/src'" in out, out[-3000:]
        assert "make: ***" not in out, out[-3000:]
        compiled = len(re.findall(r"^\[mcc\] compiled ", out, re.M))
        print(f"[pass] make -C /src built the kernel, the library and every program with /bin/mcc: "
              f"{compiled} compiles and links in {time.monotonic() - started:.0f} s")

        # make again: the rule that makes the directories is phony and runs,
        # and nothing else is out of date, so nothing is compiled, linked
        # or packed
        out = sess.run("make -C /src")
        assert "make: Entering directory '/src'" in out, out[-3000:]
        assert "mkdir -p out/obj/bin" in out, out[-3000:]
        assert not re.findall(r"^\[mcc\] ", out, re.M), out[-3000:]
        assert "-kernel 0x40200000" not in out, out[-3000:]
        assert "-cf out/initrd.tar" not in out, out[-3000:]
        print("[pass] make again compiles nothing: everything is up to date")

        # A file of the payload touched: the initrd is packed again, with it
        # the kernel linked again, and nothing else is compiled: the image
        # carries the tree as it is.  A kernel source changed on the host
        # was once left out of the image that way: its kernel was built from
        # the new file and /src in it still had the old one.
        sess.run("touch /src/etc/motd")
        out = sess.run("make -C /src")
        assert "-cf out/initrd.tar" in out, out[-3000:]
        assert re.findall(r"^\[mcc\] compiled (\S+)", out, re.M) == ["kernel/initrd.S"], out[-3000:]
        assert "-kernel 0x40200000 -o out/malix.elf" in out, out[-3000:]
        out = sess.run("make -C /src")
        assert "-cf out/initrd.tar" not in out, out[-3000:]
        assert "-kernel 0x40200000" not in out, out[-3000:]
        assert not re.findall(r"^\[mcc\] ", out, re.M), out[-3000:]
        print("[pass] a file of the payload touched: the initrd is packed again and the kernel linked, nothing else compiled")

        got = hash_lines(sess.run("sha256sum " + " ".join("/src/out/" + n for n in NAMES)), "/src/out/")
        assert got == want.splitlines(), (
            "what Malix built is not what the host built:\n" + "\n".join(got)
            + "\n--- the host's ---\n" + want)
        print("[pass] sha256sum on Malix tells the lines coreutils tells of the host's build: "
              "malix.img, malix.elf, initrd.tar and malix.map are the same bytes "
              f"({os.path.getsize(os.path.join(host_out, 'malix.img'))} bytes of image)")

        sess.run("cp /src/out/malix.img /disk/malix.img", timeout=COPY_TIMEOUT)
        sess.run("cp /src/out/malix.elf /disk/malix.elf", timeout=COPY_TIMEOUT)

        sess.send("poweroff")
        rc = sess.wait_exit(timeout=10.0)
        assert rc == 0, f"Expected QEMU exit code 0, got {rc}"
        full = "".join(sess.transcript)
        assert "[KERNEL PANIC]" not in full, f"Kernel panic:\n{full[-3000:]}"
        print("[pass] clean PSCI poweroff")

        # the image Malix built, read from the disk on the host
        built_img = os.path.join(workdir, "malix.img")
        built_elf = os.path.join(workdir, "malix.elf")
        dump(disk_img, "malix.img", built_img)
        dump(disk_img, "malix.elf", built_elf)
        assert open(built_img, "rb").read() == open(os.path.join(host_out, "malix.img"), "rb").read(), \
            "the image on the disk is not the host's, to the byte"
        assert open(built_elf, "rb").read() == open(os.path.join(host_out, "malix.elf"), "rb").read(), \
            "the ELF on the disk is not the host's, to the byte"
        print("[pass] the image on the disk is the host's build of the tree, to the byte "
              f"({digest(built_img)[:16]}...)")

        # and it boots: the smoke suite against the kernel Malix built
        code, out, err = run(["python3", "scripts/smoke_test.py", built_elf], timeout=600)
        passes = len(re.findall(r"^\[pass\]", out, re.M))
        if code or passes == 0:
            raise AssertionError("the smoke suite failed on the image Malix built:\n"
                                 + "\n".join((out + err).splitlines()[-25:]))
        print(f"[pass] the image Malix built boots and passes the smoke suite ({passes} checks)")

        print("\nMalix builds all of Malix on Malix: all tests passed!")
        return 0
    finally:
        if sess:
            sess.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
