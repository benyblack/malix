#!/usr/bin/env python3
"""Malix's make builds Malix: the staged tree by each make, the same bytes.

selfhost/Makefile builds the whole system out of the tree an image carries
in /src.  The top-level Makefile stages that tree under build-selfhost/src
and builds it there with GNU make and mcc-host.  Here the staged tree is
laid out three times, and each copy is built by one make, GNU make and
Malix's make built by gcc and by mcc (build/mcc-host, or --mcc BINARY) on
the host runtime, with the same mcc-host and the same words.  After every
step what the three said, the status they left, and the files of out/,
their modes and their bytes must be the same: a build from nothing, with
nothing to do, under -n, -q and -B, and after a source, a header, the
library or the makefile is touched, and with a recipe that fails.  Last the
initrd is made again by Malix's tar, and must be GNU tar's archive.

Where the reference image gcc builds is at hand (make build-gcc), what it
carries for a build on Malix is held against this build: the tree in /src
must be the tree staged for the host's, file for file, and the runtime
objects of /lib/mcc the objects this build links, to the byte.  The default
image's are this build's own.

Runs inside the build container, after make selfhost-stage mcc-host:
  make test-selfhost-build
  or directly:  python3 scripts/test_selfhost_build.py [--mcc BINARY] [--board virt]
"""

import argparse
import difflib
import hashlib
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
RT_DIR = os.path.join(ROOT, "tools", "mcc-host")
INC = ["-Iuser/lib", "-Isysroot/include", "-Iinclude"]
GCC_CFLAGS = ["-O0", "-g", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-nostdlib",
              "-fno-builtin", "-mgeneral-regs-only", "-std=gnu11", "-fno-pie", "-no-pie",
              "-fno-stack-protector"]
LINKFLAGS = ["gcc", "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none"]

# the board: what the kernel is compiled with, where the loader puts it,
# and the files of the kernel that only it has
# The three run with the same environment, and one without MAKELEVEL: run
# from inside another make, GNU make would say make[1] where Malix's, which
# has no environment on Malix, says make
ENVIRONMENT = {"PATH": "/usr/bin:/bin"}

BOARDS = {
    "virt": ("-DBOARD_VIRT", "0x40200000", ""),
    "raspi4b": ("-DBOARD_RASPI4B", "0x00080000", "kernel/drivers/sdhci.c"),
    "applevz": ("-DBOARD_APPLEVZ=1", "0x70000000", ""),
}

# what the top-level Makefile tells selfhost/Makefile to pack the initrd with
GNU_TAR = ["tar", "--sort=name", "--mtime=@0", "--owner=0", "--group=0", "--numeric-owner",
           "--format=ustar", "--hard-dereference"]


def run(cmd, cwd=ROOT, timeout=600):
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
    return proc.returncode, proc.stdout, proc.stderr


def build(workdir, mcc):
    """make by gcc and by mcc, and tar by mcc: native binaries on the host runtime"""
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
    for tool, who in (("make", "gcc"), ("make", "mcc"), ("tar", "mcc")):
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


def out_state(tree):
    """every file of out/ with its mode, its size and its digest"""
    state = {}
    top = os.path.join(tree, "out")
    for dirpath, dirnames, filenames in os.walk(top):
        for name in dirnames + filenames:
            path = os.path.join(dirpath, name)
            rel = os.path.relpath(path, top)
            st = os.lstat(path)
            if stat.S_ISDIR(st.st_mode):
                state[rel] = ("d", "%o" % stat.S_IMODE(st.st_mode))
            else:
                state[rel] = ("f", "%o" % stat.S_IMODE(st.st_mode), st.st_size,
                              hashlib.sha256(open(path, "rb").read()).hexdigest())
    return state


def tree_files(root, names):
    """the files of a tree under the names it holds, each with a digest"""
    files = {}
    for name in names:
        top = os.path.join(root, name)
        if os.path.isfile(top):
            files[name] = hashlib.sha256(open(top, "rb").read()).hexdigest()
            continue
        for dirpath, _dirnames, filenames in os.walk(top):
            for filename in filenames:
                path = os.path.join(dirpath, filename)
                files[os.path.relpath(path, root)] = hashlib.sha256(open(path, "rb").read()).hexdigest()
    return files


def touch(tree, rel):
    os.utime(os.path.join(tree, rel), None)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mcc", default="build/mcc-host", help="path of the mcc binary under test")
    ap.add_argument("--board", default="virt", choices=sorted(BOARDS))
    ap.add_argument("--keep", action="store_true", help="keep the temporary directory")
    args = ap.parse_args()

    flags, base, board_srcs = BOARDS[args.board]
    staged = os.path.join(ROOT, "build-selfhost" if args.board == "virt"
                          else "build-selfhost-" + args.board)
    loader = os.path.join(staged, "lib", "ld-linux-aarch64.so.1")
    if not os.path.isdir(os.path.join(staged, "src", "kernel")):
        sys.exit("the tree is not staged: %s/src (make selfhost-stage BOARD=%s)" % (staged, args.board))

    workdir = tempfile.mkdtemp(prefix="malix-test-selfhost-build-")
    try:
        bins = build(workdir, args.mcc)
        mcc_host = os.path.abspath(args.mcc)
        words = ["CC=" + mcc_host, "TAR=" + " ".join(GNU_TAR), "BOARD_FLAGS=" + flags,
                 "KERNEL_BASE=" + base, "BOARD_SRCS=" + board_srcs]
        makes = {"gnu": "make", "gcc": bins[("make", "gcc")], "mcc": bins[("make", "mcc")]}
        trees = {}
        for who in makes:
            trees[who] = os.path.join(workdir, who, "src")
            shutil.copytree(os.path.join(staged, "src"), trees[who], copy_function=shutil.copy2,
                            ignore=shutil.ignore_patterns("out"))
            os.makedirs(os.path.join(workdir, who, "lib"))
            shutil.copy2(loader, os.path.join(workdir, who, "lib", os.path.basename(loader)))
        print("[test-selfhost-build] mcc under test: %s; board %s; staged tree %s/src" % (
            args.mcc, args.board, staged))
        npass = nfail = 0

        def report(name, bad):
            nonlocal npass, nfail
            if bad:
                nfail += 1
            else:
                npass += 1
            print("[%s] %s" % ("FAIL" if bad else "pass", name))
            for line in bad[:12]:
                print("      " + line[:300])
            sys.stdout.flush()

        def both(name, change=None, options=()):
            """the change made in every tree, then each make run in its own:
            the transcripts must be GNU make's, and the trees one another's"""
            if change:
                for tree in trees.values():
                    change(tree)
                time.sleep(1.1)
            said, state = {}, {}
            for who, make in makes.items():
                proc = subprocess.run([make] + list(options) + words, cwd=trees[who], env=ENVIRONMENT,
                                      capture_output=True, text=True, timeout=1800)
                said[who] = (["rc=%d" % proc.returncode]
                             + ["out " + line for line in proc.stdout.splitlines()]
                             + ["err " + line for line in proc.stderr.splitlines()])
                said[who] = [line.replace(os.path.join(workdir, who), "%T") for line in said[who]]
                state[who] = out_state(trees[who])
            bad = []
            for who in ("gcc", "mcc"):
                if said[who] != said["gnu"]:
                    bad += ["%s said something else than GNU make:" % who]
                    bad += list(difflib.unified_diff(said["gnu"], said[who], "gnu", who,
                                                     lineterm="", n=0))[:10]
                if state[who] != state["gnu"]:
                    bad += ["the files of out/ are not GNU make's (%s):" % who]
                    for rel in sorted(set(state["gnu"]) | set(state[who]))[:6]:
                        if state["gnu"].get(rel) != state[who].get(rel):
                            bad.append("  %s: %s (gnu), %s (%s)" % (
                                rel, state["gnu"].get(rel), state[who].get(rel), who))
            report(name, bad)

        def broken(tree):
            with open(os.path.join(tree, "bin/gmon.c"), "w") as f:
                f.write("this is not C\n")

        original = open(os.path.join(staged, "src", "bin/gmon.c"), "rb").read()

        def mended(tree):
            with open(os.path.join(tree, "bin/gmon.c"), "wb") as f:
                f.write(original)

        started = time.monotonic()
        both("the whole system, from nothing")
        report("      %d files in out/, made in %.1f s by each of the three" % (
            len([1 for v in out_state(trees["gnu"]).values() if v[0] == "f"]),
            (time.monotonic() - started) / 3), [])
        # what the reference image carries, where it is built: the same tree,
        # and the objects built
        image = os.path.join(ROOT, "build-gcc", "rootfs")
        payload = os.path.join(image, "src")
        runtime = os.path.join(image, "lib", "mcc")
        if os.path.isdir(payload) and os.path.isdir(runtime):
            names = ("Makefile", "bin", "lib", "include", "kernel", "etc")
            staged_files = tree_files(os.path.join(staged, "src"), names)
            payload_files = tree_files(payload, names)
            bad = [] if staged_files == payload_files else [
                "the tree the reference image carries in /src is not the tree staged for the host's build:"]
            for rel in sorted(set(staged_files) | set(payload_files)):
                if staged_files.get(rel) != payload_files.get(rel):
                    bad.append("  %s" % rel)
            report("the reference image carries in /src the tree staged for the host's build, "
                   "%d files" % len(staged_files), bad[:12])
            built = os.path.join(trees["gnu"], "out", "rootfs", "lib", "mcc")
            bad = []
            for obj in ("crt0.o", "syscall.o", "ulibc.o"):
                if open(os.path.join(built, obj), "rb").read() != open(os.path.join(runtime, obj), "rb").read():
                    bad.append("the image's /lib/mcc/%s is not the object the self-hosted build links" % obj)
            report("the runtime objects the reference image carries are the self-hosted build's, to the byte", bad)
        both("made again: nothing to do")
        both("-n with nothing to do", options=["-n"])
        both("objects, nothing to do", options=["objects"])
        both("-q with nothing to do: status 0", options=["-q"])
        both("a goal that names a file: up to date", options=["out/rootfs/bin/ls"])
        both("-B -n: the words of making everything again, without running", options=["-B", "-n"])
        both("a program's source touched", lambda t: touch(t, "bin/echo.c"))
        both("a program taken away", lambda t: os.remove(os.path.join(t, "out/rootfs/bin/ls")))
        both("the makefile touched: everything again, said without running",
             lambda t: touch(t, "Makefile"), ["-n"])
        both("the makefile touched: everything again")
        both("a header touched: everything again, said without running",
             lambda t: touch(t, "include/malix/types.h"), ["-n"])

        def appended(tree):
            with open(os.path.join(tree, "lib/ulibc.c"), "ab") as f:
                f.write(b"\n/* once */\n")

        both("the library touched", appended)
        both("a recipe that fails stops the build", broken)
        both("the same with -k", options=["-k"])
        both("-n goes past it", options=["-n"])
        both("mended", mended)

        # the initrd by Malix's tar, in the tree Malix's make built
        tree = trees["mcc"]
        os.remove(os.path.join(tree, "out/initrd.tar"))
        time.sleep(1.1)
        words_mine = [w if not w.startswith("TAR=") else "TAR=" + bins[("tar", "mcc")] for w in words]
        proc = subprocess.run([makes["mcc"]] + words_mine, cwd=tree, env=ENVIRONMENT,
                              capture_output=True, text=True, timeout=600)
        archive = open(os.path.join(tree, "out/initrd.tar"), "rb").read()
        gnu_archive = open(os.path.join(trees["gnu"], "out/initrd.tar"), "rb").read()
        report("the initrd by Malix's tar is GNU tar's archive, %d bytes" % len(gnu_archive),
               [] if proc.returncode == 0 and archive == gnu_archive
               and out_state(tree) == out_state(trees["gnu"]) else
               [proc.stdout[-600:], proc.stderr[-600:]])

        print("[test-selfhost-build] summary: %d pass, %d fail" % (npass, nfail))
        return 1 if nfail else 0
    finally:
        if args.keep:
            print("kept %s" % workdir)
        else:
            shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
