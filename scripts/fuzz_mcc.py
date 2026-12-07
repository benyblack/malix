#!/usr/bin/env python3
"""Random expressions against gcc, seed after seed.

Every seed makes a program (scripts/gen_mcc_expr.py), which the compiler
under test and gcc both build and run: the words of the two must be the
same.  The reference is gcc -O0 -fwrapv: what overflows wraps there, as it
does in the code mcc makes; without it gcc folds an overflow where it may,
as in (x * 48) % 6, which is 0 for it and 2 where the multiplication wraps,
with neither wrong.  A seed gcc refuses, for a warning of its own, is
counted and left.

A seed whose two programs differ is kept, as SEED.c in the directory --keep
says, to be cut down by hand from there.

    python3 scripts/fuzz_mcc.py [--from SEED] [--to SEED] [--mcc BINARY]
                                [--statements N] [-j N] [--keep DIR]

Runs in the build container with the repository as the working directory:
    python3 scripts/fuzz_mcc.py --mcc build/mcc-host --from 1 --to 1000
"""

import argparse
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ROOT = os.getcwd()
INC = ["-Iuser/lib", "-Iinclude", "-Isysroot/include"]
WORK = "/tmp/fuzz-mcc"

GCC = ["gcc", "-c", "-O0", "-g", "-fwrapv", "-Wall", "-Wextra", "-Werror",
       "-Wno-missing-braces", "-ffreestanding", "-nostdlib", "-fno-builtin",
       "-mgeneral-regs-only", "-std=gnu11", "-fno-pie", "-no-pie",
       "-fno-stack-protector"] + INC
RUNTIME = ["gcc", "-c", "-O0", "-Wall", "-Wextra", "-w", "-ffreestanding",
           "-nostdlib", "-fno-builtin", "-mgeneral-regs-only", "-std=gnu11"] + INC
LINK = ["gcc", "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none"]


def run(cmd, timeout=240):
    p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


def one(args, seed):
    src = os.path.join(WORK, "s%d.c" % seed)
    subprocess.run([sys.executable, "scripts/gen_mcc_expr.py", str(seed), "-o", src,
                    "--statements", str(args.statements)], cwd=ROOT, check=True,
                   capture_output=True)
    gno = src[:-2] + ".gnu.o"
    mco = src[:-2] + ".mcc.o"
    c, _, err = run(GCC + [src, "-o", gno])
    if c:
        os.remove(src)
        return seed, "refused", err[-600:]
    c, _, err = run([args.mcc, "-c"] + INC + [src, "-o", mco])
    if c:
        return seed, "REFUSED", "mcc refuses a program gcc takes:\n" + err[-1500:]
    for obj in (gno, mco):
        c, _, err = run(LINK + [os.path.join(WORK, "crt.o"), obj, os.path.join(WORK, "rt.o"),
                                "-o", obj[:-2]])
        if c:
            return seed, "LINK", err[-800:]
    try:
        a = subprocess.run([gno[:-2]], capture_output=True, timeout=120)
        b = subprocess.run([mco[:-2]], capture_output=True, timeout=120)
    except subprocess.TimeoutExpired:
        # a program too long in the running is the generator's fault, kept
        # like one that differs
        keep = os.path.join(args.keep, "%d.c" % seed)
        with open(keep, "w") as f:
            f.write(open(src).read())
        return seed, "DIFFERENT", "kept %s: a program that did not end in 120 s\n" % keep
    if a.returncode != b.returncode or a.stdout != b.stdout:
        keep = os.path.join(args.keep, "%d.c" % seed)
        with open(keep, "w") as f:
            f.write(open(src).read())
        la = a.stdout.decode(errors="replace").split("\n")
        lb = b.stdout.decode(errors="replace").split("\n")
        first = next((i for i, (x, y) in enumerate(zip(la, lb)) if x != y), min(len(la), len(lb)))
        return seed, "DIFFERENT", "kept %s: gcc exit %d, mcc exit %d; first difference at line %d:\n" \
            "    gcc %s\n    mcc %s" % (keep, a.returncode, b.returncode, first + 1,
                                        la[first] if first < len(la) else "",
                                        lb[first] if first < len(lb) else "")
    for p in (src, gno, mco, gno[:-2], mco[:-2]):
        os.remove(p)
    return seed, "ok", ""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--from", dest="start", type=int, default=1)
    ap.add_argument("--to", dest="stop", type=int, default=1000)
    ap.add_argument("--mcc", default="build/mcc-host")
    ap.add_argument("--statements", type=int, default=70)
    ap.add_argument("-j", type=int, default=8)
    ap.add_argument("--keep", default="/tmp/fuzz-kept")
    args = ap.parse_args()
    os.makedirs(WORK, exist_ok=True)
    os.makedirs(args.keep, exist_ok=True)
    c, _, err = run(RUNTIME + ["tools/mcc-host/rt_linux.c", "-o", os.path.join(WORK, "rt.o")])
    if c:
        sys.exit("runtime: " + err)
    c, _, err = run(["gcc", "-c", "tools/mcc-host/crt0_linux.S", "-o", os.path.join(WORK, "crt.o")])
    if c:
        sys.exit("startup: " + err)
    counts = {}
    shown = 0
    with ThreadPoolExecutor(args.j) as ex:
        for seed, kind, info in ex.map(lambda s: one(args, s), range(args.start, args.stop + 1)):
            counts[kind] = counts.get(kind, 0) + 1
            if kind in ("DIFFERENT", "REFUSED", "LINK") and shown < 10:
                shown += 1
                print("seed %d: %s\n%s\n" % (seed, kind, info))
    print("seeds %d..%d with %s: %s" % (args.start, args.stop, args.mcc, counts))
    sys.exit(1 if counts.get("DIFFERENT") or counts.get("REFUSED") or counts.get("LINK") else 0)


main()
