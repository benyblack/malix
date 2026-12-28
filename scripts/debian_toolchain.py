#!/usr/bin/env python3
"""Debian's build toolchain, put on a disk for Malix.

Shared by test_toolchain.py, test_gcc_build.py and test_software.py, which
run in the build container, where the toolchain is Debian's own.  On the disk
the files keep the paths Debian gives them, under /disk: gcc finds its parts
through -B, and the C library's headers and start files through --sysroot.
In front of Debian's gcc sits /disk/bin/gcc, two lines of shell that give it
those, first in the path the kernel gives a Linux program, so that a build
finds a gcc that works by name.  A symlink is copied as the file it points
to, Malix's ext2 having none.  Nothing of Malix's is changed for any of it:
the kernel's Linux ABI runs the lot.
"""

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

DISK = "/disk"
BINUTILS = ["as", "ld", "objcopy", "readelf", "strip", "nm", "ar", "ranlib"]
GCC_LIBS = ["crtbegin.o", "crtend.o", "crtbeginS.o", "crtendS.o", "crtfastmath.o", "libgcc.a",
            "libgcc_s.so", "libssp_nonshared.a", "liblto_plugin.so", "include"]
LIBC_DEV = ["crt1.o", "crti.o", "crtn.o", "Scrt1.o", "gcrt1.o", "libc.so", "libm.so",
            "libc_nonshared.a", "libgcc_s.so.1"]
# what libm.so names beside libm.so.6, as the link script says; where it is,
# a -lm without it fails to find a file
LIBMVEC = "libmvec.so.1"
HASH_LINE = re.compile(r"^([0-9a-f]{64})  (.+)$")


def compiler():
    """where the compiler keeps its parts, as it says itself.  None where the
    build container has no toolchain of this machine's own, which is a cross
    one on a machine of another kind; and an image that has gcc without the
    C library's development files is older than these tests and is told so"""
    if shutil.which("gcc") is None:
        return None

    def ask(*args):
        return subprocess.run(["gcc", *args], capture_output=True, text=True).stdout.strip()

    gcc_dir = os.path.dirname(ask("-print-libgcc-file-name"))
    libexec = os.path.dirname(ask("-print-prog-name=cc1"))
    libdir = os.path.dirname(os.path.realpath(ask("-print-file-name=crt1.o")))
    if not (os.path.isdir(libexec) and os.path.exists(os.path.join(libdir, "libc.so"))
            and os.path.exists(os.path.join(gcc_dir, "include"))):
        raise AssertionError(
            "the build image has gcc but not what it needs for a program of the C library "
            "(libc6-dev): it is older than this test.  make docker-image builds it again")
    return gcc_dir, libexec, libdir


def cc_sysroot(parts) -> str:
    """gcc as compiles a program of the C library on Malix"""
    gcc_dir, libexec, _ = parts
    return "gcc --sysroot=%s -B%s%s -B%s%s -B%s/usr/bin/" % (
        DISK, DISK, gcc_dir, DISK, libexec, DISK)


def cc_freestanding(parts) -> str:
    """gcc as builds what needs nothing of the C library, as Malix's own
    build does: its headers are its own, and the compiler's are found by -B"""
    gcc_dir, libexec, _ = parts
    return "gcc -B%s%s -B%s%s -B%s/usr/bin/" % (DISK, gcc_dir, DISK, libexec, DISK)


def gcc_wrapper(parts) -> str:
    """a script that is gcc for a package's build on Malix: Debian's own,
    told as cc_sysroot tells it where its parts and the C library are.  It
    is first in the path the kernel gives a Linux program, so a Makefile
    that says CC=gcc, and a configure that looks for gcc, build as they are"""
    cc = cc_sysroot(parts).replace("gcc ", DISK + "/usr/bin/gcc ", 1)
    return '#!/disk/bin/sh\nexec %s "$@"\n' % cc


def toolchain_files(parts):
    """(path here, path on the disk) for the toolchain and every shared
    library any of it needs"""
    gcc_dir, libexec, libdir = parts
    files = []
    for tool in BINUTILS + ["make", "gcc", "tar"]:
        files.append(("/usr/bin/" + tool, "usr/bin/" + tool))
    # GNU tar unpacks a compressed tarball through these, by name
    for tool in ("gzip", "bzip2"):
        files.append((shutil.which(tool), "usr/bin/" + tool))
    for package in ("coreutils", "findutils", "grep", "sed", "mawk", "diffutils"):
        listing = subprocess.run(["dpkg", "-L", package], capture_output=True, text=True,
                                 check=True).stdout
        files += [(path, path.lstrip("/")) for path in listing.splitlines()
                  if path.startswith("/usr/bin/")]
    # awk is mawk's name in Debian: the link is copied as the program
    files.append(("/usr/bin/awk", "usr/bin/awk"))
    for shell in ("bash", "dash", "busybox"):
        files.append(("/bin/" + shell, "bin/" + shell))
    files.append(("/bin/dash", "bin/sh"))
    for path in [gcc_dir + "/" + n for n in GCC_LIBS] + ["/usr/include"]:
        files.append((path, path.lstrip("/")))
    for name in ("cc1", "collect2", "liblto_plugin.so"):
        files.append((libexec + "/" + name, (libexec + "/" + name).lstrip("/")))
    for name in LIBC_DEV:
        files.append((libdir + "/" + name, (libdir + "/" + name).lstrip("/")))
    # what a package's link asks for by name: -lm, -ldl, -lpthread, -lrt and
    # the rest are archives or link scripts beside the C library, empty
    # archives most of them since the C library took their work over, and a
    # link fails without them.  libc.a is left out, as are the archives
    # Debian keeps under a versioned name: a program linked -static is not
    # among these builds
    for name in sorted(os.listdir(libdir)):
        if re.fullmatch(r"lib[a-z0-9_+]+\.(a|so)", name) and name != "libc.a":
            files.append((libdir + "/" + name, (libdir + "/" + name).lstrip("/")))
    # libm.so's link script names libm.so.6 and libmvec.so.1 by where the
    # loader has them, and ld looks for them there inside the sysroot; the
    # first comes with the programs, the second with nothing these need
    if os.path.exists("/lib/aarch64-linux-gnu/" + LIBMVEC):
        files.append(("/lib/aarch64-linux-gnu/" + LIBMVEC, "lib/aarch64-linux-gnu/" + LIBMVEC))
    # the link script of the C library names the loader by its path, and ld
    # looks for it inside the sysroot; at run time it is the initrd's
    files.append(("/lib/ld-linux-aarch64.so.1", "lib/ld-linux-aarch64.so.1"))

    # what the programs need, and what that needs
    seen, queue = set(), []
    for src, _ in files:
        real = os.path.realpath(src)
        if os.path.isfile(real):
            with open(real, "rb") as f:
                if f.read(4) == b"\x7fELF":
                    queue.append(real)
    while queue:
        out = subprocess.run(["ldd", queue.pop()], capture_output=True, text=True).stdout
        for lib in re.findall(r"=>\s+(/\S+)", out):
            if lib not in seen:
                seen.add(lib)
                files.append((lib, lib.lstrip("/")))
                queue.append(lib)
    return files


# Debian's git: the program, and the directory of what it execs beside it,
# which it finds from where the program itself is
GIT = "/usr/bin/git"
GIT_CORE = "/usr/lib/git-core"
GIT_TEMPLATES = "/usr/share/git-core/templates"


def ldd_closure(paths):
    """(path here, path on the disk) for every shared library the ELF files at
    PATHS need, as ldd tells it: the closure, each once"""
    seen, files = set(), []
    queue = []
    for path in paths:
        real = os.path.realpath(path)
        if os.path.isfile(real):
            with open(real, "rb") as f:
                if f.read(4) == b"\x7fELF":
                    queue.append(real)
    while queue:
        out = subprocess.run(["ldd", queue.pop()], capture_output=True, text=True).stdout
        for lib in re.findall(r"=>\s+(/\S+)", out):
            if lib not in seen:
                seen.add(lib)
                files.append((lib, lib.lstrip("/")))
                queue.append(lib)
    return files


def git_files():
    """(path here, path on the disk) for Debian's git and every shared library
    it needs: the program, the files of /usr/lib/git-core, its templates, and
    the loader.  The names in git-core are hard links to a few files, most of
    them to git itself: scripts/test_git.py makes one copy of each and links
    the rest in its staging directory, and mke2fs makes them links on the disk."""
    files = [(GIT, "usr/bin/git"),
             (GIT_TEMPLATES, GIT_TEMPLATES.lstrip("/")),
             ("/lib/ld-linux-aarch64.so.1", "lib/ld-linux-aarch64.so.1")]
    for name in sorted(os.listdir(GIT_CORE)):
        path = os.path.join(GIT_CORE, name)
        if os.path.isfile(path):
            files.append((path, GIT_CORE.lstrip("/") + "/" + name))
    return files + ldd_closure(src for src, _ in files)


# Debian's sqlite3: the program, with the libraries it needs
SQLITE = "/usr/bin/sqlite3"


def sqlite_files():
    """(path here, path on the disk) for Debian's sqlite3, the loader and every
    shared library it needs, for scripts/test_sqlite.py"""
    files = [(SQLITE, "usr/bin/sqlite3"),
             ("/lib/ld-linux-aarch64.so.1", "lib/ld-linux-aarch64.so.1")]
    return files + ldd_closure([SQLITE])


# Debian's vim, at the name Debian's alternatives give it; its runtime, which
# it reads for the syntax, the help and all the rest; the entries of the
# terminal it is told of by TERM; and beside them Debian's dash, which a
# command run from vim asks for, and coreutils' env, which sets the terminal
# and the shell for it on the shell's line, Malix's own shell having no
# variables
VIM = "/usr/bin/vim.basic"
VIM_RUNTIME = "/usr/share/vim"
DASH = "/usr/bin/dash"
ENV = "/usr/bin/env"


def tree_files(root, rel):
    """(path here, path on the disk) for every file under ROOT, under REL"""
    files = []
    for d, dirs, names in os.walk(root):
        dirs.sort()
        for name in sorted(names):
            path = os.path.join(d, name)
            files.append((path, os.path.join(rel, os.path.relpath(path, root))))
    return files


def vim_files():
    """(path here, path on the disk) for Debian's vim, its runtime, the
    entries of the terminal, dash and env, the loader and every shared library
    they need, for scripts/test_vim.py"""
    files = [(VIM, "usr/bin/vim.basic"), (DASH, "usr/bin/dash"), (ENV, "usr/bin/env"),
             ("/lib/ld-linux-aarch64.so.1", "lib/ld-linux-aarch64.so.1")]
    files += tree_files(VIM_RUNTIME, VIM_RUNTIME.lstrip("/"))
    for term in ("v/vt100", "x/xterm"):
        path = "/usr/share/terminfo/" + term
        assert os.path.isfile(path), f"{path} is not there: the package ncurses-base gives it"
        files.append((path, path.lstrip("/")))
    return files + ldd_closure([VIM, DASH, ENV])


def make_disk(disk_img: str, parts, tree=None, texts=None, size_mib: int = 512):
    """an ext2 image with the toolchain on it, and /disk/bin/gcc in front of
    it.  TREE is a list of (path here, path on the disk), the files of a
    source a build on Malix reads, every file dated at the epoch: Malix's
    clock is its kernel's build time, and a file of the host's is from after
    it.  A file keeps its permission bits.  TEXTS maps a path on the disk to
    what it holds, or to that and the bits it gets"""
    with tempfile.TemporaryDirectory() as stage:
        for src, rel in toolchain_files(parts):
            real = os.path.realpath(src)
            dst = os.path.join(stage, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            if os.path.isdir(real):
                shutil.copytree(real, dst)
            else:
                shutil.copyfile(real, dst)
                shutil.copymode(real, dst)
        if tree:
            for src, rel in tree:
                dst = os.path.join(stage, rel)
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                shutil.copyfile(src, dst)
                shutil.copymode(src, dst)
                os.utime(dst, (0, 0))
        scripts = {"bin/gcc": (gcc_wrapper(parts), 0o755)}
        for rel, value in (texts or {}).items():
            scripts[rel] = value if isinstance(value, tuple) else (value, 0o644)
        for rel, (text, mode) in scripts.items():
            dst = os.path.join(stage, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            with open(dst, "w") as f:
                f.write(text)
            os.chmod(dst, mode)
            os.utime(dst, (0, 0))
        subprocess.run(["dd", "if=/dev/zero", "of=" + disk_img, "bs=1M", "count=%d" % size_mib,
                        "status=none"], check=True)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", stage, "-O", "^dir_index",
                        "-F", "-q", disk_img], check=True)


def hash_lines(text: str, strip: str = "") -> list:
    """the lines of sha256sum in what the shell said, the echo of the command
    and the prompt left out, and STRIP taken off the front of each name"""
    lines = []
    for line in text.splitlines():
        m = HASH_LINE.match(line.strip())
        if m:
            name = m.group(2)
            lines.append("%s  %s" % (m.group(1), name[len(strip):] if name.startswith(strip) else name))
    return lines


DISK_LINE = re.compile(r"Disk:\s+(\d+) reads\s+(\d+) writes")


def disk_counts(free_output: str) -> tuple:
    """What `free` says of the disks: the requests sent to them since the boot.
    One around a command and one after it say what the command made."""
    m = DISK_LINE.search(free_output)
    if not m:
        raise AssertionError(f"Could not parse Disk: from free output:\n{free_output}")
    return int(m.group(1)), int(m.group(2))


def run(cmd, cwd=None):
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=600)
    return proc.returncode, proc.stdout, proc.stderr


class QemuDiskSession:
    def __init__(self, kernel_elf: str, disk_img: str, mem_mb: int = 512,
                 cmdline: str = "", ncpus: int = 0) -> None:
        if ncpus <= 0:
            ncpus = qemu_hang.default_cpus()
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = self.qemu_command(disk_img, mem_mb, ncpus, cmdline)
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
        )
        os.close(slave_fd)
        self.transcript: list[str] = []

    def qemu_command(self, disk_img: str, mem_mb: int, ncpus: int, cmdline: str) -> list:
        """QEMU's command line: the machine with the kernel KERNEL_ELF and the disk"""
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", "%dM" % mem_mb,
            "-smp", str(ncpus),
            "-nic", "none",
            "-nographic",
            "-monitor", "none",
            *qemu_hang.gdb_args(self.gdb_port),
            "-kernel", self.kernel_elf,
            "-drive", f"file={disk_img},if=none,format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
        ]
        if cmdline:
            cmd += ["-append", cmdline]
        return cmd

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
        return self.read_until("malix:/# ", timeout=timeout)

    def poweroff(self) -> None:
        self.send("poweroff")
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            rc = self.proc.poll()
            if rc is not None:
                assert rc == 0, f"Expected QEMU exit code 0, got {rc}"
                return
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 65536)
                    if chunk:
                        self.transcript.append(chunk.decode("utf-8", errors="replace"))
                except OSError:
                    pass
        raise RuntimeError(qemu_hang.format_timeout(
            "QEMU did not exit after poweroff",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        os.close(self.master_fd)

    def said(self) -> str:
        return "".join(self.transcript)

    def check_kernel_log(self, step: str) -> None:
        full = self.said()
        assert "[KERNEL PANIC]" not in full, f"Kernel panic by {step}:\n{full[-3000:]}"
        assert "unhandled syscall" not in full, (
            "the kernel was asked for a syscall it does not answer, by %s:\n%s" % (
                step, "\n".join(l for l in full.splitlines() if "unhandled syscall" in l)[-2000:]))


# Debian's U-Boot for QEMU's virt machine, as the package u-boot-qemu keeps it:
# the firmware that starts a system disk by itself (scripts/test_boot_disk.py)
UBOOT = "/usr/lib/u-boot/qemu_arm64/u-boot.bin"


class QemuFirmwareSession(QemuDiskSession):
    """The machine as a firmware starts it: no kernel on the command line, and
    Debian's U-Boot in the place of the BIOS, which looks at the disk for
    something to start.  What comes up is what the disk says."""

    def __init__(self, disk_img: str, mem_mb: int = 256, ncpus: int = 0) -> None:
        if not os.path.exists(UBOOT):
            raise FileNotFoundError(f"{UBOOT} is not there: the package u-boot-qemu gives it")
        super().__init__(UBOOT, disk_img, mem_mb=mem_mb, ncpus=ncpus)

    def qemu_command(self, disk_img: str, mem_mb: int, ncpus: int, cmdline: str) -> list:
        cmd = super().qemu_command(disk_img, mem_mb, ncpus, "")
        at = cmd.index("-kernel")
        del cmd[at:at + 2]
        return cmd + ["-bios", self.kernel_elf]
