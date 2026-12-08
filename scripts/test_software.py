#!/usr/bin/env python3
"""Other software built on Malix with Debian's gcc: zlib, lua, tcc and dash.

Four release tarballs go onto the toolchain's disk, and on a booted Malix GNU
tar unpacks each into the ramfs, where the package's own build system builds
it: zlib's configure script and Makefile, lua's Makefile, tcc's configure
script and Makefile, dash's configure from autoconf and Makefile from
automake.  What each built runs there: zlib compresses its own tarball and
decompresses it, through the static library and the shared one; lua runs a
script of the language and the bytecode its compiler made of it; tcc
compiles a program of C three ways and then itself, and runs the part of its
own test suite that needs no reference from gcc; dash runs a script of what
a shell does.

The script of each package is one file, run on Malix and in the build
container, with its own tools and paths there.  What it made on the host
must be what Malix made: the same bytes of a compressed file and of Lua
bytecode, the same lines from a compiler, a shell and a test suite, and the
same answers from configure.  Debian's own /bin/sh, the same dash, runs the
shell script too and must say the same.

Then the memory a build may take: one that touches nearly all of it gives it
back, and one that asks for more than there is is killed without taking the
kernel down.

The guest has three CPUs, and each package's make builds three jobs at a
time.

Runs inside the build container:  make test-software
  or directly:  python3 scripts/test_software.py <build/malix.elf> [zlib lua tcc dash memory]
A package, or the memory, on a machine of its own:  make test-software-zlib, -lua, -tcc, -dash, -memory
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

import debian_toolchain as dt

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPTS = os.path.join(HERE, "software")
TARBALLS = {"zlib": "zlib-1.4.tar.gz", "lua": "lua-5.4.9.tar.gz", "tcc": "tcc-0.9.27.tar.bz2",
            "dash": "dash-0.5.12.tar.gz"}
# what goes on the disk beside the tarball, and where
MATERIAL = {"zlib": [], "lua": ["lua-test.lua"], "tcc": ["tcc-test.c"], "dash": ["dash-test.sh"]}
# what each script leaves in OUT: text that is compared line for line once
# the disk's name is off the paths, or bytes that are compared outright
TEXT = {"configure.out", "test.out", "example.out", "script.out", "bytecode.out", "compiled.out",
        "run.out", "gcc.out", "tcc-on-tcc.out", "config.h"}
OUTPUTS = {
    "zlib": ["configure.out", "test.out", "minigzip.gz", "example.out"],
    "lua": ["script.out", "bytecode.out", "test.luac"],
    "tcc": ["compiled.out", "run.out", "gcc.out", "tcc-on-tcc.out", "tests.log"],
    "dash": ["configure.out", "config.h", "script.out"],
}
# what the transcript of a build on Malix must hold
SAID = {
    "zlib": ["*** zlib test OK ***",
             "*** zlib shared test OK ***", "*** zlib 64-bit test OK ***",
             "libz.so -> libz.so.1.4", "libz.so.1 -> libz.so.1.4",
             "minigzip: the tarball, compressed and decompressed, is the same bytes",
             "minigzipsh: the same, through the shared library"],
    "lua": ["Lua 5.4.9  Copyright (C) 1994-2026 Lua.org, PUC-Rio",
            "the bytecode luac made says the same"],
    "tcc": ["CPU                 aarch64", "tcc version 0.9.27 (AArch64 Linux)",
            "tcc and gcc say the same of it"],
    "dash": ["the script's own exit status: 3 (it ends with exit 3)"],
}
TIMEOUT = {"zlib": 2400, "lua": 2400, "tcc": 2400, "dash": 3600, "memory": 900}


def run(cmd, cwd=None, env=None, timeout=1800):
    proc = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, timeout=timeout)
    return proc.returncode, proc.stdout, proc.stderr


def as_the_host_said(name: str, text: str) -> str:
    """what a script said on Malix, as it says it on the host: the disk's
    name taken off every path; the shell make was given on Malix, Debian's
    sh, taken out of the name configure calls it; and, in a make log, the
    echo of the commands left out, which name the compiler and the paths"""
    text = text.replace("/disk/", "/").replace("make SHELL=/bin/sh", "make")
    if name == "tests.log":
        text = "".join(line + "\n" for line in text.splitlines()
                       if not line.startswith(("make", "gcc -o", "../tcc", "./")))
    return text


def dump(disk: str, path: str, to: str) -> bytes:
    code, _, err = dt.run(["debugfs", "-R", 'dump /%s "%s"' % (path, to), disk])
    if code or not os.path.exists(to):
        raise AssertionError("debugfs could not dump /%s:\n%s" % (path, err))
    with open(to, "rb") as f:
        return f.read()


def build_on_host(name: str, workdir: str) -> str:
    """the package built in the build container, by the same script"""
    out = os.path.join(workdir, "host", name)
    os.makedirs(out)
    # as a shell of its own would run it: started from make test-all, the
    # makes of the script would find its flags and its level in the
    # environment, and say which directories they enter
    env = {k: v for k, v in os.environ.items()
           if k not in ("MAKEFLAGS", "MAKELEVEL", "MFLAGS", "MAKEOVERRIDES", "MAKE_TERMOUT",
                        "MAKE_TERMERR")}
    env["OUT"] = out
    code, o, e = run(["bash", os.path.join(SCRIPTS, name + ".sh")], cwd=workdir, env=env)
    assert code == 0, "the host's build of %s failed:\n%s" % (name, (o + e)[-3000:])
    return out


def compare(name: str, got_dir: str, want_dir: str) -> None:
    for out in OUTPUTS[name]:
        got = open(os.path.join(got_dir, out), "rb").read()
        want = open(os.path.join(want_dir, out), "rb").read()
        if out in TEXT or out == "tests.log":
            g = as_the_host_said(out, got.decode("utf-8", errors="replace"))
            w = as_the_host_said(out, want.decode("utf-8", errors="replace"))
            assert g == w, ("%s on Malix is not what the host's build says (in %s):\n"
                            "--- Malix ---\n%s\n--- the host ---\n%s"
                            % (name, out, "\n".join(g.splitlines()[:40]), "\n".join(w.splitlines()[:40])))
        else:
            assert got == want, "%s on Malix is not the host's %s, to the byte" % (name, out)
    print("[pass] %s: what it made on Malix is what the host's build made, %s"
          % (name, ", ".join(OUTPUTS[name])))


def main() -> int:
    if len(sys.argv) < 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf> [zlib lua tcc dash memory]", file=sys.stderr)
        return 2
    kernel_elf = os.path.abspath(sys.argv[1])
    wanted = sys.argv[2:] or ["zlib", "lua", "tcc", "dash", "memory"]
    unknown = [n for n in wanted if n not in TARBALLS and n != "memory"]
    if unknown:
        # a name that is nothing of this suite would come to a run of nothing, passing
        print("%s: not a package of this suite: %s" % (sys.argv[0], " ".join(unknown)), file=sys.stderr)
        return 2
    parts = dt.compiler()
    if parts is None:
        print("test-software: the build container has no toolchain of this machine's own "
              "(gcc with libc6-dev), which is the case on a machine of another kind; "
              "nothing to test")
        return 0
    sources = "/malix-sources"
    if not all(os.path.isdir(os.path.join(sources, n)) for n in TARBALLS):
        print("test-software: the build image has no sources under %s: it is older than this "
              "test.  make docker-image builds it again" % sources)
        return 1

    workdir = tempfile.mkdtemp(prefix="malix-test-software-")
    disk_img = os.path.join(workdir, "software.img")
    sess = None
    try:
        names = [n for n in wanted if n in TARBALLS]
        # what the build container's tools make of the same scripts
        host = {}
        for name in names:
            host[name] = build_on_host(name, workdir)
        if "dash" in host:
            # Debian's own /bin/sh, the same dash, on the same script
            code, o, e = run(["/bin/sh", "/tmp/dash-test.sh"], cwd="/tmp")
            assert code == 3, "Debian's dash ended the script with %d:\n%s" % (code, e[-2000:])
            with open(os.path.join(host["dash"], "script.out"), "rb") as f:
                built = f.read()
            assert o.encode() == built, ("the dash built in the build container does not say what "
                                         "Debian's own dash says of the script")
            print("[pass] on the host: the dash built there and Debian's own /bin/sh say the same "
                  "of the shell script (%d lines)" % (built.count(b"\n")))

        tree = [(os.path.join(SCRIPTS, "where.sh"), "where.sh")]
        for name in names:
            tree.append((os.path.join(sources, name, TARBALLS[name]), "src/" + TARBALLS[name]))
            tree.append((os.path.join(SCRIPTS, name + ".sh"), "build-%s.sh" % name))
            tree += [(os.path.join(SCRIPTS, f), f) for f in MATERIAL[name]]
        if "memory" in wanted:
            tree.append((os.path.join(SCRIPTS, "memory.sh"), "build-memory.sh"))
            tree.append((os.path.join(SCRIPTS, "oom.c"), "oom.c"))
        print("[test-software] Staging the disk: the toolchain and %d tarball%s..."
              % (len(names), "" if len(names) == 1 else "s"), flush=True)
        dt.make_disk(disk_img, parts, tree=tree, size_mib=1024)

        # The image has no time of its own in it, and its clock reads 1970
        # unless the command line names an epoch: configure refuses to build
        # in a clock behind the files of the package, so the host's time is
        # given as the loader gives it
        sess = dt.QemuDiskSession(kernel_elf, disk_img, mem_mb=1024, ncpus=3,
                                  cmdline="epoch=%d" % int(time.time()))
        print("[test-software] Booting Malix with the toolchain and the sources on the disk...",
              flush=True)
        boot = sess.read_until("malix:/# ", timeout=20.0)
        assert "[ext2]" in boot, f"The disk was not mounted:\n{boot}"
        assert "[time] wall clock from the command line: epoch=" in boot, boot[-3000:]
        sess.check_kernel_log("the boot")

        for name in names:
            print("[test-software] %s: %s builds it (under emulation, minutes)..."
                  % (name, {"zlib": "its configure script and Makefile",
                            "lua": "its Makefile",
                            "tcc": "its configure script and Makefile",
                            "dash": "autoconf's configure and automake's Makefile"}[name]), flush=True)
            started = time.monotonic()
            out = sess.run("/disk/bin/bash /disk/build-%s.sh" % name, timeout=TIMEOUT[name])
            took = time.monotonic() - started
            for needle in SAID[name]:
                assert needle in out, "%r is missing from what the build of %s said:\n%s" % (
                    needle, name, out[-4000:])
            assert "No such file" not in out and "not found" not in out, \
                "something was missing in the build of %s:\n%s" % (name, out[-4000:])
            assert "[fault]" not in out, "a program of the build of %s died of a fault:\n%s" % (
                name, "\n".join(l for l in out.splitlines() if "[fault]" in l))
            sess.check_kernel_log("the build of %s" % name)
            print("[pass] %s built on Malix by its own build system in %.0f s: %s"
                  % (name, took, "; ".join(n for n in SAID[name] if "OK" in n or "->" in n
                                          or "same" in n or "exit status" in n)), flush=True)

        if "memory" in wanted:
            print("[test-software] The memory a build may take...", flush=True)
            out = sess.run("/disk/bin/bash /disk/build-memory.sh", timeout=TIMEOUT["memory"])
            pages = [int(m) for m in re.findall(r"Pages\(4K\):\s+\d+\s+\d+\s+(\d+)", out)]
            assert len(pages) == 3, "free said its count of pages three times expected:\n" + out
            touched = re.search(r"(\d+) MiB touched, and the program exited with 0", out)
            asked = re.search(r"(\d+) MiB asked for: exit 139", out)
            assert touched and asked and int(asked.group(1)) == int(touched.group(1)) + 200, out
            assert int(touched.group(1)) > 300, out
            faults = [l for l in out.splitlines() if "[fault] killing pid" in l]
            assert len(faults) == 1 and "(oom)" in faults[0], (
                "the program that asked for more memory than there is must be the one to die:\n"
                + "\n".join(faults))
            # the pages free before it all, and after each: what was taken comes back,
            # the kernel's own bookkeeping aside
            assert min(pages[1], pages[2]) > pages[0] - 2048 and max(pages) - min(pages) < 2048, pages
            sess.check_kernel_log("the memory")
            print("[pass] a program touched %s MiB, all but a few of the free ones, and gave the "
                  "pages back, and one that asked for %s MiB was killed when the memory ran out, "
                  "the kernel living on (%d pages free before, %d and %d after)"
                  % (touched.group(1), asked.group(1), pages[0], pages[1], pages[2]), flush=True)

        sess.poweroff()
        sess.check_kernel_log("the builds")
        print("[pass] clean PSCI poweroff; the kernel answered every syscall the builds asked for")

        # what went to the disk is what the host's build made
        back = os.path.join(workdir, "back")
        for name in names:
            got = os.path.join(back, name)
            os.makedirs(got)
            for out in OUTPUTS[name]:
                data = dump(disk_img, "out/%s/%s" % (name, out), os.path.join(got, out))
                assert data, "the %s of %s on the disk is empty" % (out, name)
            compare(name, got, host[name])

        # what ran: the whole of it, or the part this run was asked for
        if all(n in wanted for n in ("zlib", "lua", "tcc", "dash", "memory")):
            print("\nOther software builds on Malix with Debian's gcc: all tests passed!")
        else:
            part = [n for n in ("zlib", "lua", "tcc", "dash") if n in names]
            if "memory" in wanted:
                part.append("the memory a build may take")
            print("\n%s: all tests passed!" % ", ".join(part))
        return 0
    finally:
        if sess:
            sess.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
