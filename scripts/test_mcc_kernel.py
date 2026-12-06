#!/usr/bin/env python3
"""Every C source of the kernel compiles with mcc, for every board.

A step on the way to Malix building itself with nothing but its own tools:
before the compiler links the kernel, it has to read all of it.  Each file
is compiled by mcc (build/mcc-host, or --mcc BINARY) with the flags the
build gives gcc for the board; the objects are thrown away, nothing is
linked or run.  The assembly files are scripts/test_as.py's.

Runs inside the build container:  make test-mcc-kernel
  or directly:  python3 scripts/test_mcc_kernel.py [--mcc BINARY] [--filter S]
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# what the Makefile's BOARD_CFLAGS gives each board
BOARDS = [("virt", ["-DBOARD_VIRT"]),
          ("raspi4b", ["-DBOARD_RASPI4B"]),
          ("applevz", ["-DBOARD_APPLEVZ=1"])]
# the BCM2711 SD card driver exists on the Raspberry Pi 4B only
BOARD_FILES = {"raspi4b": ["kernel/drivers/sdhci.c"]}
# the C library the kernel's compiler is written on, which the kernel build
# does not name but mcc has to read as well
ALWAYS = ["user/lib/ulibc.c"]

FLAGS = ["-Iinclude", "-Isysroot/include", "-Ikernel/include", "-DBUILD_EPOCH=0"]


def kernel_sources():
    """the Makefile's KERNEL_C_SRCS"""
    makefile = open(os.path.join(ROOT, "Makefile")).read()
    m = re.search(r"^KERNEL_C_SRCS := (.*?)^\s*$", makefile, re.S | re.M)
    if not m:
        sys.exit("KERNEL_C_SRCS not found in the Makefile")
    return m.group(1).replace("\\", "").split()


def compile_one(mcc, outdir, board, flags, path):
    obj = os.path.join(outdir, "%s-%s.o" % (board, path.replace("/", "_")))
    proc = subprocess.run([mcc, "-c"] + flags + [path, "-o", obj], cwd=ROOT,
                          capture_output=True, text=True, timeout=300)
    if proc.returncode == 0 and os.path.exists(obj):
        os.remove(obj)
        return None
    return "%s (%s): %s" % (path, board, (proc.stdout + proc.stderr).strip()[-400:])


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mcc", default="build/mcc-host", help="path of the mcc binary under test")
    ap.add_argument("--filter", default=None,
                    help="only the files whose path contains this substring")
    args = ap.parse_args()

    jobs = []
    for board, board_flags in BOARDS:
        files = kernel_sources() + BOARD_FILES.get(board, []) + ALWAYS
        if args.filter:
            files = [f for f in files if args.filter in f]
        jobs += [(board, FLAGS + board_flags, f) for f in files]
    if not jobs:
        sys.exit("no file to compile")

    workdir = tempfile.mkdtemp(prefix="malix-test-mcc-kernel-")
    try:
        print("[test-mcc-kernel] compiler under test: %s" % args.mcc)
        print("[test-mcc-kernel] %d files over %d boards" % (len(jobs), len(BOARDS)))
        with ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
            results = list(ex.map(lambda j: compile_one(args.mcc, workdir, *j), jobs))
        failures = [r for r in results if r]
        per_board = {}
        for (board, _, _), r in zip(jobs, results):
            per_board[board] = per_board.get(board, 0) + (r is None)
        for board, _ in BOARDS:
            if board in per_board:
                print("[pass] %s: %d files compile" % (board, per_board[board]))
        for r in failures:
            print("[FAIL] %s" % r)
        sys.stdout.flush()
        print("[test-mcc-kernel] summary: %d pass, %d fail" % (len(jobs) - len(failures), len(failures)))
        return 1 if failures else 0
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
