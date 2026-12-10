#!/usr/bin/env python3
"""The build tools on Malix: make, tar, cp and sha256sum build a program there.

A small project goes onto an ext2 disk, its files dated at the epoch, with
a makefile in the words of selfhost/Makefile; and on a booted Malix, from
the shell, make builds it with /bin/mcc, make again finds nothing to do,
touch and make build one file of it again, a program made again over a
file that had lost its bits has them again, cp copies, tar packs what was
built, and sha256sum tells what every file came to.  The host builds the
same project with GNU make and mcc-host from the same runtime objects and
packs it with GNU tar: the lines Malix prints must be the lines coreutils
prints here, and the archive on the disk must be GNU tar's to the byte.
So the same bytes come out of Malix's own tools, on Malix.

Runs inside the build container:  make test-selfhost-tools
  or directly:  python3 scripts/test_selfhost_tools.py <build/malix.elf> \\
                  <build/rootfs/lib/mcc> <build/mcc-host>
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

# the project: a program of two files of C and one of assembly, with a
# header, linked as Malix's programs link.  The makefile keeps to what
# GNU make and Malix's make both read
PROJECT = {
    "Makefile": """\
CC      := /bin/mcc
CFLAGS  := -Iinclude
OUT     := out
RUNTIME := /lib/mcc/crt0.o /lib/mcc/syscall.o /lib/mcc/ulibc.o
OBJS    := $(OUT)/a.o $(OUT)/b.o $(OUT)/util.o

all: $(OUT)/prog

$(OUT)/prog: $(OBJS) $(RUNTIME) | $(OUT)
\t$(CC) -nostdlib $(RUNTIME) $(OBJS) -o $@

$(OUT)/%.o: %.c include/util.h | $(OUT)
\t$(CC) -c $(CFLAGS) $< -o $@

$(OUT)/%.o: %.S include/util.h | $(OUT)
\t$(CC) -c $(CFLAGS) $< -o $@

$(OUT):
\tmkdir -p $@

.PHONY: all
""",
    "a.c": """\
#include "ulibc.h"
#include "util.h"

int main(void) {
    printf("add %d shift %d\\n", add(2, 40), shl(3, 4));
    return 0;
}
""",
    "b.c": """\
#include "util.h"

int add(int a, int b) {
    return a + b;
}
""",
    "util.S": """\
.global shl
shl:
\tlsl w0, w0, w1
\tret
""",
    "include/util.h": """\
int add(int a, int b);
unsigned shl(unsigned value, int by);
""",
}
GNU_TAR = ["tar", "--sort=name", "--mtime=@0", "--owner=0", "--group=0", "--numeric-owner",
           "--format=ustar", "--hard-dereference"]
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HASH_LINE = re.compile(r"^([0-9a-f]{64})  (.+)$")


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
            raise AssertionError(f"Kernel panic during {cmd!r}:\n{out}")
        return out

    def run_expecting(self, cmd: str, expect: list[str], timeout: float = 30.0) -> str:
        out = self.run(cmd, timeout)
        for needle in expect:
            if needle not in out:
                raise AssertionError(f"Command {cmd!r}: expected {needle!r} in output:\n{out}")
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
                    chunk = os.read(self.master_fd, 4096)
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


def parse_free_pages(free_output: str) -> int:
    m = re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", free_output)
    if not m:
        raise AssertionError(f"Could not parse Pages(4K) from free output:\n{free_output}")
    return int(m.group(3))


def run(cmd, cwd=None):
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=300)
    return proc.returncode, proc.stdout, proc.stderr


def hash_lines(text: str, strip: str = "") -> list[str]:
    """the lines of sha256sum in what the shell said, the echo of the command
    and the prompt left out, and STRIP taken off the front of each name"""
    lines = []
    for line in text.splitlines():
        m = HASH_LINE.match(line)
        if m:
            lines.append("%s  %s" % (m.group(1), m.group(2)[len(strip):] if m.group(2).startswith(strip)
                                     else m.group(2)))
    return lines


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def debugfs_mode(disk: str, path: str) -> str:
    code, out, err = run(["debugfs", "-R", "stat /%s" % path, disk])
    if code:
        raise AssertionError("debugfs could not look at /%s:\n%s" % (path, err))
    m = re.search(r"Mode:\s+([0-7]+)", out)
    if not m:
        raise AssertionError("no mode in what debugfs said of /%s:\n%s" % (path, out))
    return m.group(1)


def main() -> int:
    if len(sys.argv) != 4:
        print(f"usage: {sys.argv[0]} <build/malix.elf> <build/rootfs/lib/mcc> <build/mcc-host>",
              file=sys.stderr)
        return 2
    kernel_elf, runtime_dir, mcc_host = (os.path.abspath(a) for a in sys.argv[1:4])
    runtime = [os.path.join(runtime_dir, n) for n in ("crt0.o", "syscall.o", "ulibc.o")]
    for path in [kernel_elf, mcc_host] + runtime:
        if not os.path.exists(path):
            print(f"error: not found: {path}", file=sys.stderr)
            return 2

    workdir = tempfile.mkdtemp(prefix="malix-test-selfhost-tools-")
    disk_img = os.path.join(workdir, "tools.img")
    sess = None
    try:
        # the host's side of the comparison: the project built by GNU make
        # and mcc-host out of the same objects, and packed by GNU tar
        host = os.path.join(workdir, "host")
        for rel, text in PROJECT.items():
            path = os.path.join(host, "proj", rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as f:
                f.write(text)
        code, out, err = run(["make", "-C", os.path.join(host, "proj"), "CC=" + mcc_host,
                              "RUNTIME=" + " ".join(runtime),
                              "CFLAGS=-Iinclude -I%s -I%s -I%s" % (
                                  os.path.join(ROOT, "user/lib"), os.path.join(ROOT, "sysroot/include"),
                                  os.path.join(ROOT, "include"))])
        if code:
            raise AssertionError("the host's build of the project failed:\n" + out + err)
        code, want_hashes, err = run(["sha256sum", "out/a.o", "out/b.o", "out/util.o", "out/prog"],
                                     cwd=os.path.join(host, "proj"))
        if code:
            raise AssertionError("sha256sum failed on the host:\n" + err)
        gnu_archive = os.path.join(workdir, "gnu.tar")
        code, _, err = run(GNU_TAR + ["-cf", gnu_archive, "-C", host, "proj"])
        if code:
            raise AssertionError("GNU tar failed on the host:\n" + err)
        code, want_listing, err = run(["tar", "-tf", gnu_archive])
        if code:
            raise AssertionError("GNU tar failed to list its archive:\n" + err)

        # the disk: the project's sources, dated at the epoch, so that what
        # Malix makes of them is newer than they are, whatever its clock
        stage = os.path.join(workdir, "stage")
        for rel, text in PROJECT.items():
            path = os.path.join(stage, "proj", rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as f:
                f.write(text)
        for dirpath, dirnames, filenames in os.walk(stage):
            for name in dirnames + filenames:
                os.utime(os.path.join(dirpath, name), (0, 0))
        os.utime(os.path.join(stage, "proj"), (0, 0))
        run(["dd", "if=/dev/zero", f"of={disk_img}", "bs=1M", "count=16", "status=none"])
        code, _, err = run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", stage, "-F", "-q", disk_img])
        if code:
            raise AssertionError("mke2fs failed:\n" + err)

        sess = QemuDiskSession(kernel_elf, disk_img)
        print("[test-selfhost-tools] Booting Malix with a project on the disk...")
        boot = sess.read_until("malix:/# ", timeout=20.0)
        assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
        assert "[ext2]" in boot, f"The disk was not mounted:\n{boot}"
        pages_before = parse_free_pages(sess.run("free"))

        out = sess.run("make -C /disk/proj", timeout=120.0)
        assert "make: Entering directory '/disk/proj'" in out, out
        assert "mkdir -p out" in out, out
        assert ("/bin/mcc -nostdlib /lib/mcc/crt0.o /lib/mcc/syscall.o /lib/mcc/ulibc.o "
                "out/a.o out/b.o out/util.o -o out/prog") in out, out
        assert "make: Leaving directory '/disk/proj'" in out, out
        assert "Error" not in out and "error:" not in out, out
        print("[pass] make -C /disk/proj builds the project with /bin/mcc")

        sess.run_expecting("/disk/proj/out/prog", ["add 42 shift 48"])
        print("[pass] the program built on Malix runs: add 42 shift 48")

        got = hash_lines(sess.run("sha256sum /disk/proj/out/a.o /disk/proj/out/b.o "
                                  "/disk/proj/out/util.o /disk/proj/out/prog"), "/disk/proj/")
        assert got == want_hashes.splitlines(), (
            "the files Malix built are not the files the host built:\n"
            + "\n".join(got) + "\n--- the host's ---\n" + want_hashes)
        print("[pass] the objects and the program are the host's bytes, by sha256sum on Malix "
              "(%d files)" % len(got))

        out = sess.run("sha256sum -o /disk/sums /disk/proj/out/a.o /disk/proj/out/b.o "
                       "/disk/proj/out/util.o /disk/proj/out/prog")
        assert not HASH_LINE.search(out), f"sha256sum -o printed to the terminal as well:\n{out}"
        filed = hash_lines(sess.run("cat /disk/sums"), "/disk/proj/")
        assert filed == want_hashes.splitlines(), (
            "the lines sha256sum -o wrote are not the ones it prints:\n" + "\n".join(filed))
        print("[pass] sha256sum -o writes the same lines to a file, and nothing to the terminal: "
              "how a kernel's checksum is put on the disk")

        out = sess.run("make -C /disk/proj")
        assert "make: Nothing to be done for 'all'." in out, out
        print("[pass] make again: nothing to be done")

        sess.run("sleep 2")
        sess.run("touch /disk/proj/a.c")
        out = sess.run("make -C /disk/proj", timeout=120.0)
        assert "/bin/mcc -c -Iinclude a.c -o out/a.o" in out, out
        assert "out/util.o -o out/prog" in out, out
        assert "b.c" not in out and "util.S" not in out, out
        out_again = sess.run("make -C /disk/proj")
        assert "make: Nothing to be done for 'all'." in out_again, out_again
        got = hash_lines(sess.run("sha256sum /disk/proj/out/prog"), "/disk/proj/")
        assert got == [want_hashes.splitlines()[-1]], got
        print("[pass] a source touched: one file compiled, the program linked, the same bytes")

        # an output that lost its bits gets them back when it is made
        # again: the compiler puts a file it writes over in the mode of
        # the output, as it makes a new one.  The bits are looked at on
        # the disk below
        sess.run("rm /disk/proj/out/prog")
        sess.run("touch /disk/proj/out/prog")
        sess.run("touch /disk/proj/b.c")
        out = sess.run("make -C /disk/proj", timeout=120.0)
        assert "/bin/mcc -c -Iinclude b.c -o out/b.o" in out, out
        assert "out/util.o -o out/prog" in out, out
        sess.run_expecting("/disk/proj/out/prog", ["add 42 shift 48"])
        print("[pass] the program made again over a file that had lost its bits runs")

        sess.run("cp /disk/proj/a.c /disk/copy.c")
        got = hash_lines(sess.run("sha256sum /disk/copy.c"))
        assert got == ["%s  /disk/copy.c" % sha256(PROJECT["a.c"].encode())], got
        sess.run("cp -r /disk/proj/include /disk/inc")
        got = hash_lines(sess.run("sha256sum /disk/inc/util.h"))
        assert got == ["%s  /disk/inc/util.h" % sha256(PROJECT["include/util.h"].encode())], got
        print("[pass] cp copies a file and a directory, the same bytes")

        sess.run("tar -c -f /disk/proj.tar -C /disk proj")
        got = hash_lines(sess.run("sha256sum /disk/proj.tar"))
        assert got == ["%s  /disk/proj.tar" % sha256(open(gnu_archive, "rb").read())], (
            "the archive Malix's tar wrote is not GNU tar's:\n" + "\n".join(got))
        got = [line for line in sess.run("tar -t -f /disk/proj.tar").splitlines()
               if line.startswith("proj")]
        assert got == want_listing.splitlines(), (
            "Malix's tar lists the archive differently:\n" + "\n".join(got) + "\n--- GNU tar ---\n"
            + want_listing)
        print("[pass] tar packs what was built into GNU tar's archive (%d bytes), and lists it as GNU tar"
              % os.path.getsize(gnu_archive))

        pages_after = parse_free_pages(sess.run("free"))
        assert pages_before == pages_after, (
            f"Page leak: before={pages_before}, after={pages_after}")
        print(f"[pass] no page leaked (before={pages_before}, after={pages_after})")

        sess.send("poweroff")
        rc = sess.wait_exit(timeout=10.0)
        assert rc == 0, f"Expected QEMU exit code 0, got {rc}"
        full = "".join(sess.transcript)
        assert "[KERNEL PANIC]" not in full, f"Kernel panic:\n{full}"
        assert "Powering off Malix..." in full
        print("[pass] clean PSCI poweroff")

        # what is on the disk now
        assert debugfs_mode(disk_img, "copy.c") == "0644", "the copy is not 0644"
        assert debugfs_mode(disk_img, "proj/out/prog") == "0755", \
            "the program is not 0755: one written over a file of other bits keeps them"
        assert debugfs_mode(disk_img, "proj/out/a.o") == "0644", "the object is not 0644"
        dumped = os.path.join(workdir, "dumped.tar")
        code, _, err = run(["debugfs", "-R", 'dump /proj.tar "%s"' % dumped, disk_img])
        assert code == 0, "debugfs could not dump the archive:\n" + err
        assert open(dumped, "rb").read() == open(gnu_archive, "rb").read(), (
            "the archive on the disk is not GNU tar's, to the byte")
        print("[pass] on the disk: the modes of what was made, a program written over a file "
              "of other bits 0755, and the archive is GNU tar's to the byte")

        print("\nMalix's build tools build on Malix: all tests passed!")
        return 0
    finally:
        if sess:
            sess.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
