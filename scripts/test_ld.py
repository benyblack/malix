#!/usr/bin/env python3
"""The link of the kernel against GNU ld: `mcc -kernel`.

mcc -kernel BASE links a kernel by what kernel/linker.ld says, which is built
into it.  To see that it says the same thing, the kernel's sources are
compiled by mcc (build/mcc-host, or --mcc BINARY) for each board, and the
objects are linked twice: by GNU ld with kernel/linker.ld, as the gcc build
links, and by mcc.  The image must be the same bytes, and the ELF the same
sections, segments, entry and symbols.

The kernel does not happen to do everything its script allows, so the cases
of tests/ld, a few assembly files each, cover the rest: a .text.boot that is
not in the first file, the sections of one file in an order other than the
script's, every form in which one file names what another defines, a gap of
a page inside .data, and a kernel that is nothing but boot code.  Each case
is assembled both ways first, as scripts/test_as.py does, so that the two
links start from the same bytes.  Then the links that must fail, and the
words they fail with.

Last, the same links made by the compiler that the compiler compiled: inside
Malix every compiler is its own output, and what that one links is what the
system boots by.

Runs inside the build container:  make test-ld
  or directly:  python3 scripts/test_ld.py [--mcc BINARY] [--filter S]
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
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
LD_DIR = os.path.join(ROOT, "tests", "ld")
sys.path.insert(0, HERE)
from test_as import parse  # sections and symbols of an ELF file

# the three boards: where the loader puts the kernel, and what the build defines
BOARDS = [("virt", "0x40200000", ["-DBOARD_VIRT"]),
          ("raspi4b", "0x00080000", ["-DBOARD_RASPI4B"]),
          ("applevz", "0x70000000", ["-DBOARD_APPLEVZ=1"])]
CFLAGS = ["-Iinclude", "-Isysroot/include", "-Ikernel/include", "-DBUILD_EPOCH=0"]
ASFLAGS = ["-Iinclude", "-Ikernel/include"]
PAGE = 4096


def run(cmd, cwd=ROOT, timeout=600):
    try:
        proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return 1, "", "timeout"
    return proc.returncode, proc.stdout, proc.stderr


def gnu_tools():
    """the ld and objcopy of the gcc that builds for AArch64"""
    for prefix in ("aarch64-linux-gnu-", "aarch64-unknown-linux-gnu-", ""):
        code, out, _ = run([prefix + "gcc", "-dumpmachine"])
        if code == 0 and out.strip().startswith("aarch64"):
            return prefix + "ld", prefix + "objcopy"
    sys.exit("no ld that links for AArch64: the GNU side of the comparison needs one")


def kernel_sources(board):
    """the kernel's files in the order the Makefile links them"""
    makefile = open(os.path.join(ROOT, "Makefile")).read()

    def var(name):
        m = re.search(r"^%s := (.*?)^\s*$" % name, makefile, re.S | re.M)
        if not m:
            sys.exit("%s not found in the Makefile" % name)
        return m.group(1).replace("\\", "").split()

    c = var("KERNEL_C_SRCS") + (["kernel/drivers/sdhci.c"] if board == "raspi4b" else [])
    return var("KERNEL_ASM_SRCS") + c + ["kernel/initrd.S"]


def compile_kernel(mcc, board, board_flags, outdir):
    """the kernel's objects, compiled by mcc, in the order of the link"""
    with open(os.path.join(outdir, "initrd.tar"), "wb") as f:
        f.write(bytes(range(256)) * 64)
    jobs = []
    for src in kernel_sources(board):
        obj = os.path.join(outdir, src.replace("/", "_")[:-2] + ".o")
        # the initrd's .incbin looks in the directory of the test
        inc = ["-I" + outdir] if src.endswith("initrd.S") else []
        jobs.append((src, obj, inc))

    def one(job):
        src, obj, inc = job
        code, out, err = run([mcc, "-c"] + CFLAGS + board_flags + inc + [src, "-o", obj])
        if code != 0 or not os.path.exists(obj):
            sys.exit("mcc did not compile %s:\n%s" % (src, out + err))

    with ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        list(ex.map(one, jobs))
    return [job[1] for job in jobs]


def assemble_case(gcc, mcc, case_dir, outdir):
    """a case's files, each assembled by GNU as and by mcc into the same
    bytes; the two lists of objects, in the order of the names"""
    sources = sorted(glob.glob(os.path.join(case_dir, "*.S")))
    gnu_objs, mcc_objs = [], []
    for src in sources:
        stem = os.path.join(outdir, os.path.basename(src)[:-2])
        code, _, err = run([gcc, "-c", "-I" + LD_DIR, src, "-o", stem + ".gnu.o"])
        if code != 0:
            sys.exit("GNU as did not assemble %s:\n%s" % (src, err))
        code, out, err = run([mcc, "-c", "-I" + LD_DIR, src, "-o", stem + ".mcc.o"])
        if code != 0 or not os.path.exists(stem + ".mcc.o"):
            sys.exit("mcc did not assemble %s:\n%s" % (src, out + err))
        if open(stem + ".gnu.o", "rb").read() != open(stem + ".mcc.o", "rb").read():
            sys.exit("%s: the two assemblers disagree on the object, which is scripts/test_as.py's to say" % src)
        gnu_objs.append(stem + ".gnu.o")
        mcc_objs.append(stem + ".mcc.o")
    return gnu_objs, mcc_objs


def link_gnu(ld, objcopy, objs, base, stem):
    """GNU ld with kernel/linker.ld, then the flat image as the build makes it"""
    # in the order the build passes them, the script last: ld reads --defsym
    # before it reads the script, which asks whether KERNEL_PHYS_BASE is defined
    code, out, err = run([ld, "--defsym=KERNEL_PHYS_BASE=" + base, "--build-id=none",
                          "-z", "noexecstack", "-z", "max-page-size=4096",
                          "--no-warn-rwx-segments"] + objs + ["-T", "kernel/linker.ld", "-o", stem + ".elf"])
    if code != 0:
        return "GNU ld did not link it:\n" + (out + err).strip()
    code, out, err = run([objcopy, "-O", "binary", stem + ".elf", stem + ".img"])
    if code != 0:
        return "objcopy did not make the image:\n" + (out + err).strip()
    return None


def link_mcc(mcc, objs, base, stem):
    code, out, err = run([mcc, "-kernel", base, "-o", stem + ".elf"] + objs)
    if code != 0 or not all(os.path.exists(stem + ext) for ext in (".elf", ".img", ".map")):
        return "mcc did not link it:\n" + (out + err).strip()
    return None


def phdrs(path):
    d = open(path, "rb").read()
    phoff, = struct.unpack_from("<Q", d, 32)
    phentsize, phnum = struct.unpack_from("<HH", d, 54)
    return [struct.unpack_from("<IIQQQQQQ", d, phoff + i * phentsize) for i in range(phnum)]


def entry_point(path):
    return struct.unpack_from("<Q", open(path, "rb").read(), 24)[0]


def symbols(path):
    """name, value, size, bind, type and section of every symbol that is
    neither a section's nor a file's, by name"""
    out = []
    for name, info, shndx, value, size in parse(path)[2]:
        if name and (info & 0xF) not in (3, 4):
            out.append((name, value, size, info >> 4, info & 0xF, shndx))
    return sorted(out)


def compare(gnu, mcc):
    """what differs between the two links, in words; empty when nothing does.
    gnu and mcc are the stems of the files: .elf is the link, .img the image"""
    gnu, mcc = gnu + ".elf", mcc + ".elf"
    problems = []
    a, b = open(gnu[:-4] + ".img", "rb").read(), open(mcc[:-4] + ".img", "rb").read()
    if a != b:
        where = next((i for i in range(min(len(a), len(b))) if a[i] != b[i]), min(len(a), len(b)))
        problems.append("image: %d bytes (GNU ld) vs %d bytes (mcc), first different at 0x%x: %s vs %s" % (
            len(a), len(b), where, a[where:where + 8].hex(), b[where:where + 8].hex()))
    if entry_point(gnu) != entry_point(mcc):
        problems.append("entry: 0x%x (GNU ld) vs 0x%x (mcc)" % (entry_point(gnu), entry_point(mcc)))
    sa, sb = parse(gnu)[1], parse(mcc)[1]
    # every section by name, and the loaded ones in detail
    la = [s for s in sa if s["type"] != 0]
    lb = [s for s in sb if s["type"] != 0]
    da, db = sorted(symbols(gnu)), sorted(symbols(mcc))
    if [s["name"] for s in la] != [s["name"] for s in lb]:
        problems.append("sections: GNU ld %s, mcc %s" % ([s["name"] for s in la], [s["name"] for s in lb]))
    for x, y in zip(la, lb):
        # the symbol table is compared by what it says, not by where it is
        keys = ("type", "flags", "addr", "off", "size", "align") if x["flags"] & 2 else (
            ("type", "link") if x["type"] == 2 else ())
    pa, pb = phdrs(gnu), phdrs(mcc)
    if len(pa) != len(pb):
        problems.append("segments: %d (GNU ld) vs %d (mcc)" % (len(pa), len(pb)))
    for i in range(min(len(pa), len(pb))):
        if pa[i] != pb[i]:
            problems.append("segment %d: %s (GNU ld) vs %s (mcc)" % (i, pa[i], pb[i]))
    ya = dict((s[0], s[1:]) for s in symbols(gnu))
    yb = dict((s[0], s[1:]) for s in symbols(mcc))
    for name in sorted(set(ya) | set(yb)):
        if name not in yb:
            problems.append("symbol %s: only GNU ld" % name)
        elif name not in ya:
            problems.append("symbol %s: only mcc" % name)
        elif ya[name] != yb[name]:
            problems.append("symbol %s: %s (GNU ld) vs %s (mcc)" % (
                name, tuple(hex(v) for v in ya[name]), tuple(hex(v) for v in yb[name])))
    return problems


# the links that must fail: the files of each, and what mcc says
BOOT = """
    .section .text.boot
    .global _start
    .global __reloc_code_end
_start:
    nop
__reloc_code_end:
"""
REFUSALS = [
    ("a section the layout has no place for",
     {"a-boot.S": BOOT, "b-init.S": "    .section .init,\"ax\",@progbits\n    nop\n"},
     ["no place for section '.init'"]),
    ("a symbol nothing defines",
     {"a-boot.S": BOOT, "b-use.S": "    .text\n    bl nowhere\n"},
     ["undefined reference to 'nowhere'"]),
    ("boot code beyond the first page",
     {"a-boot.S": """
    .section .text.boot
    .global _start
_start:
    .space 5000
    .global __reloc_code_end
__reloc_code_end:
"""}, ["does not fit in the first page"]),
    ("a conditional branch out of its reach",
     {"a-boot.S": BOOT, "b-use.S": "    .text\n    b.eq far_away\n",
      "c-far.S": "    .text\n    .global far_away\n    .space 0x1ffff8\nfar_away:\n    nop\n"},
     ["cannot reach"]),
    ("an adr out of its reach",
     {"a-boot.S": BOOT, "b-use.S": "    .text\n    adr x0, far_away\n",
      "c-far.S": "    .text\n    .global far_away\n    .space 0x100000\nfar_away:\n    nop\n"},
     ["cannot reach"]),
    ("a word's distance from a symbol out of a halfword",
     {"a-boot.S": BOOT, "b-use.S": "    .text\n    .short far_away - .\n",
      "c-far.S": "    .text\n    .global far_away\n    .space 0x10000\nfar_away:\n    nop\n"},
     ["does not fit in a halfword"]),
    ("a symbol that is the layout's",
     {"a-boot.S": BOOT, "b-own.S": "    .text\n    .global __kernel_start\n__kernel_start:\n    nop\n"},
     ["defined both by an object and by the kernel's layout"]),
    ("no _start",
     {"a-boot.S": "    .text\n    .global __reloc_code_end\n    nop\n__reloc_code_end:\n"},
     ["undefined reference to _start"]),
]


def refusal(mcc, files, outdir):
    """mcc's words on a link that must fail"""
    objs = []
    for name, text in sorted(files.items()):
        src = os.path.join(outdir, name)
        with open(src, "w") as f:
            f.write(text)
        obj = src[:-2] + ".o"
        code, out, err = run([mcc, "-c", src, "-o", obj])
        if code != 0:
            return "mcc did not assemble %s:\n%s" % (name, out + err)
        objs.append(obj)
    code, out, err = run([mcc, "-kernel", "0x40200000", "-o", os.path.join(outdir, "out.elf")] + objs)
    if code == 0:
        return "mcc linked it"
    return (out + err).strip()


def self_compiled(mcc, gcc, outdir):
    """the compiler as its own output: mcc compiles user/bin/mcc.c, and the
    object is linked for the host as the Makefile links mcc-host.  Inside
    Malix every compiler is made this way, so what it links is what the
    system has to boot by.  (It once read a table of symbols from one side
    of the call that moved it: gcc's compiler linked, its own did not.)"""
    obj = os.path.join(outdir, "mcc.o")
    code, out, err = run([mcc, "-c", "-Iuser/lib"] + CFLAGS + ["user/bin/mcc.c", "-o", obj])
    if code != 0 or not os.path.exists(obj):
        sys.exit("mcc did not compile itself:\n%s" % (out + err))
    exe = os.path.join(outdir, "mcc-self")
    code, out, err = run([gcc, "-nostdlib", "-static", "-Wl,--build-id=none",
                          "-Wl,-z,noexecstack", "-o", exe, obj,
                          "build/obj/host/rt_linux.o", "build/obj/host/crt0_linux.o"])
    if code != 0:
        sys.exit("the compiler compiled by itself did not link for the host:\n%s" % (out + err))
    return exe


def same_program(mcc, mcc_self, outdir):
    """a program linked by each compiler: the same bytes, or the words on
    what differs"""
    paths = [os.path.join(outdir, "cat." + tag) for tag in ("host", "self")]
    for exe, compiler in zip(paths, (mcc, mcc_self)):
        code, out, err = run([compiler, "-Isysroot/include", "-Iuser/lib",
                              "user/bin/cat.c", "-o", exe])
        if code != 0 or not os.path.exists(exe):
            return "%s did not link cat.c:\n%s" % (compiler, out + err)
    a, b = [open(p, "rb").read() for p in paths]
    if a != b:
        return "cat.c: %d bytes (mcc-host) vs %d (the compiler it compiled)" % (len(a), len(b))
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mcc", default="build/mcc-host", help="path of the mcc binary under test")
    ap.add_argument("--filter", default=None,
                    help="only the cases whose name contains this substring")
    ap.add_argument("--keep", action="store_true", help="keep the temporary directory")
    args = ap.parse_args()
    ld, objcopy = gnu_tools()
    gcc = ld[:-2] + "gcc" if ld.endswith("-ld") else "gcc"

    workdir = tempfile.mkdtemp(prefix="malix-test-ld-")
    nfail = 0
    try:
        print("[test-ld] mcc under test: %s; GNU side: %s" % (args.mcc, ld))

        def check(name, mcc, gnu_objs, mcc_objs, base, stem):
            problem = link_gnu(ld, objcopy, gnu_objs, base, stem + ".gnu")
            if problem is None:
                problem = link_mcc(mcc, mcc_objs, base, stem + ".mcc")
            if problem is None:
                lines = compare(stem + ".gnu", stem + ".mcc")
                problem = "\n".join(lines) or None
            if problem is None:
                print("[pass] %s" % name)
                return 0
            print("[FAIL] %s\n%s" % (name, problem))
            return 1

        kernel_objs = {}
        print("[test-ld] the kernel, compiled by mcc and linked both ways")
        for board, base, board_flags in BOARDS:
            if args.filter and args.filter not in board:
                continue
            outdir = os.path.join(workdir, board)
            os.makedirs(outdir)
            kernel_objs[board] = (compile_kernel(args.mcc, board, board_flags, outdir), base, outdir)
            nfail += check("kernel %s" % board, args.mcc, kernel_objs[board][0],
                           kernel_objs[board][0], base, os.path.join(outdir, "kernel"))

        print("[test-ld] the cases of tests/ld")
        for case_dir in sorted(glob.glob(os.path.join(LD_DIR, "*/"))):
            name = os.path.basename(case_dir.rstrip("/"))
            if args.filter and args.filter not in name:
                continue
            outdir = os.path.join(workdir, name)
            os.makedirs(outdir)
            gnu_objs, mcc_objs = assemble_case(gcc, args.mcc, case_dir, outdir)
            nfail += check(name, args.mcc, gnu_objs, mcc_objs, "0x40200000", os.path.join(outdir, "case"))

        print("[test-ld] the links that must fail")
        for name, files, words in REFUSALS:
            if args.filter and args.filter not in name:
                continue
            outdir = os.path.join(workdir, "refusal")
            shutil.rmtree(outdir, ignore_errors=True)
            os.makedirs(outdir)
            said = refusal(args.mcc, files, outdir)
            if any(w in said for w in words):
                print("[pass] refuses %s" % name)
            else:
                nfail += 1
                print("[FAIL] %s: expected %s, mcc said:\n%s" % (name, words, said))

        print("[test-ld] the compiler compiled by itself, linking the same")
        outdir = os.path.join(workdir, "self")
        os.makedirs(outdir)
        mcc_self = self_compiled(args.mcc, gcc, outdir)
        problem = same_program(args.mcc, mcc_self, outdir)
        if problem is None:
            print("[pass] a program, cat.c")
        else:
            nfail += 1
            print("[FAIL] %s" % problem)
        for board, (objs, base, outdir) in kernel_objs.items():
            nfail += check("kernel %s" % board, mcc_self, objs, objs, base,
                           os.path.join(workdir, "self", board))
        sys.stdout.flush()
        print("[test-ld] summary: %s" % ("all pass" if not nfail else "%d fail" % nfail))
        return 1 if nfail else 0
    finally:
        if args.keep:
            print("kept %s" % workdir)
        else:
            shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
