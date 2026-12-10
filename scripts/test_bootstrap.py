#!/usr/bin/env python3
"""Self-hosting bootstrap test for Malix.

Boots Malix with everything embedded in the initrd (the tree selfhost/Makefile
builds in /src, the runtime objects in /lib/mcc built by mcc as the image is
built, the build tools in /bin) and a small ext2 disk used to carry artifacts
back to the host, then:

  1. /bin/mcc compiles a userland program to an object and an executable
  2. the self-host chain: /bin/mcc compiles /src/bin/mcc.c -> /disk/mcc2,
     /disk/mcc2 compiles /src/bin/mcc.c -> /disk/mcc3, and mcc2 == mcc3
  3. mcc2 is a working compiler: its object and executable for cat.c are
     byte-identical to /bin/mcc's
  4. every userland program is compiled by mcc on Malix.  Those with
     comparable output run with the same arguments as the /bin/<prog> of the
     image, which the host built from the same source; stdout and whether
     the exit status was 0 (plus the result of a follow-up /bin/ls for the
     file-system programs) are captured on the disk, and the host compares
     the captures after poweroff.
  5. no pages leaked by the workload, clean poweroff (exit 0)
  6. host side: readelf structure of an mcc-built executable, and the
     cross-check that the native build (mcc-host) produces byte-identical
     objects and executables to the guest /bin/mcc for cat.c and for the
     compiler itself.

stderr is not compared: the Malix shell cannot redirect it.

Usage: test_bootstrap.py <build/malix.elf> <build/mcc-host> <staged tree's include>
"""

import os
import glob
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

BOOT_TIMEOUT = 60
SELFHOST_TIMEOUT = 3600  # ten seconds each under emulation; the rest is room for a slow host
CMD_TIMEOUT = 300

# (program, args, comparison, setup, observe): the setup command runs before
# the program in both variants; the observe command's output is appended to
# the capture.  "digits" compares with every number blanked; "ps" blanks the
# process state as well.
RUNS = [
    ("echo", ["hello", "mcc", "world"], "exact", None, None),
    ("uname", [], "exact", None, None),
    ("uname", ["-a"], "exact", None, None),
    ("ls", ["/bin"], "exact", None, None),
    ("ls", ["/src"], "exact", None, None),
    ("cat", ["/etc/motd"], "exact", None, None),
    ("cat", ["/etc/hostname"], "exact", None, None),
    ("sleep", ["0"], "exact", None, None),
    ("kill", [], "exact", None, None),
    ("cmp", [], "exact", None, None),
    ("touch", ["/tmp/marker"], "exact", "/bin/rm /tmp/marker",
     "/bin/ls /tmp/marker"),
    ("mkdir", ["/tmp/dir"], "exact", "/bin/rm /tmp/dir", "/bin/ls /tmp/dir"),
    ("rm", ["/tmp/dir"], "exact", "/bin/mkdir /tmp/dir", "/bin/ls /tmp"),
    ("free", [], "digits", None, None),
    ("ps", [], "ps", None, None),
    ("t1test", [], "exact", None, None),
    # the shell is interactive only: it reads a few commands from a file
    ("sh", ["<", "/tmp/s.txt"], "exact",
     "/bin/echo shell-ok > /tmp/s.txt ; /bin/echo cat /etc/hostname >> /tmp/s.txt",
     None),
    # the desktop programs stop at their first step here: no display, no
    # desktop to connect to
    ("desktop", [], "exact", None, None),
    ("gterm", [], "exact", None, None),
    ("gfile", [], "exact", None, None),
    ("gmon", [], "exact", None, None),
]
RUN_PROGS = set(r[0] for r in RUNS)
# every other userland program is compiled and linked, never run (the
# compiler itself is covered by the bootstrap chain)
COMPILE_ONLY = sorted(p for p in
                      (os.path.basename(f)[:-2] for f in glob.glob("user/bin/*.c"))
                      if p not in RUN_PROGS and p != "mcc")
# programs built from more than their own file: the desktop clients add the
# client library, the desktop the font as well
GUI_SOURCES = {
    "desktop": ["/src/lib/gui.c", "/src/lib/font8x16.c"],
    "gterm": ["/src/lib/gui.c"],
    "gfile": ["/src/lib/gui.c"],
    "gmon": ["/src/lib/gui.c"],
    "gstall": ["/src/lib/gui.c"],
}


def build_disk(disk_path):
    subprocess.run(["dd", "if=/dev/zero", "of=" + disk_path, "bs=1M", "count=16",
                    "status=none"], check=True)
    subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-F", "-q", disk_path],
                   check=True)


def dump_file(disk, path):
    """Return the bytes of a file in the ext2 image (path relative to its
    root).  A missing file is an error; an empty one is a legitimate
    capture (a program that printed nothing to stdout)."""
    stat = subprocess.run(["debugfs", "-R", "stat /%s" % path, disk],
                          capture_output=True, text=True)
    assert "Inode:" in stat.stdout, "no /%s on the disk image" % path
    fd, host_path = tempfile.mkstemp(prefix="dump_")
    os.close(fd)
    try:
        r = subprocess.run(["debugfs", "-R", 'dump /%s "%s"' % (path, host_path), disk],
                           capture_output=True, text=True)
        with open(host_path, "rb") as f:
            data = f.read()
        assert r.returncode == 0, "debugfs could not dump /%s" % path
        return data
    finally:
        os.unlink(host_path)


class Session:
    checks = 0  # numbers the status files of run_checked

    def __init__(self, kernel, disk):
        self.kernel = kernel
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = ["qemu-system-aarch64", "-M", "virt,gic-version=2",
               "-cpu", "cortex-a53", "-m", "128M",
               "-smp", str(qemu_hang.default_cpus()), "-nic", "none",
               "-nographic", "-monitor", "none",
               *qemu_hang.gdb_args(self.gdb_port),
               "-drive", "file=%s,if=none,format=raw,id=hd0" % disk,
               "-device", "virtio-blk-device,drive=hd0",
               "-kernel", kernel]
        self.proc = subprocess.Popen(cmd, stdin=slave_fd, stdout=slave_fd,
                                     stderr=slave_fd, close_fds=True)
        os.close(slave_fd)

    def read_until(self, marker, timeout=CMD_TIMEOUT):
        buf = ""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            r, _, _ = select.select([self.master_fd], [], [], 0.5)
            if r:
                try:
                    data = os.read(self.master_fd, 65536)
                except OSError:
                    break
                if not data:
                    break
                buf += data.decode("utf-8", errors="replace")
                if marker in buf:
                    return buf
            elif self.proc.poll() is not None:
                break
        raise RuntimeError(qemu_hang.format_timeout(
            "timeout waiting for %r; tail=%s" % (marker, buf[-400:]),
            self.gdb_port, kernel_path=self.kernel, proc=self.proc,
        ))

    def send(self, line):
        for ch in (line + "\n").encode():
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.002)

    def run(self, cmd, timeout=CMD_TIMEOUT):
        """Run one shell command; return everything echoed up to the prompt."""
        self.send(cmd)
        return self.read_until("malix:/# ", timeout=timeout)

    def run_checked(self, cmd, timeout=CMD_TIMEOUT):
        """Run 'cmd' and fail unless it exits with status 0.

        The status travels through a file, then is read back as a second
        command.  The shell echoes every typed line, so a sentinel echoed
        straight to the terminal would also show up in that echo and the
        check could not fail."""
        Session.checks += 1
        marker = "/tmp/.exited-zero%d" % Session.checks
        self.send("%s && /bin/echo clean > %s" % (cmd, marker))
        out = self.read_until("malix:/# ", timeout=timeout)
        status = self.run("/bin/cat %s ; /bin/rm %s" % (marker, marker))
        if "clean" not in status:
            raise AssertionError("command failed: %s\n%s" % (cmd, out[-600:]))
        return out


def readelf_check(path, what):
    """Structural checks on an mcc-produced executable."""
    r = subprocess.run(["readelf", "-h", "-l", "-r", path],
                       capture_output=True, text=True)
    out = r.stdout + r.stderr
    assert "R_AARCH64" not in r.stdout, "%s: leftover relocations" % what
    assert "readelf: Error" not in out and "Warning" not in out, \
        "%s: readelf complains:\n%s" % (what, out[:800])
    assert "EXEC (Executable file)" in out, "%s: not ET_EXEC" % what
    assert "AArch64" in out, "%s: wrong machine" % what
    loads = re.findall(r"LOAD +0x([0-9a-f]+) +0x([0-9a-f]+) +0x([0-9a-f]+)", out)
    assert len(loads) >= 2, "%s: expected at least 2 PT_LOADs, got %d" % (what, len(loads))
    entry = re.search(r"Entry point address: +0x([0-9a-f]+)", out)
    assert entry, "%s: no entry" % what
    entry_va = int(entry.group(1), 16)
    assert entry_va >= 0x400000 and entry_va < 0x800000, "%s: entry out of range" % what
    assert "INTERP" not in out, "%s: unexpected PT_INTERP" % what
    assert "DYNAMIC" not in out, "%s: unexpected PT_DYNAMIC" % what
    # congruence: p_vaddr % page == p_offset % page
    for off, vaddr, _ in loads:
        assert int(off, 16) % 4096 == int(vaddr, 16) % 4096, \
            "%s: p_offset/p_vaddr congruence broken" % what


def normalize(text, mode):
    if mode == "digits" or mode == "ps":
        text = text.replace(".mcc", "")
        text = re.sub(r"\d+", "#", text)
    if mode == "ps":
        # the waiting shell is caught RUNNABLE or SLEEPING depending on when
        # the scheduler ran it, which is not a property of either ps
        text = re.sub(r"RUNNABLE|RUNNING|SLEEPING|STOPPED|ZOMBIE", "STATE", text)
    return text


def main():
    if len(sys.argv) != 4:
        print("usage: test_bootstrap.py <build/malix.elf> <build/mcc-host> "
              "<staged tree's include>", file=sys.stderr)
        return 2
    kernel, mcc_host, src_include = sys.argv[1], sys.argv[2], sys.argv[3]
    for p in (kernel, mcc_host, src_include):
        if not os.path.exists(p):
            print("error: %s not found" % p, file=sys.stderr)
            return 2

    workdir = tempfile.mkdtemp(prefix="boot_")
    # the scratch volume Malix mounts at /disk; fresh, so nothing is inherited
    disk = os.path.join(workdir, "disk.img")
    build_disk(disk)
    timings = {}
    sess = Session(kernel, disk)
    try:
        print("[bootstrap] booting Malix...", flush=True)
        out = sess.read_until("malix:/# ", timeout=BOOT_TIMEOUT)
        assert "[KERNEL PANIC]" not in out, out[-800:]
        print("[pass] boot", flush=True)

        free_before = sess.run("free")

        # --- 1. mcc compiles a program ---
        sess.run_checked("mcc -c /src/bin/cat.c -o /disk/cat_mcc.o", timeout=600)
        sess.run_checked("mcc /src/bin/cat.c -o /disk/cat_mcc", timeout=600)
        print("[pass] /bin/mcc compiles cat.c (object + executable)", flush=True)

        # --- 2. self-host chain ---
        t0 = time.monotonic()
        sess.run_checked("mcc /src/bin/mcc.c -o /disk/mcc2", timeout=SELFHOST_TIMEOUT)
        timings["mcc -> mcc2"] = time.monotonic() - t0
        print("[pass] /bin/mcc compiled /src/mcc.c -> /disk/mcc2 in %.1fs"
              % timings["mcc -> mcc2"], flush=True)

        t0 = time.monotonic()
        sess.run_checked("/disk/mcc2 /src/bin/mcc.c -o /disk/mcc3",
                         timeout=SELFHOST_TIMEOUT)
        timings["mcc2 -> mcc3"] = time.monotonic() - t0
        print("[pass] /disk/mcc2 compiled /src/mcc.c -> /disk/mcc3 in %.1fs"
              % timings["mcc2 -> mcc3"], flush=True)

        sess.run_checked("cmp /disk/mcc2 /disk/mcc3")
        print("[pass] cmp /disk/mcc2 /disk/mcc3 on Malix: byte-identical", flush=True)

        # --- 3. mcc2 is a working compiler ---
        sess.run_checked("/disk/mcc2 -c /src/bin/cat.c -o /tmp/cat2.o && "
                         "cmp /tmp/cat2.o /disk/cat_mcc.o", timeout=900)
        sess.run_checked("/disk/mcc2 /src/bin/cat.c -o /tmp/cat2 && "
                         "cmp /tmp/cat2 /disk/cat_mcc", timeout=900)
        print("[pass] mcc2's object and executable for cat.c are byte-identical "
              "to /bin/mcc's", flush=True)

        # --- 4. userland programs ---
        progs = sorted(RUN_PROGS)
        t0 = time.monotonic()
        for prog in progs + COMPILE_ONLY:
            sources = GUI_SOURCES.get(prog, []) + ["/src/bin/%s.c" % prog]
            sess.run_checked("mcc %s -o /tmp/%s.mcc" % (" ".join(sources), prog),
                             timeout=900)
        timings["userland (%d programs)" % (len(progs) + len(COMPILE_ONLY))] = \
            time.monotonic() - t0
        print("[pass] /bin/mcc compiled %d userland programs (%d to run, %d "
              "compile-only)" % (len(progs) + len(COMPILE_ONLY), len(progs),
                                 len(COMPILE_ONLY)), flush=True)

        # The marker is appended only when the program exited with status 0
        # (the shell drops the rest of an "&&" chain otherwise), so the
        # capture holds stdout plus the success of the run.
        for n, (prog, args, _mode, setup, observe) in enumerate(RUNS):
            for variant in ("ref", "mcc"):
                binary = "/bin/%s" % prog if variant == "ref" else "/tmp/%s.mcc" % prog
                capture = "/disk/bo_%d_%s" % (n, variant)
                cmd = binary
                if args:
                    cmd += " " + " ".join(args)
                if setup:
                    cmd = setup + " ; " + cmd
                sess.run(cmd + " > " + capture + " && echo @ok@ >> " + capture)
                if observe:
                    sess.run(observe + " >> " + capture)

        # --- 5. memory ---
        # Drop everything the test left in the ramfs, then compare the pages
        # used by something other than the page cache (cache pages of files
        # read or written are not a leak).
        leftovers = ["/tmp/%s.mcc" % prog for prog in progs + COMPILE_ONLY]
        leftovers += ["/tmp/cat2.o", "/tmp/cat2", "/tmp/marker", "/tmp/dir", "/tmp/s.txt"]
        line = ""
        for path in leftovers:
            piece = "/bin/rm %s ; " % path
            if len(line) + len(piece) > 230:
                sess.run(line)
                line = ""
            line += piece
        if line:
            sess.run(line)
        free_after = sess.run("free")

        def non_cache_pages(text):
            pages = re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", text)
            cached = re.search(r"Cached:\s+(\d+) K", text)
            if not pages or not cached:
                raise AssertionError("unexpected free output:\n%s" % text)
            return int(pages.group(2)) - int(cached.group(1)) // 4

        before, after = non_cache_pages(free_before), non_cache_pages(free_after)
        assert before == after, \
            "pages outside the cache changed %d -> %d across the workload:\n%s" % (
                before, after, free_after)
        print("[pass] no leaked pages (%d non-cache pages before and after)"
              % after, flush=True)

        sess.send("poweroff")
        try:
            sess.proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            raise RuntimeError(qemu_hang.format_timeout(
                "QEMU did not exit after poweroff",
                sess.gdb_port, kernel_path=sess.kernel, proc=sess.proc,
            ))
        assert sess.proc.returncode == 0, "poweroff exit %d" % sess.proc.returncode
        print("[pass] clean poweroff (exit 0)", flush=True)
    finally:
        if sess.proc.poll() is None:
            sess.proc.kill()
        os.close(sess.master_fd)

    # ---------- host side ----------
    mcc2 = dump_file(disk, "mcc2")
    mcc3 = dump_file(disk, "mcc3")
    assert len(mcc2) > 100000, "mcc2 is only %d bytes" % len(mcc2)
    assert mcc2 == mcc3, "mcc2 != mcc3 (host-side compare)"
    print("[pass] host side: mcc2 == mcc3 (%d bytes)" % len(mcc2), flush=True)

    mismatches = []
    for n, (prog, args, mode, _setup, _observe) in enumerate(RUNS):
        ref = dump_file(disk, "bo_%d_ref" % n).decode("utf-8", errors="replace")
        got = dump_file(disk, "bo_%d_mcc" % n).decode("utf-8", errors="replace")
        if normalize(ref, mode) != normalize(got, mode):
            mismatches.append((prog, args, ref, got))
    if mismatches:
        for prog, args, ref, got in mismatches:
            print("[FAIL] %s %s: as the image has it %r vs as built on Malix %r" % (prog, args, ref, got))
        raise AssertionError("%d program behaviour mismatches" % len(mismatches))
    print("[pass] %d runs of %d programs: built on Malix and as the image has them, "
          "the output is identical" % (len(RUNS), len(set(r[0] for r in RUNS))), flush=True)

    cat_mcc = os.path.join(workdir, "cat_mcc")
    mcc2_path = os.path.join(workdir, "mcc2")
    with open(cat_mcc, "wb") as f:
        f.write(dump_file(disk, "cat_mcc"))
    with open(mcc2_path, "wb") as f:
        f.write(mcc2)
    readelf_check(cat_mcc, "mcc-built cat")
    readelf_check(mcc2_path, "mcc-built mcc2")
    print("[pass] readelf: entry, PT_LOADs, no relocations, no INTERP/DYNAMIC", flush=True)

    # --- 6. native cross-check: the same compiler algorithm on the host ---
    def host_build(args, out):
        r = subprocess.run([mcc_host, "-I", src_include]
                           + args + ["-o", os.path.join(workdir, out)],
                           cwd=os.getcwd(), capture_output=True, text=True, timeout=600)
        assert r.returncode == 0, "mcc-host failed: %s" % (r.stdout + r.stderr)[-600:]
        with open(os.path.join(workdir, out), "rb") as f:
            return f.read()

    assert host_build(["-c", "user/bin/cat.c"], "cat_host.o") == \
        dump_file(disk, "cat_mcc.o"), "mcc-host object != guest mcc object"
    assert host_build(["user/bin/cat.c"], "cat_host") == \
        dump_file(disk, "cat_mcc"), "mcc-host executable != guest mcc executable"
    host_mcc2 = host_build(["user/bin/mcc.c"], "mcc2_host")
    assert host_mcc2 == mcc2, "mcc-host-built compiler != guest mcc2 (%d vs %d bytes)" % (
        len(host_mcc2), len(mcc2))
    print("[pass] mcc-host (native) output byte-identical to guest /bin/mcc for "
          "cat.c and for the compiler itself", flush=True)

    shutil.rmtree(workdir, ignore_errors=True)

    print("\nSelf-hosting bootstrap test passed!", flush=True)
    for k, v in timings.items():
        print("  timing: %s: %.1fs" % (k, v), flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
