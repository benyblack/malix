#!/usr/bin/env python3
"""Debian's build toolchain on Malix: GNU make, coreutils, binutils and gcc
build a program there, to the bytes the host builds.

The toolchain of the build container goes onto an ext2 disk, under the
paths Debian gives it, with bash, dash and busybox.  On a booted Malix, gcc
compiles a program of two files against the C library's headers and links
it; the program runs.  gcc -S and as, objcopy and readelf work on what was
built.  GNU make builds the same project again with dash for its recipes,
and knows when it is up to date.  coreutils make a directory tree, copy,
list, touch and remove.  What every file comes to on Malix must be what the
same tools make of the same files on the host, to the byte; and the kernel
must answer every syscall the lot of them asks for, without a word.

Runs inside the build container:  make test-toolchain
  or directly:  python3 scripts/test_toolchain.py <build/malix.elf>
"""

import os
import shutil
import subprocess
import sys
import tempfile

import debian_toolchain as dt

GREET_H = "const char *greet(const char *who);\n"
GREET_C = """\
#include <stdio.h>
#include "greet.h"

const char *greet(const char *who) {
    static char buf[64];
    snprintf(buf, sizeof buf, "%s!", who);
    return buf;
}
"""
HELLO_C = """\
#include <stdio.h>
#include "greet.h"

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        printf("arg %d: %s\\n", i, argv[i]);
    }
    printf("%s, from Debian's gcc on Malix\\n", greet("hello"));
    return 0;
}
"""
RUN_LINES = ["arg 1: one", "arg 2: two", "hello!, from Debian's gcc on Malix"]


def makefile(cc: str) -> str:
    return ("CC := " + cc + "\n\n"
            "hello: hello.o greet.o\n\t$(CC) hello.o greet.o -o $@\n\n"
            "%.o: %.c greet.h\n\t$(CC) -c $< -o $@\n")


def project(directory: str, cc: str) -> None:
    os.makedirs(directory, exist_ok=True)
    for name, text in (("greet.h", GREET_H), ("greet.c", GREET_C), ("hello.c", HELLO_C),
                       ("Makefile", makefile(cc))):
        with open(os.path.join(directory, name), "w") as f:
            f.write(text)


def output_lines(said: str, cmd: str) -> list:
    """what a command printed on Malix: the echo of the command and the
    prompt left out"""
    lines = []
    for line in said.replace("malix:/# ", "").splitlines():
        line = line.strip()
        if line and line != cmd:
            lines.append(line)
    return lines


def digest_lines(names, cwd) -> str:
    code, out, err = dt.run(["sha256sum"] + names, cwd=cwd)
    assert code == 0, err
    return out


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2
    kernel_elf = os.path.abspath(sys.argv[1])
    parts = dt.compiler()
    if parts is None:
        print("test-toolchain: the build container has no toolchain of this machine's own "
              "(gcc with libc6-dev), which is the case on a machine of another kind; "
              "nothing to test")
        return 0

    # what the host's tools make of the same files
    workdir = tempfile.mkdtemp(prefix="malix-test-toolchain-")
    disk_img = os.path.join(workdir, "toolchain.img")
    sess = None
    try:
        host = os.path.join(workdir, "host")
        os.makedirs(host)
        project(host, "gcc")
        project(os.path.join(host, "by-make"), "gcc")
        cc = "gcc"
        for args in (["-c", "hello.c", "-o", "hello.o"], ["-c", "greet.c", "-o", "greet.o"],
                     ["hello.o", "greet.o", "-o", "hello"], ["-S", "hello.c", "-o", "hello.s"]):
            code, out, err = dt.run([cc] + args, cwd=host)
            assert code == 0, "the host's gcc failed on %s:\n%s%s" % (args, out, err)
        for tool, args in (("as", ["hello.s", "-o", "hello.s.o"]),
                           ("objcopy", ["-O", "binary", "hello", "hello.bin"]),
                           ("readelf", ["-h", "hello"])):
            code, out, err = dt.run([tool] + args, cwd=host)
            assert code == 0, "the host's %s failed:\n%s%s" % (tool, out, err)
            if tool == "readelf":
                want_readelf = [line.strip() for line in out.splitlines() if line.strip()]
        code, out, err = dt.run(["make", "-C", os.path.join(host, "by-make")])
        assert code == 0, "the host's make failed:\n%s%s" % (out, err)
        code, out, err = dt.run(["./hello", "one", "two"], cwd=host)
        assert code == 0 and out.splitlines() == RUN_LINES, (out, err)
        want = digest_lines(["hello.o", "greet.o", "hello", "hello.s.o", "hello.bin"], host).splitlines()
        want.append(digest_lines(["by-make/hello"], host).replace("by-make/", "").strip())

        texts = {}
        for rel, text in (("proj/greet.h", GREET_H), ("proj/greet.c", GREET_C),
                          ("proj/hello.c", HELLO_C), ("proj/Makefile", None),
                          ("proj-make/greet.h", GREET_H), ("proj-make/greet.c", GREET_C),
                          ("proj-make/hello.c", HELLO_C), ("proj-make/Makefile", None)):
            texts[rel] = makefile(dt.cc_sysroot(parts)) if rel.endswith("Makefile") else text
        dt.make_disk(disk_img, parts, texts=texts)

        sess = dt.QemuDiskSession(kernel_elf, disk_img)
        print("[test-toolchain] Booting Malix with Debian's toolchain on the disk...")
        boot = sess.read_until("malix:/# ", timeout=20.0)
        assert "[ext2]" in boot, f"The disk was not mounted:\n{boot}"
        sess.check_kernel_log("the boot")
        print("[pass] boot; the disk with gcc %s, binutils, make and coreutils is mounted" %
              subprocess.run(["gcc", "-dumpfullversion"], capture_output=True, text=True).stdout.strip())

        # Malix's own shell looks for a command in /bin alone, so gcc is
        # named by its path here; make's recipes run in dash, which has a path
        cc = "/disk/usr/bin/" + dt.cc_sysroot(parts)
        p = dt.DISK + "/proj/"
        for args in (["-c", p + "hello.c", "-o", p + "hello.o"],
                     ["-c", p + "greet.c", "-o", p + "greet.o"],
                     [p + "hello.o", p + "greet.o", "-o", p + "hello"]):
            cmd = cc + " " + " ".join(args)
            out = sess.run(cmd, timeout=180.0)
            assert "error" not in out and "not found" not in out, f"{cmd}:\n{out[-3000:]}"
        print("[pass] gcc compiles two files against the C library's headers on Malix, and links "
              "the program with ld")

        out = sess.run(p + "hello one two")
        assert output_lines(out, p + "hello one two") == RUN_LINES, out
        print("[pass] the program runs: " + RUN_LINES[-1])

        got = dt.hash_lines(sess.run("sha256sum %shello.o %sgreet.o %shello" % (p, p, p)), p)
        assert got == want[:3], ("the objects and the program are not the host's:\n"
                                 + "\n".join(got) + "\n--- the host's ---\n" + "\n".join(want[:3]))
        print("[pass] the two objects and the program are the host's bytes, by sha256sum")

        sess.run(cc + " -S " + p + "hello.c -o " + p + "hello.s", timeout=180.0)
        for cmd in ("/disk/usr/bin/as " + p + "hello.s -o " + p + "hello.s.o",
                    "/disk/usr/bin/objcopy -O binary " + p + "hello " + p + "hello.bin"):
            out = sess.run(cmd)
            assert "error" not in out, f"{cmd}:\n{out}"
        cmd = "/disk/usr/bin/readelf -h " + p + "hello"
        out = sess.run(cmd)
        assert output_lines(out, cmd) == want_readelf, (
            "readelf says of the program on Malix something else than on the host:\n"
            + "\n".join(output_lines(out, cmd)) + "\n--- the host's ---\n" + "\n".join(want_readelf))
        got = dt.hash_lines(sess.run("sha256sum " + p + "hello.s.o " + p + "hello.bin"), p)
        assert got == want[3:5], ("as and objcopy do not make the host's files:\n" + "\n".join(got)
                                  + "\n--- the host's ---\n" + "\n".join(want[3:5]))
        print("[pass] gcc -S, as, objcopy and readelf: the assembler's object and objcopy's "
              "binary are the host's bytes, and readelf says what it says on the host")

        # GNU make, with dash for the recipes: the project is built again,
        # into another directory, to what the host's make builds
        q = dt.DISK + "/proj-make/"
        make = "/disk/usr/bin/make -C " + q.rstrip("/") + " SHELL=/disk/bin/sh"
        out = sess.run(make, timeout=240.0)
        for needle in ("make: Entering directory '" + q.rstrip("/") + "'",
                       "-c hello.c -o hello.o", "-c greet.c -o greet.o",
                       "hello.o greet.o -o hello", "make: Leaving directory '" + q.rstrip("/") + "'"):
            assert needle in out, f"{needle!r} is missing from what make said:\n{out[-3000:]}"
        assert "make: ***" not in out, out[-3000:]
        out = sess.run(q + "hello from-make")
        assert output_lines(out, q + "hello from-make") == ["arg 1: from-make", RUN_LINES[-1]], out
        out = sess.run(make)
        assert "make: 'hello' is up to date." in out and "-c hello.c" not in out, out
        got = dt.hash_lines(sess.run("sha256sum " + q + "hello"), q)
        assert got == want[5:], ("the program GNU make built on Malix is not the host's:\n"
                                 + "\n".join(got) + "\n--- the host's ---\n" + "\n".join(want[5:]))
        print("[pass] GNU make builds the project with dash for its recipes, knows it is up to "
              "date, and the program is the host's make's bytes")

        # coreutils, findutils and grep on the disk's own file system
        u = "/disk/usr/bin/"
        for cmd, needles in ((u + "mkdir -p /disk/tree/a/b", []),
                              (u + "cp " + p + "hello.c /disk/tree/a/b/copy.c", []),
                              (u + "cat /disk/tree/a/b/copy.c", ['#include "greet.h"']),
                              (u + "ls /disk/tree/a/b", ["copy.c"]),
                              (u + "find /disk/tree -name copy.c", ["/disk/tree/a/b/copy.c"]),
                              (u + "grep -c greet /disk/tree/a/b/copy.c", ["2"]),
                              (u + "touch /disk/tree/touched", []),
                              (u + "ls /disk/tree", ["a", "touched"]),
                              (u + "rm -r /disk/tree", []),
                              (u + "ls /disk", ["proj", "proj-make"])):
            out = sess.run(cmd)
            for needle in needles:
                assert needle in out, f"{needle!r} is missing from what {cmd!r} said:\n{out}"
            assert "cannot" not in out and "No such" not in out, f"{cmd}:\n{out}"
        assert "tree" not in sess.run(u + "ls /disk"), "rm -r left the tree"
        print("[pass] coreutils make a tree, copy, list, touch and remove it; find and grep "
              "look through it")

        sess.poweroff()
        sess.check_kernel_log("the toolchain")
        print("[pass] clean PSCI poweroff; the kernel answered every syscall they asked for")
        print("\nDebian's toolchain builds on Malix: all tests passed!")
        return 0
    finally:
        if sess:
            sess.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
