#!/usr/bin/env python3
"""Differential regression suite for the Malix C compiler (mcc).

Every tests/mcc/*.c is compiled by mcc (build/mcc-host, or --mcc BINARY) and
by gcc, both objects are linked with the same freestanding Linux runtime
(tools/mcc-host), and the two static AArch64 binaries are run: their stdout
and exit status must be identical.  The tests stay inside the C subset mcc
implements and compile warning-free under gcc -Wall -Wextra -Werror.

A test can bring a second translation unit: tests/mcc/extra/<same file name>
is compiled with gcc and linked to both binaries.

Runs inside the build container:  make test-mcc-native
  or directly:  python3 scripts/test_mcc_native.py [--mcc BINARY] [--filter S] [-j N]
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
TESTS_DIR = os.path.join(ROOT, "tests", "mcc")
RUNTIME_DIR = os.path.join(ROOT, "tools", "mcc-host")

INC = ["-Iuser/lib", "-Iinclude", "-Isysroot/include"]

MCC_CFLAGS = INC

# What the compiler must refuse, and the words it says in refusing: a
# program that is not C is compiled into nothing, not into a program of
# another meaning.  (name, source, the words of the error)
REFUSED = [
    ("implicit declaration",
     "static void b(void) { a(); }\n"
     "static void a(void) { }\n"
     "int main(void) { b(); return 0; }\n",
     "implicit declaration of function 'a'"),
]

# -Wno-missing-braces and -Wno-missing-field-initializers: filling an
# aggregate with fewer braces than its type nests, or leaving members to be
# zeroed, is legal C that this corpus exercises on purpose.
GCC_CFLAGS = [
    "-O0", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-missing-braces",
    "-Wno-missing-field-initializers", "-ffreestanding",
    "-nostdlib", "-fno-builtin", "-mgeneral-regs-only", "-std=gnu11",
    "-fno-pie", "-no-pie", "-fno-stack-protector",
] + INC

# The runtime includes user/lib/ulibc.h, which includes the system's headers
RUNTIME_CFLAGS = [
    "-O0", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-nostdlib",
    "-fno-builtin", "-mgeneral-regs-only", "-std=gnu11",
] + INC

LINKFLAGS = ["-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none"]


def run(cmd, cwd=ROOT, timeout=120):
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True,
                          timeout=timeout)
    return proc.returncode, proc.stdout, proc.stderr


def binary_run(path, timeout=20):
    try:
        proc = subprocess.run([path], capture_output=True, timeout=timeout)
        out = proc.stdout.decode("utf-8", errors="replace")
        return proc.returncode & 0xFF, out
    except subprocess.TimeoutExpired:
        return None, "<<TIMEOUT>>"


class CC:
    """Per-run shared build environment."""

    def __init__(self, mcc, workdir):
        self.mcc = mcc
        self.wd = workdir
        self.crt = os.path.join(workdir, "crt.o")
        self.rt = os.path.join(workdir, "rt.o")

    def build_runtime(self):
        code, _, err = run(["gcc", "-c"] + RUNTIME_CFLAGS
                           + [os.path.join(RUNTIME_DIR, "rt_linux.c"),
                              "-o", self.rt])
        if code != 0:
            sys.exit("failed to build rt_linux.o:\n" + err)
        code, _, err = run(["gcc", "-c",
                            os.path.join(RUNTIME_DIR, "crt0_linux.S"),
                            "-o", self.crt])
        if code != 0:
            sys.exit("failed to build crt0_linux.o:\n" + err)

    def build_both(self, name, src):
        """Compile+link `src` with mcc and with gcc.  Returns
        (mcc_bin, gnu_bin, err) where err is None on success."""
        stem = os.path.join(self.wd, name)
        mco = stem + ".mcc.o"
        gno = stem + ".gnu.o"
        mcc_bin = stem + ".mcc"
        gnu_bin = stem + ".gnu"

        code, _, err = run([self.mcc, "-c", src] + MCC_CFLAGS + ["-o", mco])
        if code != 0:
            return None, None, "mcc compile failed:\n" + err.strip()
        code, _, err = run(["gcc", "-c"] + GCC_CFLAGS + [src, "-o", gno])
        if code != 0:
            return None, None, "gcc reference compile failed:\n" + err.strip()

        # A test may bring a second translation unit along,
        # tests/mcc/extra/<same name>, compiled with gcc and linked to both
        # binaries: it shows what the object under test looks like to a linker
        extra = os.path.join(TESTS_DIR, "extra", name)
        more = []
        if os.path.exists(extra):
            exo = stem + ".extra.o"
            code, _, err = run(["gcc", "-c"] + GCC_CFLAGS + [extra, "-o", exo])
            if code != 0:
                return None, None, "extra translation unit failed to compile:\n" + err.strip()
            more = [exo]

        for obj, out in ((mco, mcc_bin), (gno, gnu_bin)):
            code, _, err = run(["gcc"] + LINKFLAGS + [self.crt, obj] + more
                               + [self.rt, "-o", out])
            if code != 0:
                return None, None, "link failed (%s):\n%s" % (out, err.strip())
        return mcc_bin, gnu_bin, None


def check_test(cc, name):
    src = os.path.join(TESTS_DIR, name)
    mcc_bin, gnu_bin, err = cc.build_both(name, src)
    if err:
        return name, "FAIL", err
    mcode, mout = binary_run(mcc_bin)
    gcode, gout = binary_run(gnu_bin)
    if (mcode, mout) == (gcode, gout):
        return name, "PASS", "exit=%d" % (gcode or 0)
    detail = []
    if mcode != gcode:
        detail.append("exit mcc=%s gcc=%s" % (mcode, gcode))
    if mout != gout:
        ml, gl = mout.splitlines(), gout.splitlines()
        for i in range(max(len(ml), len(gl))):
            a = ml[i] if i < len(ml) else "<<missing>>"
            b = gl[i] if i < len(gl) else "<<missing>>"
            if a != b:
                detail.append("first diff at line %d:\n  mcc: %r\n  gcc: %r"
                              % (i + 1, a, b))
                break
    return name, "FAIL", "; ".join(detail)


def check_refused(cc, name, src, words):
    path = os.path.join(cc.wd, "refused.c")
    with open(path, "w") as f:
        f.write(src)
    code, out, err = run([cc.mcc, "-c", path] + MCC_CFLAGS + ["-o", path + ".o"])
    if code == 0:
        return name, "FAIL", "compiled"
    said = (out + err).strip()
    if words not in said:
        return name, "FAIL", "said %r, not %r" % (said, words)
    return name, "PASS", said


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--mcc", default="build/mcc-host",
                    help="path to the mcc binary under test")
    ap.add_argument("--filter", default=None,
                    help="only run tests whose name contains this substring")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--keep", action="store_true",
                    help="keep the temporary build directory")
    args = ap.parse_args()

    names = sorted(n for n in os.listdir(TESTS_DIR) if n.endswith(".c"))
    if args.filter:
        names = [n for n in names if args.filter in n]
    if not names:
        print("no tests found in %s" % TESTS_DIR, file=sys.stderr)
        return 2

    wd = tempfile.mkdtemp(prefix="mcc-native-")
    cc = CC(args.mcc, wd)
    try:
        cc.build_runtime()

        print("[test-mcc-native] compiler under test: %s" % args.mcc)
        print("[test-mcc-native] %d tests, -j%d" % (len(names), args.jobs))

        npass = nfail = 0
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
            for name, status, msg in ex.map(lambda n: check_test(cc, n), names):
                if status == "PASS":
                    npass += 1
                    print("[pass] %s" % name)
                else:
                    nfail += 1
                    print("[FAIL] %s: %s" % (name, msg.replace("\n", " | ")))
        for name, src, words in REFUSED:
            name, status, msg = check_refused(cc, name, src, words)
            if status == "PASS":
                npass += 1
                print("[pass] refused: %s" % name)
            else:
                nfail += 1
                print("[FAIL] refused: %s: %s" % (name, msg.replace("\n", " | ")))
        sys.stdout.flush()
        print("[test-mcc-native] summary: %d pass, %d fail" % (npass, nfail))
        return 1 if nfail else 0
    finally:
        if args.keep:
            print("kept %s" % wd)
        else:
            shutil.rmtree(wd, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
