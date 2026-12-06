#!/usr/bin/env python3
"""Malix builds all of Malix on Malix, natively on Apple Silicon.

The default image of the Apple Silicon board carries the tree
selfhost/Makefile builds in /src, the build tools in /bin and the runtime
objects in /lib/mcc.  It is booted on the native VM with an empty disk,
and

    make -C /src BOARD_FLAGS=-DBOARD_APPLEVZ=1 KERNEL_BASE=0x70000000

builds the kernel, the library and every program with /bin/mcc.  What
sha256sum tells of malix.img, malix.elf, initrd.tar and malix.map on Malix
must be what the host's tools tell of the tree the host built with GNU
make and mcc-host (make BOARD=applevz selfhost).

Then the image Malix built is copied to the disk and booted in its turn.
It is a Malix whose kernel, programs and tools are all Malix's own, and
on it the same make builds the same bytes again: the fixed point, an
image that builds itself.  Nothing is emulated here, so it is quick; the
same build under QEMU is make test-selfhost.

Requires macOS on Apple Silicon, and Docker for mke2fs and debugfs.

Runs on the host:  make test-vm-selfhost
  or directly:  python3 scripts/test_vm_selfhost.py
"""

import hashlib
import os
import platform
import pty
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time
import tty

DOCKER_IMAGE = "malix-dev"
NAMES = ["malix.img", "malix.elf", "initrd.tar", "malix.map"]
# the Apple Silicon board, as selfhost/Makefile takes it on its command line
BOARD = ["BOARD_FLAGS=-DBOARD_APPLEVZ=1", "KERNEL_BASE=0x70000000"]
BUILD = "make -C /src " + " ".join(BOARD)
HASH_LINE = re.compile(r"^([0-9a-f]{64})  (.+)$")
BUILD_TIMEOUT = 3600


class VmSession:
    def __init__(self, launcher: str, kernel_img: str, disk_img: str, cpus: int = 2,
                 mem_mib: int = 128) -> None:
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            launcher,
            "--kernel", kernel_img,
            "--cpus", str(cpus),
            "--mem", str(mem_mib),
            "--disk", disk_img,
        ]
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
        )
        os.close(slave_fd)
        self.transcript: list[str] = []

    def read_until(self, marker: str, timeout: float = 20.0) -> str:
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
        raise RuntimeError(
            f"Timed out or died waiting for {marker!r}.\n--- Last of what came ---\n{buf[-3000:]}\n"
        )

    def send(self, line: str) -> None:
        os.write(self.master_fd, (line + "\n").encode("utf-8"))

    def run(self, cmd: str, timeout: float = 30.0) -> str:
        """what the shell said of a command, up to the prompt after it"""
        self.send(cmd)
        out = self.read_until("malix:/# ", timeout=timeout)
        if "[KERNEL PANIC]" in out:
            raise AssertionError(f"Kernel panic during {cmd!r}:\n{out[-3000:]}")
        return out

    def build(self) -> str:
        """the build run, and said of; what it printed if it went wrong"""
        started = time.monotonic()
        out = self.run(BUILD, timeout=BUILD_TIMEOUT)
        took = time.monotonic() - started
        for needle in ("make: Entering directory '/src'", "mkdir -p out/obj/bin",
                       "-kernel 0x70000000 -o out/malix.elf", "make: Leaving directory '/src'"):
            assert needle in out, f"{needle!r} is missing from what the build said:\n{out[-4000:]}"
        assert "make: ***" not in out, f"The build failed:\n{out[-4000:]}"
        compiled = len(re.findall(r"^\[mcc\] compiled ", out, re.M))
        return "%d compiles and links in %.1f s" % (compiled, took)

    def uptodate(self) -> None:
        """the build run again: the rule that makes the directories is phony
        and runs, and nothing else is out of date"""
        out = self.run(BUILD)
        for needle in ("make: Entering directory '/src'", "mkdir -p out/obj/bin",
                       "make: Leaving directory '/src'"):
            assert needle in out, f"{needle!r} is missing from what make said:\n{out[-4000:]}"
        assert not re.findall(r"^\[mcc\] ", out, re.M), f"make again compiled:\n{out[-4000:]}"
        assert "-kernel 0x70000000" not in out, f"make again linked the kernel:\n{out[-4000:]}"
        assert "-cf out/initrd.tar" not in out, f"make again packed the initrd:\n{out[-4000:]}"

    def hashes(self) -> list[str]:
        said = self.run("sha256sum " + " ".join("/src/out/" + n for n in NAMES))
        lines = []
        for line in said.splitlines():
            m = HASH_LINE.match(line)
            if m:
                lines.append("%s  %s" % (m.group(1), m.group(2).replace("/src/out/", "")))
        return lines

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
        self.proc.kill()
        raise RuntimeError("malix-vm did not exit after poweroff")

    def poweroff(self) -> None:
        self.send("poweroff")
        rc = self.wait_exit(timeout=10.0)
        assert rc == 0, f"Expected malix-vm exit code 0, got {rc}"
        assert "[KERNEL PANIC]" not in "".join(self.transcript), "Kernel panic"

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        os.close(self.master_fd)


def in_docker(args: list[str], workdir: str) -> None:
    """an ext2 tool of the build container, on the files of WORKDIR"""
    res = subprocess.run(["docker", "run", "--rm", "-v", f"{workdir}:/work", DOCKER_IMAGE] + args,
                         capture_output=True, text=True)
    assert res.returncode == 0, "%s failed:\n%s%s" % (args[0], res.stdout, res.stderr)


def digest(path: str) -> str:
    return hashlib.sha256(open(path, "rb").read()).hexdigest()


def main() -> int:
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        print("error: test_vm_selfhost.py requires macOS on Apple Silicon (arm64)", file=sys.stderr)
        return 2
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    launcher = sys.argv[1] if len(sys.argv) > 1 else os.path.join(repo_root, "build", "malix-vm")
    image = os.path.join(repo_root, "build-applevz", "malix.img")
    host_out = os.path.join(repo_root, "build-selfhost-applevz", "src", "out")
    for path in [launcher, image] + [os.path.join(host_out, n) for n in NAMES]:
        if not os.path.exists(path):
            print(f"error: not found: {path} (make vm-build BOARD=applevz build BOARD=applevz selfhost)",
                  file=sys.stderr)
            return 2
    # what the host's tools make of the same tree
    want = ["%s  %s" % (digest(os.path.join(host_out, n)), n) for n in NAMES]

    workdir = tempfile.mkdtemp(prefix="malix_vm_selfhost_")
    disk_img = os.path.join(workdir, "disk.img")
    built_img = os.path.join(workdir, "malix.img")
    sess = None
    try:
        with open(disk_img, "wb") as f:
            f.truncate(32 * 1024 * 1024)
        in_docker(["mke2fs", "-t", "ext2", "-b", "4096", "-F", "-q", "/work/disk.img"], workdir)

        # --- boot 1: the default image builds all of Malix
        print("[test-vm-selfhost] Boot 1: the default image, with an empty disk...")
        sess = VmSession(launcher, image, disk_img)
        boot = sess.read_until("malix:/# ", timeout=20.0)
        assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
        assert "[ext2] mounted /disk" in boot, f"The disk was not mounted:\n{boot}"
        print(f"[pass] {sess.build()}: make -C /src built the kernel, the library and every "
              "program with /bin/mcc", flush=True)
        sess.uptodate()
        print("[pass] make again compiles nothing: everything is up to date", flush=True)
        got = sess.hashes()
        assert got == want, ("what Malix built is not what the host built:\n" + "\n".join(got)
                             + "\n--- the host's ---\n" + "\n".join(want))
        print("[pass] sha256sum on Malix tells the lines the host's tools tell of its own build: "
              "malix.img, malix.elf, initrd.tar and malix.map are the same bytes "
              f"({os.path.getsize(os.path.join(host_out, 'malix.img'))} bytes of image)", flush=True)
        sess.run("cp /src/out/malix.img /disk/malix.img")
        sess.poweroff()
        sess.close()
        sess = None
        print("[pass] clean poweroff")

        in_docker(["debugfs", "-R", 'dump /malix.img "/work/malix.img"', "/work/disk.img"], workdir)
        assert open(built_img, "rb").read() == open(os.path.join(host_out, "malix.img"), "rb").read(), \
            "the image on the disk is not the host's build of the tree, to the byte"
        print(f"[pass] the image on the disk is the host's build of the tree, to the byte "
              f"({digest(built_img)[:16]}...)", flush=True)

        # --- boot 2: the image Malix built boots, and builds the same bytes again
        print("[test-vm-selfhost] Boot 2: the image Malix built...")
        sess = VmSession(launcher, built_img, disk_img)
        boot = sess.read_until("malix:/# ", timeout=20.0)
        assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
        assert "[ext2] mounted /disk" in boot, f"The disk was not mounted:\n{boot}"
        out = sess.run("ls /bin")
        for tool in ("mcc", "make", "tar", "cp", "sha256sum"):
            assert tool in out, f"{tool} is not in /bin of the image Malix built:\n{out}"
        print("[pass] the image Malix built boots: its kernel, its programs and its tools "
              "are all its own", flush=True)
        print(f"[pass] {sess.build()}: on it, make -C /src built all of Malix again", flush=True)
        again = sess.hashes()
        assert again == want, ("the image Malix built did not build itself:\n" + "\n".join(again)
                               + "\n--- built the first time ---\n" + "\n".join(want))
        print("[pass] the fixed point: the bytes are the same again, malix.img, malix.elf, "
              "initrd.tar and malix.map")
        sess.uptodate()
        print("[pass] make again compiles nothing: everything is up to date")
        sess.poweroff()
        sess.close()
        sess = None
        print("[pass] clean poweroff")

        print("\nMalix builds all of Malix on Malix, natively: all tests passed!")
        return 0
    finally:
        if sess:
            sess.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
