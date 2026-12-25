#!/usr/bin/env python3
"""The reference build on Malix: GNU make and Debian's gcc build the kernel
and every program there, to the bytes the host builds, and the image boots.

The toolchain of the build container goes onto an ext2 disk with the files
Malix's Makefile reads, in the repository's own layout under /disk/malix,
every file dated at the epoch.  On a booted Malix,

    make -C /disk/malix USE_DOCKER=0 SHELL=/disk/bin/sh BUILD_EPOCH=0 CC="gcc -B..." build-gcc

runs the Makefile the host builds the reference image with (the default one
is Malix's own compiler's).  gcc compiles the kernel and the 36
programs and links them; it builds mcc-host, which compiles the runtime
objects the image carries; the tree is staged for /src, GNU tar packs the
initrd, and the kernel is linked.  What sha256sum says of malix.img,
malix.elf and initrd.tar on Malix must be what it says of the tree the host
builds with the same compiler and the same epoch.  make again has nothing
to do.  The image and the ELF are copied to the disk with cp, read back on
the host, compared to the host's to the byte, and the kernel Malix built
boots through the smoke suite.

The guest has four CPUs and builds with make -j3, as the build guests of CI
do; on a four-core host under emulation the build takes from five to nine
minutes (where on one CPU it took eleven to twenty); on the native VM of
Apple Silicon it takes two.

Runs inside the build container:  make test-gcc-build
  or directly:  python3 scripts/test_gcc_build.py <build/malix.elf>
"""

import os
import re
import shutil
import sys
import tempfile
import time

import debian_toolchain as dt

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# what the Makefile reads for a build, as the repository has them
TREE = ["Makefile", "kernel", "user", "sysroot", "include", "rootfs", "selfhost/Makefile",
        "tools/mcc-host", "scripts/stage-src.sh", "scripts/stage-tree.sh"]
OUTPUTS = ["malix.img", "malix.elf", "initrd.tar"]
BUILD_TIMEOUT = 3600
# A copy of the image to the disk goes at the emulated disk's pace, and
# slower on a loaded host: tens of seconds, where the build takes minutes
COPY_TIMEOUT = 600


def tree_files() -> list:
    """(path here, path in the repository) for what the Makefile reads"""
    out = []
    for rel in TREE:
        src = os.path.join(ROOT, rel)
        paths = ([src] if os.path.isfile(src)
                 else [os.path.join(d, f) for d, _, fs in os.walk(src) for f in fs])
        out += [(path, os.path.relpath(path, ROOT)) for path in paths]
    return out


def dump(disk: str, path: str, to: str) -> None:
    code, _, err = dt.run(["debugfs", "-R", 'dump /%s "%s"' % (path, to), disk])
    if code or not os.path.exists(to):
        raise AssertionError("debugfs could not dump /%s:\n%s" % (path, err))


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2
    kernel_elf = os.path.abspath(sys.argv[1])
    parts = dt.compiler()
    if parts is None:
        print("test-gcc-build: the build container has no toolchain of this machine's own "
              "(gcc with libc6-dev), which is the case on a machine of another kind; "
              "nothing to test")
        return 0

    workdir = tempfile.mkdtemp(prefix="malix-test-gcc-build-")
    disk_img = os.path.join(workdir, "gcc.img")
    sess = None
    try:
        # the host's build of the same files, with the same compiler and epoch
        tree = tree_files()
        ref = os.path.join(workdir, "host")
        for src, rel in tree:
            dst = os.path.join(ref, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(src, dst)
        code, out, err = dt.run(["make", "BUILD_EPOCH=0", "build-gcc"], cwd=ref)
        assert code == 0, "the host's build failed:\n" + "\n".join((out + err).splitlines()[-25:])
        code, want, err = dt.run(["sha256sum"] + ["build-gcc/" + n for n in OUTPUTS], cwd=ref)
        assert code == 0, err
        want = [line.replace("build-gcc/", "") for line in want.splitlines()]
        host_compiles = len(re.findall(r" -std=gnu11 .* -c ", out))

        print("[test-gcc-build] Staging the disk: the toolchain and %d files of the tree..."
              % len(tree), flush=True)
        # the tree beside the toolchain on the disk, under malix/
        dt.make_disk(disk_img, parts, tree=[(src, "malix/" + rel) for src, rel in tree],
                     size_mib=1024)

        # four CPUs and make -j3, as the build guests of CI: the jobs of the
        # Makefile are its compiles
        sess = dt.QemuDiskSession(kernel_elf, disk_img, mem_mb=1024)
        print("[test-gcc-build] Booting Malix with the toolchain and its own sources on the "
              "disk (4 CPUs)...", flush=True)
        boot = sess.read_until("malix:/# ", timeout=20.0)
        assert "[ext2]" in boot, f"The disk was not mounted:\n{boot}"
        sess.check_kernel_log("the boot")

        print("[test-gcc-build] make -j3 build-gcc: GNU make and Debian's gcc build the reference "
              "image (minutes under emulation)...", flush=True)
        reads0, writes0 = dt.disk_counts(sess.run("free"))
        started = time.monotonic()
        cmd = ('/disk/usr/bin/make -j3 -C /disk/malix USE_DOCKER=0 SHELL=/disk/bin/sh BUILD_EPOCH=0 '
               'CC="%s" build-gcc' % dt.cc_freestanding(parts))
        out = sess.run(cmd, timeout=BUILD_TIMEOUT)
        took = time.monotonic() - started
        reads1, writes1 = dt.disk_counts(sess.run("free"))
        print(f"[time] the build made {reads1 - reads0} reads of the disk and {writes1 - writes0} "
              f"writes, in {took:.0f} s")
        for needle in ("make: Entering directory '/disk/malix'",
                       "printf '\\377' | dd of=build-gcc/rootfs/bin/sh ",
                       "initrd: /lib/ld-linux-aarch64.so.1 included",
                       "-o build-gcc/malix.elf",
                       "-O binary build-gcc/malix.elf build-gcc/malix.img",
                       "make: Leaving directory '/disk/malix'"):
            assert needle in out, f"{needle!r} is missing from what the build said:\n{out[-4000:]}"
        assert "make: ***" not in out, f"The build failed:\n{out[-4000:]}"
        sess.check_kernel_log("the build")
        compiles = len(re.findall(r" -std=gnu11 .* -c ", out))
        assert compiles == host_compiles, (compiles, host_compiles)
        print(f"[pass] make -j3 build-gcc on Malix: {compiles} compiles by Debian's gcc, the programs "
              f"linked, mcc-host built, /src staged, the initrd packed and malix.img linked "
              f"in {took:.0f} s")

        out = sess.run("/disk/usr/bin/make -C /disk/malix USE_DOCKER=0 SHELL=/disk/bin/sh "
                       "BUILD_EPOCH=0 CC=\"%s\" build-gcc" % dt.cc_freestanding(parts))
        assert "make: Nothing to be done for 'build-gcc'." in out, f"make again:\n{out[-3000:]}"
        reads2, writes2 = dt.disk_counts(sess.run("free"))
        print(f"[time] make again, with nothing to do: {reads2 - reads1} reads of the disk and "
              f"{writes2 - writes1} writes")
        print("[pass] make again: nothing to be done")

        got = dt.hash_lines(sess.run("sha256sum " + " ".join("/disk/malix/build-gcc/" + n
                                                             for n in OUTPUTS)),
                            "/disk/malix/build-gcc/")
        assert got == want, ("what Malix built of itself with Debian's gcc is not what the host "
                             "builds:\n" + "\n".join(got) + "\n--- the host's ---\n" + "\n".join(want))
        print("[pass] sha256sum on Malix tells the lines the host's tools tell of its own build: "
              "malix.img, malix.elf and initrd.tar are the same bytes "
              f"({os.path.getsize(os.path.join(ref, 'build-gcc', 'malix.img'))} bytes of image)")

        sess.run("cp /disk/malix/build-gcc/malix.img /disk/built.img", timeout=COPY_TIMEOUT)
        sess.run("cp /disk/malix/build-gcc/malix.elf /disk/built.elf", timeout=COPY_TIMEOUT)
        sess.poweroff()
        sess.check_kernel_log("the build")
        print("[pass] clean PSCI poweroff; the kernel answered every syscall the build asked for")

        # what went to the disk is the host's, to the byte; and it boots
        for name, on_disk in (("malix.img", "built.img"), ("malix.elf", "built.elf")):
            back = os.path.join(workdir, on_disk)
            dump(disk_img, on_disk, back)
            assert open(back, "rb").read() == open(os.path.join(ref, "build-gcc", name), "rb").read(), \
                f"the {name} on the disk is not the host's, to the byte"
        print("[pass] the image and the ELF on the disk are the host's build, to the byte")

        code, out, err = dt.run(["python3", "scripts/smoke_test.py", os.path.join(workdir, "built.elf")],
                                cwd=ROOT)
        passes = len(re.findall(r"^\[pass\]", out, re.M))
        if code or passes == 0:
            raise AssertionError("the smoke suite failed on the image Malix built with Debian's "
                                 "gcc:\n" + "\n".join((out + err).splitlines()[-25:]))
        print(f"[pass] the image Malix built with Debian's gcc boots and passes the smoke suite "
              f"({passes} checks)")

        print("\nMalix builds its reference image with Debian's gcc, on Malix: all tests passed!")
        return 0
    finally:
        if sess:
            sess.close()
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
