#!/usr/bin/env python3
"""Differential test of Malix's tar, cp and sha256sum against the GNU tools.

The three are built by gcc and by mcc (build/mcc-host, or --mcc BINARY),
each linked with the host runtime, tools/mcc-host/rt_linux.c, into a
native Linux binary.  A tree is laid out as the build lays one out, with
files of many sizes, modes that are not all one, and times off the epoch;
then each tool is run on it beside the GNU tool of its name, and what the
two leave must be the same bytes: the archive, to the byte, GNU tar's
options being taken as this tar's own as well; a copy, with the modes GNU
cp gives and the times it keeps under -p; and the lines of the hash.

Runs inside the build container:  make test-tools
  or directly:  python3 scripts/test_tools.py [--mcc BINARY]
"""

import argparse
import hashlib
import os
import random
import shutil
import stat
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
RT_DIR = os.path.join(ROOT, "tools", "mcc-host")
INC = ["-Iuser/lib", "-Isysroot/include", "-Iinclude"]
TOOLS = ("tar", "cp", "sha256sum")
GCC_CFLAGS = ["-O0", "-g", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-nostdlib",
              "-fno-builtin", "-mgeneral-regs-only", "-std=gnu11", "-fno-pie", "-no-pie",
              "-fno-stack-protector"]
LINKFLAGS = ["gcc", "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none"]

# what GNU tar is told to write an archive Malix's image can hold, and what
# this tar takes as what it is
GNU_TAR_OPTS = ["--sort=name", "--mtime=@0", "--owner=0", "--group=0", "--numeric-owner",
                "--format=ustar", "--hard-dereference"]
# the initrd's recipe: the root file system out of out/rootfs, then the
# loader beside the tree, then the tree as the payload
ARCHIVE_WORDS = ["-C", "out/rootfs", ".", "-C", "../../..", "lib/ld-linux-aarch64.so.1",
                 "src/Makefile", "src/bin", "src/lib", "src/kernel", "src/include", "src/etc",
                 "-C", "src", "etc"]


def run(cmd, cwd=ROOT):
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=120)
    return proc.returncode, proc.stdout, proc.stderr


def build(workdir, mcc):
    """each tool as a native binary, by gcc and by mcc"""
    rt = os.path.join(workdir, "rt.o")
    crt = os.path.join(workdir, "crt.o")
    code, _, err = run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-fno-builtin",
                        "-mgeneral-regs-only", "-fno-stack-protector"] + INC
                       + ["-c", os.path.join(RT_DIR, "rt_linux.c"), "-o", rt])
    if code:
        sys.exit("the host runtime does not build:\n" + err)
    code, _, err = run(["gcc", "-c", os.path.join(RT_DIR, "crt0_linux.S"), "-o", crt])
    if code:
        sys.exit("the host's crt0 does not build:\n" + err)
    bins = {}
    for tool in TOOLS:
        for who in ("gcc", "mcc"):
            obj = os.path.join(workdir, "%s.%s.o" % (tool, who))
            src = "user/bin/%s.c" % tool
            if who == "gcc":
                code, _, err = run(["gcc", "-c"] + GCC_CFLAGS + INC + [src, "-o", obj])
            else:
                code, out, err = run([mcc, "-c"] + INC + [src, "-o", obj])
                err = out + err
            if code:
                sys.exit("%s does not build with %s:\n%s" % (src, who, err))
            path = os.path.join(workdir, "%s.%s" % (tool, who))
            code, _, err = run(LINKFLAGS + [crt, obj, rt, "-o", path])
            if code:
                sys.exit("%s does not link (%s):\n%s" % (tool, who, err))
            bins[(tool, who)] = path
    return bins


def put(path, data, mode=None, mtime_ns=None):
    os.makedirs(os.path.dirname(path) or ".", exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    if mode is not None:
        os.chmod(path, mode)
    if mtime_ns is not None:
        os.utime(path, ns=(mtime_ns, mtime_ns))


def lay_out(workdir):
    """a tree as the build lays one out: src/ with out/rootfs in it, and the
    loader beside src/ where the initrd's recipe finds it"""
    top = os.path.join(workdir, "tree")
    src = os.path.join(top, "src")
    rng = random.Random(4)
    sizes = [513, 8192, 0, 10000, 1, 70000, 512, 511, 300000, 2, 64, 63, 65]
    n = 0
    for rel in ("out/rootfs/bin/cat", "out/rootfs/bin/ls", "out/rootfs/bin/empty",
                "out/rootfs/lib/mcc/ulibc.o", "out/rootfs/etc/motd", "Makefile", "bin/p1.c",
                "bin/p2.c", "bin/p10.c", "lib/ulibc.c", "kernel/arch/aarch64/boot.S",
                "kernel/kmain.c", "include/malix/syscall.h", "etc/hostname"):
        data = rng.randbytes(sizes[n % len(sizes)])
        if rel == "Makefile":
            data = b"all:\n"
        n += 1
        put(os.path.join(src, rel), data, 0o755 if "/bin/" in rel else None,
            1000000000000000000 + n * 7919 * 1000000000)
    for i in range(1, 31):
        put(os.path.join(src, "kernel/drivers/d%d.c" % i), rng.randbytes(i * 37),
            mtime_ns=1000000000000000000 + i * 104729 * 1000000000)
    os.chmod(os.path.join(src, "kernel/drivers/d1.c"), 0o640)
    os.chmod(os.path.join(src, "kernel/drivers"), 0o711)
    os.chmod(os.path.join(src, "etc/hostname"), 0o600)
    put(os.path.join(top, "lib/ld-linux-aarch64.so.1"), rng.randbytes(300000))
    return top, src


def listing(root, times=False):
    """every file under ROOT with its mode, its size and its digest, and
    with the time of its change when TIMES"""
    out = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        for name in sorted(dirnames + filenames):
            path = os.path.join(dirpath, name)
            st = os.lstat(path)
            rel = os.path.relpath(path, root)
            what = "d" if stat.S_ISDIR(st.st_mode) else "f"
            line = "%s %o %s" % (what, stat.S_IMODE(st.st_mode), rel)
            if what == "f":
                line += " %d %s" % (st.st_size, hashlib.md5(open(path, "rb").read()).hexdigest())
            if times:
                line += " %d" % st.st_mtime_ns
            out.append(line)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mcc", default="build/mcc-host", help="path of the mcc binary under test")
    ap.add_argument("--keep", action="store_true", help="keep the temporary directory")
    args = ap.parse_args()

    workdir = tempfile.mkdtemp(prefix="malix-test-tools-")
    try:
        bins = build(workdir, args.mcc)
        top, src = lay_out(workdir)
        print("[test-tools] mcc under test: %s" % args.mcc)
        npass = nfail = 0

        def check(name, ok, what=""):
            nonlocal npass, nfail
            if ok:
                npass += 1
                print("[pass] %s" % name)
            else:
                nfail += 1
                print("[FAIL] %s%s" % (name, ": " + what if what else ""))

        # ---- tar
        gnu_archive = os.path.join(top, "gnu.tar")
        run(["tar"] + GNU_TAR_OPTS + ["-cf", gnu_archive] + ARCHIVE_WORDS, cwd=src)
        gnu_tar = open(gnu_archive, "rb").read()
        for who in ("gcc", "mcc"):
            mine = os.path.join(workdir, "mine.%s.tar" % who)
            tar = bins[("tar", who)]
            code, out, err = run([tar, "-cf", mine] + ARCHIVE_WORDS, cwd=src)
            data = open(mine, "rb").read() if os.path.exists(mine) else b""
            check("tar (%s) writes GNU tar's archive, %d bytes" % (who, len(gnu_tar)),
                  code == 0 and data == gnu_tar, err.strip())
            check("the archive tar (%s) writes is 0644" % who,
                  stat.S_IMODE(os.stat(mine).st_mode) == 0o644)
            code, gnu_list, _ = run(["tar", "-tf", gnu_archive])
            code, mine_list, err = run([tar, "-tf", mine])
            check("tar -t (%s) lists what GNU tar lists, %d entries" % (who, len(gnu_list.splitlines())),
                  code == 0 and mine_list == gnu_list, (mine_list + err)[:300])
        mine = os.path.join(workdir, "mine.opts.tar")
        code, _, err = run([bins[("tar", "mcc")]] + GNU_TAR_OPTS + ["-cf", mine] + ARCHIVE_WORDS, cwd=src)
        check("tar takes the GNU options as what it is",
              code == 0 and open(mine, "rb").read() == gnu_tar, err.strip())
        part = os.path.join(workdir, "part.tar")
        gnu_part = os.path.join(workdir, "gnu.part.tar")
        code, _, err = run([bins[("tar", "mcc")], "-cf", part, "-C", "src", "kernel", "include"], cwd=top)
        code2, _, err2 = run(["tar"] + GNU_TAR_OPTS + ["-cf", gnu_part, "-C", "src", "kernel", "include"],
                             cwd=top)
        check("tar -C DIR names what is in DIR, as GNU tar's does",
              code == 0 and code2 == 0
              and open(part, "rb").read() == open(gnu_part, "rb").read(), (err + err2)[:300])

        # ---- cp, on a fresh tree
        top, src = lay_out(workdir)
        pairs = [("src/kernel", ["-r"], False), ("src/kernel", ["-rp"], True),
                 ("src/include", ["-r"], False), ("src/include", ["-rp"], True)]
        for index, (rel, opts, times) in enumerate(pairs):
            gnu_to = os.path.join(top, "gnu%d" % index)
            mine_to = os.path.join(top, "mine%d" % index)
            run(["cp"] + opts + [os.path.join(top, rel), gnu_to], cwd=top)
            code, _, err = run([bins[("cp", "mcc")]] + opts + [os.path.join(top, rel), mine_to], cwd=top)
            want = listing(gnu_to, times)
            got = listing(mine_to, times) if os.path.exists(mine_to) else []
            check("cp %s %s copies what GNU cp copies, %d entries%s" % (
                " ".join(opts), rel, len(want), ", modes and times kept" if times else ""),
                  code == 0 and got == want, (err.strip() + " " + " | ".join(got[:4]))[:400])
        for who in ("gcc", "mcc"):
            gnu_to = os.path.join(top, "gnufiles.%s" % who)
            mine_to = os.path.join(top, "minefiles.%s" % who)
            os.makedirs(gnu_to)
            os.makedirs(mine_to)
            names = ["Makefile", "bin/p1.c", "etc/hostname"]
            run(["cp"] + [os.path.join(src, n) for n in names] + [gnu_to], cwd=top)
            code, _, err = run([bins[("cp", who)]] + [os.path.join(src, n) for n in names] + [mine_to],
                               cwd=top)
            check("cp (%s) copies several files into a directory as GNU cp does" % who,
                  code == 0 and listing(mine_to) == listing(gnu_to), err.strip())
            gnu_one = os.path.join(top, "gnu.one.%s" % who)
            mine_one = os.path.join(top, "mine.one.%s" % who)
            one = os.path.join(src, "kernel/drivers/d1.c")
            run(["cp", one, gnu_one], cwd=top)
            one = os.path.join(src, "kernel/drivers/d1.c")
            code, _, err = run([bins[("cp", who)], one, mine_one], cwd=top)
            check("cp (%s) copies one file under a new name, with its mode less the umask" % who,
                  code == 0 and listing(gnu_one) == listing(mine_one), err.strip())

        # ---- sha256sum
        names = ["out/rootfs/bin/cat", "out/rootfs/bin/empty", "Makefile", "../gnu.tar",
                 "kernel/drivers/d7.c", "lib/ulibc.c"]
        code, gnu_lines, err = run(["sha256sum"] + names, cwd=src)
        for who in ("gcc", "mcc"):
            code, mine_lines, err = run([bins[("sha256sum", who)]] + names, cwd=src)
            check("sha256sum (%s) prints coreutils' lines" % who,
                  code == 0 and mine_lines == gnu_lines, (mine_lines + err)[:300])
        # -o FILE: the same lines written to a file, which is how a kernel's
        # checksum is put on the disk beside the kernel (make has no shell
        # on Malix to redirect with)
        gnu_sums = os.path.join(top, "gnu.sums")
        code, _, err = run(["sh", "-c", "sha256sum " + " ".join(names) + " > ../gnu.sums"], cwd=src)
        assert code == 0, err
        for who in ("gcc", "mcc"):
            mine_sums = os.path.join(top, "mine.sums.%s" % who)
            code, said, err = run([bins[("sha256sum", who)], "-o", mine_sums] + names, cwd=src)
            written = open(mine_sums).read() if os.path.exists(mine_sums) else "(no file was written)"
            check("sha256sum -o (%s) writes coreutils' lines to the file, and nothing to the terminal" % who,
                  code == 0 and said == "" and written == open(gnu_sums).read(), (said + err + written)[:300])
        sys.stdout.flush()
        print("[test-tools] summary: %d pass, %d fail" % (npass, nfail))
        return 1 if nfail else 0
    finally:
        if args.keep:
            print("kept %s" % workdir)
        else:
            shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
