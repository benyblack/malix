#!/usr/bin/env python3
"""Differential test of Malix's assembler, the one inside mcc, against GNU as.

Every record of tests/asm/probes.txt and every tests/asm/*.S is assembled
by GNU as -- through the cross gcc, so that the preprocessor comes first as
it does for a .S file -- and by mcc (build/mcc-host, or --mcc BINARY), and
the two objects must be the same bytes.  Then come Malix's own assembly
files, with the flags the kernel and the userland give them.  On a
difference the sections, their bytes, the symbols and the relocations are
compared one by one, and the first that differs is printed.

Runs inside the build container:  make test-as
  or directly:  python3 scripts/test_as.py [--mcc BINARY] [--filter S]
"""

import argparse
import glob
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
ASM_DIR = os.path.join(ROOT, "tests", "asm")

# Malix's own assembly, and the flags the build gives each of it
MALIX_FILES = [
    ("crt0", "user/lib/crt0.S", ["-Iinclude", "-Iuser/lib"]),
    ("syscall", "user/lib/syscall.S", ["-Iinclude", "-Iuser/lib"]),
    ("swtch", "kernel/arch/aarch64/swtch.S",
     ["-Iinclude", "-Ikernel/include", "-DBOARD_VIRT"]),
    ("vectors", "kernel/arch/aarch64/vectors.S",
     ["-Iinclude", "-Ikernel/include", "-DBOARD_VIRT"]),
    ("psci_conduit", "kernel/arch/aarch64/psci_conduit.S", ["-Iinclude", "-Ikernel/include"]),
    ("boot virt", "kernel/arch/aarch64/boot.S",
     ["-Iinclude", "-Ikernel/include", "-DBOARD_VIRT"]),
    ("boot raspi4b", "kernel/arch/aarch64/boot.S",
     ["-Iinclude", "-Ikernel/include", "-DBOARD_RASPI4B"]),
    ("boot applevz", "kernel/arch/aarch64/boot.S",
     ["-Iinclude", "-Ikernel/include", "-DBOARD_APPLEVZ=1"]),
]

# what the tests add to the flags of some files
FILE_FLAGS = {
    "directives.S": ["-DSWAP=1"],
}

RTYPES = {257: "ABS64", 258: "ABS32", 259: "ABS16", 260: "PREL64", 261: "PREL32", 262: "PREL16", 273: "LD_PREL_LO19",
          274: "ADR_PREL_LO21", 275: "ADR_PREL_PG_HI21", 277: "ADD_ABS_LO12_NC",
          278: "LDST8", 279: "TSTBR14", 280: "CONDBR19", 282: "JUMP26", 283: "CALL26",
          284: "LDST16", 285: "LDST32", 286: "LDST64", 299: "LDST128"}


def run(cmd, cwd=ROOT):
    try:
        proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=120)
    except subprocess.TimeoutExpired:
        return 1, "", "timeout"
    return proc.returncode, proc.stdout, proc.stderr


def find_gcc():
    """the gcc that preprocesses for GNU as: the cross one, or the host's
    if it builds for AArch64"""
    for cand in ("aarch64-linux-gnu-gcc", "aarch64-unknown-linux-gnu-gcc", "gcc"):
        code, out, _ = run([cand, "-dumpmachine"])
        if code == 0 and out.strip().startswith("aarch64"):
            return cand
    sys.exit("no gcc that builds for AArch64: the GNU side of the comparison needs one")


def parse(path):
    """sections, symbols and relocations of an ELF64 relocatable object"""
    d = open(path, "rb").read()
    shoff, = struct.unpack_from("<Q", d, 40)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", d, 58)
    shs = [struct.unpack_from("<IIQQQQIIQQ", d, shoff + i * shentsize) for i in range(shnum)]
    names_off = shs[shstrndx][4]

    def cstr(off, base):
        end = d.index(b"\0", base + off)
        return d[base + off:end].decode("latin1")

    secs = [dict(name=cstr(sh[0], names_off), type=sh[1], flags=sh[2], addr=sh[3], off=sh[4],
                 size=sh[5], link=sh[6], info=sh[7], align=sh[8]) for sh in shs]
    syms = []
    for s in secs:
        if s["type"] == 2:                      # SHT_SYMTAB
            strs = secs[s["link"]]["off"]
            for k in range(s["size"] // 24):
                name, info, _, shndx, value, size = struct.unpack_from("<IBBHQQ", d, s["off"] + k * 24)
                syms.append((cstr(name, strs) if name else "", info, shndx, value, size))
    relas = []
    for s in secs:
        if s["type"] == 4:                      # SHT_RELA
            for k in range(s["size"] // 24):
                off, info, addend = struct.unpack_from("<QQq", d, s["off"] + k * 24)
                sym = syms[info >> 32]
                # a relocation against a section's own symbol names the section
                name = secs[sym[2]]["name"] if (sym[1] & 0xF) == 3 else sym[0]
                relas.append((secs[s["info"]]["name"], off, info & 0xFFFFFFFF, name, addend))
    return d, secs, syms, relas


def differences(gnu, mcc):
    """what differs between the two objects, in words; empty when nothing does"""
    da, sa, ya, ra = parse(gnu)
    db, sb, yb, rb = parse(mcc)
    problems = []
    if [s["name"] for s in sa] != [s["name"] for s in sb]:
        problems.append("sections: GNU as %s, mcc %s" % ([s["name"] for s in sa], [s["name"] for s in sb]))
    for x, y in zip(sa, sb):
        for k in ("type", "flags", "align", "size", "link", "info"):
            if x[k] != y[k]:
                problems.append("section %s: %s %d (GNU as) vs %d (mcc)" % (x["name"], k, x[k], y[k]))
        if x["type"] != 8:                      # SHT_NOBITS has no bytes
            ba = da[x["off"]:x["off"] + x["size"]]
            bb = db[y["off"]:y["off"] + y["size"]]
            for i in range(min(len(ba), len(bb))):
                if ba[i] != bb[i]:
                    problems.append("section %s: bytes differ at 0x%x: %s (GNU as) vs %s (mcc)" % (
                        x["name"], i, ba[i:i + 8].hex(), bb[i:i + 8].hex()))
                    break
    if ya != yb:
        only_gnu = [s for s in ya if s not in yb]
        only_mcc = [s for s in yb if s not in ya]
        if only_gnu or only_mcc:
            problems.append("symbols: only GNU as %s, only mcc %s" % (only_gnu[:6], only_mcc[:6]))
        else:
            problems.append("symbols: the same in another order: GNU as %s, mcc %s" % (ya[:8], yb[:8]))
    for i in range(max(len(ra), len(rb))):
        p = ra[i] if i < len(ra) else None
        q = rb[i] if i < len(rb) else None
        if p != q:
            problems.append("relocation %d: GNU as %s, mcc %s" % (i, p, q))
            break
    return problems


class Case:
    def __init__(self, name, path, flags):
        self.name = name
        self.path = path
        self.flags = flags


def probe_cases(workdir):
    """every record of probes.txt as a file of its own: each begins with
    the sections as a new file does"""
    d = os.path.join(workdir, "probes")
    os.makedirs(os.path.join(d, "inc"))
    with open(os.path.join(d, "inc", "eight.bin"), "wb") as f:
        f.write(bytes(range(8)))
    text = open(os.path.join(ASM_DIR, "probes.txt")).read()
    cases = []
    for m in re.finditer(r"^=== ([^\n]*)\n(.*?)(?=^=== |\Z)", text, re.S | re.M):
        path = os.path.join(d, "p%03d.S" % len(cases))
        with open(path, "w") as f:
            f.write(m.group(2))
        cases.append(Case(m.group(1), path, ["-I" + d]))
    if not cases:
        sys.exit("tests/asm/probes.txt holds no record")
    return cases


def malix_cases(workdir):
    """Malix's own files; the initrd file includes a tar, which the test
    supplies in place of the build's"""
    cases = []
    inc = os.path.join(workdir, "malix")
    os.makedirs(inc)
    with open(os.path.join(inc, "initrd.tar"), "wb") as f:
        f.write(bytes(range(256)) * 64)
    for name, path, flags in MALIX_FILES + [("initrd", "kernel/initrd.S", ["-I" + inc])]:
        cases.append(Case(name, path, flags + ["-Iinclude", "-Ikernel/include"]))
    return cases


def check(case, gcc, mcc, outdir, index):
    """both objects of one case, in the test's directory; None when they are
    the same bytes, else what differs"""
    stem = os.path.join(outdir, "obj%03d" % index)
    gnu_obj, mcc_obj = stem + ".gnu.o", stem + ".mcc.o"
    code, _, err = run([gcc, "-c"] + case.flags + [case.path, "-o", gnu_obj])
    if code != 0:
        return "GNU as did not assemble it:\n" + err.strip()
    code, out, err = run([mcc, "-c"] + case.flags + [case.path, "-o", mcc_obj])
    if code != 0 or not os.path.exists(mcc_obj):
        return "mcc did not assemble it:\n" + (out + err).strip()
    if open(gnu_obj, "rb").read() == open(mcc_obj, "rb").read():
        return None
    lines = differences(gnu_obj, mcc_obj)
    if not lines:
        lines = ["the same sections, symbols and relocations; the files differ in their layout"]
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mcc", default="build/mcc-host", help="path of the mcc binary under test")
    ap.add_argument("--filter", default=None,
                    help="only the cases whose name contains this substring")
    ap.add_argument("--keep", action="store_true", help="keep the temporary directory")
    args = ap.parse_args()

    gcc = find_gcc()
    workdir = tempfile.mkdtemp(prefix="malix-test-as-")
    try:
        cases = probe_cases(workdir)
        for path in sorted(glob.glob(os.path.join(ASM_DIR, "*.S"))):
            name = os.path.basename(path)
            cases.append(Case(name, path, ["-I" + ASM_DIR] + FILE_FLAGS.get(name, [])))
        cases += malix_cases(workdir)
        if args.filter:
            cases = [c for c in cases if args.filter in c.name]

        print("[test-as] mcc under test: %s; GNU side: %s" % (args.mcc, gcc))
        print("[test-as] %d files to assemble both ways" % len(cases))
        outdir = os.path.join(workdir, "out")
        os.makedirs(outdir)
        nfail = 0
        for index, case in enumerate(cases):
            problem = check(case, gcc, args.mcc, outdir, index)
            if problem is None:
                print("[pass] %s" % case.name)
            else:
                nfail += 1
                print("[FAIL] %s (%s %s)\n%s" % (case.name, case.path, " ".join(case.flags), problem))
        sys.stdout.flush()
        print("[test-as] summary: %d pass, %d fail" % (len(cases) - nfail, nfail))
        return 1 if nfail else 0
    finally:
        if args.keep:
            print("kept %s" % workdir)
        else:
            shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
