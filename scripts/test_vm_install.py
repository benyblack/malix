#!/usr/bin/env python3
"""Malix installs itself, and the window boots from its disk. Natively on Apple Silicon.

The default image of the Apple Silicon board is booted on the native VM with
an empty disk, and

    make -C /src BOARD_FLAGS=-DBOARD_APPLEVZ=1 KERNEL_BASE=0x70000000 install

puts the image it built on the disk, /disk/malix.img with its sha256 beside
it.  Then `reboot`.  The kernel asks the window to start the machine again,
the window reads the kernel from the disk, and what comes back, in the same
window, is the image Malix built: the window says the sha256 of what it
booted, and it is the host's build of the tree.  On it, make builds the same
bytes again and installs them, and the machine comes back from the disk a
second time.

Then what keeps a machine off a kernel that is not whole: the window will
not boot an image that does not agree with its sha256, nor one that has no
sha256.  Started on such a disk with --kernel as well, it falls back on that
at a reboot and says why; with no --kernel it refuses to start.  In the end
the disk alone, with no --kernel, boots the machine.

Requires macOS on Apple Silicon, and Docker for mke2fs.

Runs on the host:  make test-vm-install
  or directly:  python3 scripts/test_vm_install.py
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
INSTALL = BUILD + " install"
HASH_LINE = re.compile(r"^([0-9a-f]{64})  (.+)$")
BOOT_LINE = re.compile(r"malix-vm: boot (\d+): kernel (.+), sha256 ([0-9a-f]{64}), (\d+) bytes")
BUILD_TIMEOUT = 3600


class VmSession:
    """the window: the launcher on a pseudo-terminal, with a kernel from this
    computer when KERNEL_IMG is given, and the disk"""

    def __init__(self, launcher: str, kernel_img, disk_img: str, cpus: int = 2,
                 mem_mib: int = 128, extra: list[str] = []) -> None:
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [launcher, "--cpus", str(cpus), "--mem", str(mem_mib), "--disk", disk_img] + extra
        if kernel_img:
            cmd[1:1] = ["--kernel", kernel_img]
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

    def start(self) -> dict:
        """the machine coming up: what the window says it booted"""
        out = self.read_until("malix:/# ", timeout=20.0)
        assert "[KERNEL PANIC]" not in out, f"Kernel panic during boot:\n{out[-3000:]}"
        assert "[ext2] mounted /disk" in out, f"The disk was not mounted:\n{out[-3000:]}"
        return boot_said(out)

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

    def install(self) -> None:
        """make install: the image on the disk, its sha256 beside it"""
        out = self.run(INSTALL, timeout=BUILD_TIMEOUT)
        for needle in ("make: Entering directory '/src'", "cp out/malix.img /disk/malix.img",
                       "sha256sum -o /disk/malix.img.sha256 out/malix.img",
                       "make: Leaving directory '/src'"):
            assert needle in out, f"{needle!r} is missing from what make said:\n{out[-4000:]}"
        assert "make: ***" not in out, f"make install failed:\n{out[-4000:]}"

    def hashes(self) -> list[str]:
        said = self.run("sha256sum " + " ".join("/src/out/" + n for n in NAMES))
        lines = []
        for line in said.splitlines():
            m = HASH_LINE.match(line)
            if m:
                lines.append("%s  %s" % (m.group(1), m.group(2).replace("/src/out/", "")))
        return lines

    def reboot(self, boot: int) -> dict:
        """`reboot`, then the machine that comes back in the same window: what
        the window says it booted the BOOT-th time"""
        self.send("reboot")
        out = self.read_until(f"malix-vm: boot {boot}: ", timeout=30.0)
        assert "[reboot] malix-vm: start the machine again" in out, \
            f"The kernel did not ask the window to start the machine again:\n{out[-3000:]}"
        out += self.read_until("malix:/# ", timeout=20.0)
        assert "[KERNEL PANIC]" not in out, f"Kernel panic in the machine that came back:\n{out[-3000:]}"
        said = boot_said(out)
        assert said["boot"] == boot, f"The window counted the boot differently:\n{out[-3000:]}"
        return said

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
        said = "".join(self.transcript)
        assert "[KERNEL PANIC]" not in said, "Kernel panic"
        assert "Powering off Malix..." in said, "The window left before the guest's last words came through"

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        os.close(self.master_fd)


def boot_said(text: str) -> dict:
    """the window's line of a boot, as the four things it says"""
    m = BOOT_LINE.search(text)
    assert m, f"The window did not say what it booted:\n{text[-3000:]}"
    return {"boot": int(m.group(1)), "kernel": m.group(2), "sha256": m.group(3),
            "bytes": int(m.group(4))}


def in_docker(args: list[str], workdir: str) -> None:
    """an ext2 tool of the build container, on the files of WORKDIR"""
    res = subprocess.run(["docker", "run", "--rm", "-v", f"{workdir}:/work", DOCKER_IMAGE] + args,
                         capture_output=True, text=True)
    assert res.returncode == 0, "%s failed:\n%s%s" % (args[0], res.stdout, res.stderr)


def digest(path: str) -> str:
    return hashlib.sha256(open(path, "rb").read()).hexdigest()


def new_disk(path: str, stage: str = None) -> None:
    """an empty ext2 disk at PATH, made from the directory STAGE when given"""
    with open(path, "wb") as f:
        f.truncate(64 * 1024 * 1024)
    args = ["mke2fs", "-t", "ext2", "-b", "4096", "-F", "-q"]
    if stage:
        args += ["-d", "/work/" + os.path.relpath(stage, os.path.dirname(path))]
    in_docker(args + ["/work/" + os.path.basename(path)], os.path.dirname(path))


def refused(launcher: str, disk: str) -> str:
    """what the window says, started on DISK with no --kernel: it must not start"""
    res = subprocess.run([launcher, "--disk", disk], capture_output=True, text=True, timeout=30)
    assert res.returncode == 2, (
        f"Started with no kernel on the disk, malix-vm exited with {res.returncode}, not 2:\n{res.stderr}")
    assert "malix-vm: boot 1:" not in res.stderr, f"It booted a machine from a disk with no whole kernel:\n{res.stderr}"
    return res.stderr


def main() -> int:
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        print("error: test_vm_install.py requires macOS on Apple Silicon (arm64)", file=sys.stderr)
        return 2
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    launcher = sys.argv[1] if len(sys.argv) > 1 else os.path.join(repo_root, "build", "malix-vm")
    image = os.path.join(repo_root, "build-applevz", "malix.img")
    host_out = os.path.join(repo_root, "build-selfhost-applevz", "src", "out")
    for path in [launcher, image] + [os.path.join(host_out, n) for n in NAMES]:
        if not os.path.exists(path):
            print(f"error: not found: {path} (make BOARD=applevz build vm-build)",
                  file=sys.stderr)
            return 2
    # what the host's tools make of the same tree
    want = ["%s  %s" % (digest(os.path.join(host_out, n)), n) for n in NAMES]
    want_image = digest(os.path.join(host_out, "malix.img"))
    want_bytes = os.path.getsize(os.path.join(host_out, "malix.img"))

    workdir = tempfile.mkdtemp(prefix="malix_vm_install_")
    disk = os.path.join(workdir, "disk.img")
    empty = os.path.join(workdir, "empty.img")
    torn = os.path.join(workdir, "torn.img")
    sess = None
    try:
        new_disk(disk)
        new_disk(empty)
        # a disk as an install leaves it that was cut short after the image:
        # the image whole, the sum beside it that of another kernel.  (It was
        # the self-hosted image's sum beside the default image, when that was
        # gcc's; the two are one file now, and a sum that agreed would boot.)
        stage = os.path.join(workdir, "stage")
        os.makedirs(stage)
        shutil.copyfile(image, os.path.join(stage, "malix.img"))
        with open(os.path.join(stage, "malix.img.sha256"), "w") as f:
            f.write("%s  malix.img\n" % digest(os.path.join(host_out, "malix.elf")))
        new_disk(torn, stage)

        # --- what the window says when there is no kernel to boot, before any
        # machine is started
        said = refused(launcher, empty)
        assert "the disk holds no kernel to boot" in said and "there is no /malix.img.sha256 on it" in said, said
        print("[pass] a disk with no kernel installed is refused before any machine starts, and the reason is said")
        said = refused(launcher, torn)
        assert "the disk holds no kernel to boot" in said, said
        assert "does not agree with /malix.img.sha256" in said, said
        print("[pass] a disk whose image does not agree with its sha256, as after an install cut "
              "short, is refused the same way")

        # --- boot 1: this computer's kernel, an empty disk
        print("[test-vm-install] Boot 1: the kernel this computer built, with an empty disk...")
        sess = VmSession(launcher, image, disk)
        said = sess.start()
        assert said == {"boot": 1, "kernel": image, "sha256": digest(image),
                        "bytes": os.path.getsize(image)}, said
        print("[pass] boot 1 is the kernel given with --kernel, and the window says its sha256")
        assert "reboot=host" in sess.run("cat /proc/cmdline"), "the window's command line has no reboot=host"
        print("[pass] the window's command line lets the kernel ask for the machine to be started "
              "again: reboot=host")
        print(f"[pass] {sess.build()}: make -C /src built the kernel, the library and every "
              "program with /bin/mcc", flush=True)
        sess.install()
        print("[pass] make -C /src install: the image Malix built is copied to /disk/malix.img, "
              "and its sha256 written beside it")
        assert ("%s  out/malix.img" % want_image) in sess.run("cat /disk/malix.img.sha256")
        got = [line for line in sess.run("sha256sum /disk/malix.img").splitlines()
               if HASH_LINE.match(line)]
        assert got == ["%s  /disk/malix.img" % want_image], got
        print("[pass] the image on the disk is what the host's tools build of the tree, to the "
              "byte, by sha256sum on Malix "
              f"({want_bytes} bytes)")

        # --- the reboot
        print("[test-vm-install] reboot: the machine is started again, from the disk...")
        said = sess.reboot(2)
        assert said == {"boot": 2, "kernel": "/malix.img from the disk %s" % disk,
                        "sha256": want_image, "bytes": want_bytes}, said
        print("[pass] reboot: the kernel asked, the window stopped the machine and started another "
              "from the disk, and says the sha256 of what it booted: the host's build of the tree")
        uptime = sess.run("uptime")
        seconds = re.search(r"(\d+)", uptime.replace("uptime", ""))
        assert seconds and int(seconds.group(1)) < 120, f"the machine that came back is not a new one:\n{uptime}"
        out = sess.run("ls /bin")
        for tool in ("mcc", "make", "tar", "cp", "sha256sum"):
            assert tool in out, f"{tool} is not in /bin of the image Malix built:\n{out}"
        print("[pass] the machine that came back is a new one, Malix's own build: its kernel, "
              "its programs and its tools")
        print(f"[pass] {sess.build()}: on it, make -C /src built all of Malix again", flush=True)
        again = sess.hashes()
        assert again == want, ("the image Malix built did not build itself:\n" + "\n".join(again)
                               + "\n--- built the first time ---\n" + "\n".join(want))
        print("[pass] the fixed point: the bytes are the same again, malix.img, malix.elf, "
              "initrd.tar and malix.map")
        sess.install()
        said = sess.reboot(3)
        assert said == {"boot": 3, "kernel": "/malix.img from the disk %s" % disk,
                        "sha256": want_image, "bytes": want_bytes}, said
        print("[pass] installed again from the image it built, the machine comes back from the "
              "disk a second time")
        sess.poweroff()
        sess.close()
        sess = None
        print("[pass] a poweroff ends the window")

        # --- a disk with no whole kernel: a reboot falls back on --kernel
        for name, why in ((torn, "does not agree with /malix.img.sha256"),
                          (empty, "there is no /malix.img.sha256 on it")):
            print(f"[test-vm-install] --kernel with the disk {os.path.basename(name)}, then reboot...")
            sess = VmSession(launcher, image, name)
            assert sess.start()["boot"] == 1
            said = sess.reboot(2)
            assert said == {"boot": 2, "kernel": image, "sha256": digest(image),
                            "bytes": os.path.getsize(image)}, said
            out = "".join(sess.transcript)
            assert "malix-vm: the disk holds no kernel to boot" in out, out[-3000:]
            assert why in out, f"{why!r} is not said:\n{out[-3000:]}"
            sess.poweroff()
            sess.close()
            sess = None
            print(f"[pass] a reboot on a disk that holds no whole kernel ({why}) starts the "
                  "machine on the --kernel file again, and says why")

        # --- --kernel on a disk that holds a kernel: the launch takes --kernel,
        # and the reboot reads the disk
        print(f"[test-vm-install] --kernel with the disk {os.path.basename(disk)}, which holds a kernel...")
        sess = VmSession(launcher, image, disk)
        said = sess.start()
        assert said == {"boot": 1, "kernel": image, "sha256": digest(image),
                        "bytes": os.path.getsize(image)}, said
        said = sess.reboot(2)
        assert said == {"boot": 2, "kernel": "/malix.img from the disk %s" % disk,
                        "sha256": want_image, "bytes": want_bytes}, said
        sess.poweroff()
        sess.close()
        sess = None
        print("[pass] given --kernel, the launch boots it and not the disk's kernel; a reboot "
              "then reads the disk, and boots the kernel Malix installed")

        # --- the disk alone
        print("[test-vm-install] No --kernel at all: the disk, and nothing else...")
        sess = VmSession(launcher, None, disk)
        said = sess.start()
        assert said == {"boot": 1, "kernel": "/malix.img from the disk %s" % disk,
                        "sha256": want_image, "bytes": want_bytes}, said
        print("[pass] with no --kernel, the window boots the kernel installed on the disk: the "
              "machine lives on its disk")
        sess.poweroff()
        sess.close()
        sess = None

        # --- a disk made here, before any machine ran: make vm-disk's script
        # puts this computer's kernel on it the same way
        made = os.path.join(workdir, "made.img")
        repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        res = subprocess.run(["docker", "run", "--rm", "-v", f"{workdir}:/work", "-v", f"{repo}:/malix:ro",
                              DOCKER_IMAGE, "python3", "/malix/scripts/make_disk.py",
                              "/work/made.img", "/malix/build-applevz/malix.img", "64"],
                             capture_output=True, text=True)
        assert res.returncode == 0, "make_disk.py failed:\n" + res.stdout + res.stderr
        print("[test-vm-install] A disk made here with make vm-disk's script: no --kernel...")
        sess = VmSession(launcher, None, made)
        said = sess.start()
        assert said == {"boot": 1, "kernel": "/malix.img from the disk %s" % made,
                        "sha256": digest(image), "bytes": os.path.getsize(image)}, said
        sess.poweroff()
        sess.close()
        sess = None
        print("[pass] a disk made here (make vm-disk) boots by itself: the kernel of this "
              "computer's build, installed as on Malix")

        # --- the same with a window to show the machine in: a restart puts the
        # next machine in the same view.  --inject makes the window and keeps
        # it off the screen; its script types nothing.
        script = os.path.join(workdir, "nothing.inject")
        with open(script, "w") as f:
            f.write("# a window is made for the machine, and nothing is typed\n")
        print("[test-vm-install] A window for the machine, kept off the screen, and a reboot...")
        sess = VmSession(launcher, None, disk, extra=["--inject", script])
        said = sess.start()
        assert said["boot"] == 1 and said["sha256"] == want_image and said["kernel"].endswith(disk), said
        said = sess.reboot(2)
        assert said["boot"] == 2 and said["sha256"] == want_image and said["kernel"].endswith(disk), said
        sess.poweroff()
        sess.close()
        sess = None
        print("[pass] with a window, a reboot puts the machine that came back in the same view: "
              "make vm-disk-gui's window survives an install")

        print("\nMalix installs itself and boots from its disk: all tests passed!")
        return 0
    finally:
        if sess:
            sess.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
