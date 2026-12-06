#!/usr/bin/env python3
"""Differential test of Malix's make against GNU make.

user/bin/make.c is built by gcc and by mcc (build/mcc-host, or --mcc
BINARY), each linked with the host runtime, tools/mcc-host/rt_linux.c,
into a native Linux binary.  Every case is then played out three times in a
tree of its own: by GNU make, by the build of gcc, and by the build of
mcc.  A case is a set of files and a list of shell steps in which $M is the
make under test; what each run printed, on either stream, the status of
every step, and the files left in the tree, their bytes and their modes,
must be the same all three times.  What GNU make has a shell for and this
make refuses is checked in this make alone, by the words and the status.

Runs inside the build container:  make test-make
  or directly:  python3 scripts/test_make.py [--mcc BINARY] [--filter S]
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


def run(cmd, cwd=ROOT):
    proc = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=120)
    return proc.returncode, proc.stdout, proc.stderr


def build(workdir, mcc):
    """make as a native binary, by gcc and by mcc; the two paths"""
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
    for who in ("gcc", "mcc"):
        obj = os.path.join(workdir, "make.%s.o" % who)
        if who == "gcc":
            code, _, err = run(["gcc", "-c"] + GCC_CFLAGS + INC + ["user/bin/make.c", "-o", obj])
        else:
            code, out, err = run([mcc, "-c"] + INC + ["user/bin/make.c", "-o", obj])
            err = out + err
        if code:
            sys.exit("make.c does not build with %s:\n%s" % (who, err))
        path = os.path.join(workdir, "make.%s" % who)
        code, _, err = run(LINKFLAGS + [crt, obj, rt, "-o", path])
        if code:
            sys.exit("make does not link (%s):\n%s" % (who, err))
        bins[who] = path
    return bins, crt, rt


def mk(text):
    """a makefile from text whose recipe lines begin with a |: a tab of its
    own is easily lost on the way into a string"""
    return "".join("\t" + line[1:] + "\n" if line.startswith("|") else line + "\n"
                   for line in text.splitlines()) + "\n"


class Case:
    """files to lay out, modes to give some of them, and the steps to run"""

    def __init__(self, name, files, steps, extra=()):
        self.name = name
        self.files = files
        self.steps = steps
        self.extra = extra     # files that are not text, with the mode they get


class Refusal:
    """a makefile this make is to refuse: the words on stderr, and the status"""

    def __init__(self, name, files, args, stderr, status=2):
        self.name = name
        self.files = files
        self.args = args
        self.stderr = stderr
        self.status = status


def tree_listing(tree):
    """every file of the tree with its mode, and its bytes by a digest"""
    out = []
    for dirpath, dirnames, filenames in os.walk(tree):
        dirnames.sort()
        names = sorted(dirnames + filenames)
        for name in names:
            path = os.path.join(dirpath, name)
            rel = os.path.relpath(path, tree)
            st = os.lstat(path)
            if stat.S_ISDIR(st.st_mode):
                out.append("d %o %s" % (stat.S_IMODE(st.st_mode), rel))
            else:
                data = open(path, "rb").read()
                out.append("f %o %s %d %s" % (stat.S_IMODE(st.st_mode), rel, len(data),
                                              hashlib.md5(data).hexdigest()))
    return out


def lay_out(tree, files, modes, extra=()):
    shutil.rmtree(tree, ignore_errors=True)
    os.makedirs(tree)
    for path, content in files.items():
        full = os.path.join(tree, path)
        os.makedirs(os.path.dirname(full) or tree, exist_ok=True)
        with open(full, "wb") as f:
            f.write(content.encode() if isinstance(content, str) else content)
    for path, mode in modes:
        os.chmod(os.path.join(tree, path), mode)
    for path, content, mode in extra:
        full = os.path.join(tree, path)
        with open(full, "wb") as f:
            f.write(content)
        os.chmod(full, mode)


def play(case, make, tree):
    """the case played out by MAKE in a tree of its own: what came of every
    step, and what the tree holds at the end"""
    lay_out(tree, case.files, (), case.extra)
    env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "HOME": tree, "M": make}
    lines = []
    for step in case.steps:
        lines.append("== " + step)
        proc = subprocess.run(["sh", "-c", step], cwd=tree, env=env, capture_output=True,
                              text=True, timeout=60)
        lines.append("rc=%d" % proc.returncode)
        lines += ["out " + line for line in proc.stdout.splitlines()]
        lines += ["err " + line for line in proc.stderr.splitlines()]
        time.sleep(0.01)
    lines += tree_listing(tree)
    return [line.replace(tree, "%T") for line in lines]


def build_crash(workdir, crt, rt):
    """a program that kills itself with the signal named, for a recipe whose
    program dies of a signal.  The container has no libc: it is a program
    of Malix's, on the host runtime, built by gcc"""
    src = os.path.join(workdir, "crash.c")
    binary = os.path.join(workdir, "crash")
    obj = os.path.join(workdir, "crash.o")
    with open(src, "w") as f:
        f.write('#include "ulibc.h"\n\n'
                "int main(int argc, char **argv) {\n"
                "    (void)argc;\n"
                "    kill(getpid(), atoi(argv[1]));\n"
                "    return 0;\n"
                "}\n")
    code, _, err = run(["gcc", "-c"] + GCC_CFLAGS + INC + [src, "-o", obj])
    if code:
        sys.exit("the signal helper does not build:\n" + err)
    code, _, err = run(LINKFLAGS + [crt, obj, rt, "-o", binary])
    if code:
        sys.exit("the signal helper does not link:\n" + err)
    return open(binary, "rb").read()


SHOW = "show: ; @echo \"A=[$(A)] B=[$(B)] C=[$(C)] D=[$(D)] E=[$(E)] G=[$(G)] H=[$(H)]\"\n"

# the lines of a makefile as make reads them: comments, a # kept by a
# backslash, a value over the ends of its lines, a tab before an assignment
# outside any rule, a recipe over the ends of its lines, blank and comment
# lines inside a recipe, and a recipe on the rule's own line
READ = "\n".join([
    "# a comment at the top",
    "A = 1   ",
    "B = 2 # a comment",
    "C = a \\",
    "     b \\",
    "     c",
    "D = x \\# y",
    "\tE = after a tab, outside any rule",
    "all: A B",
    "\t@echo one \\",
    "    two",
    "\t# a tab and a hash: a recipe line",
    "\t@echo c = d ; e",
    "   ",
    "# between recipes",
    "\t@echo last",
    "F: ; @echo inline",
    "G = 3",
    "\tH = tab after an assignment",
]) + "\n"
CRLF = READ.replace("\n", "\r\n").encode()

CASES = [
    Case("a makefile read, with CRLF endings: comments, breaks, tabs, and a recipe's blank lines",
         {"crlf.mk": CRLF, "show.mk": SHOW},
         ['$M -f crlf.mk -f show.mk all F show',
          '$M -s -f crlf.mk -f show.mk all F show',
          '$M -f crlf.mk -f show.mk A B C D E G H']),
    Case("the same makefile with plain endings",
         {"plain.mk": READ, "show.mk": SHOW},
         ['$M -f plain.mk -f show.mk all F show',
          '$M -n -f plain.mk -f show.mk all F']),
    Case("variables, the operators and the functions",
         {"vars.mk": """\
A = one
B := $(A) two
A = changed
C ?= x
C ?= y
D += first
D += second
E = a b  c
F = $(E) $(A)
$(info A=[$A] B=[$B] C=[$C] D=[$D] F=[$F])
$(info subst=$(subst o,0,foo bo) patsubst=$(patsubst %.c,%.o,a.c b.h c.c) strip=[$(strip   x   y  )])
$(info filter=$(filter %.c,a.c b.o c.c) filterout=$(filter-out %.c,a.c b.o c.c) sort=$(sort c a b a))
$(info word=$(word 2,alpha beta gamma) words=$(words a b c) firstword=$(firstword x y) lastword=$(lastword x y) wordlist=$(wordlist 2,3,a b c d))
$(info dir=$(dir a/b/c.c x.c /y) notdir=$(notdir a/b/c.c x.c /y) suffix=$(suffix a.c b.o x a.b/c) basename=$(basename a/b.c x.o))
$(info addsuffix=$(addsuffix .o,a b) addprefix=$(addprefix dir/,a b) join=$(join a b,.c .o .h))
$(info findstring=$(findstring a,abc)$(findstring q,abc) if=$(if a,yes,no) $(if ,yes,no) $(if a,yes) and=$(and a,b,c)$(and a,,c) or=$(or ,,c)$(or ,,))
$(info subref=$(E:a.o=b c) $(E:%.c=%.o) dollar=$$home brace=${A} single=$Ax)
$(info foreach=[$(foreach v,a b c,<$(v)>)] wildcard=[$(wildcard *.in)] abspath=[$(abspath ./x/../y)])
$(info empty=[$(nosuchvar)] nested=[$(subst n,m,none)] outwild=[$(wildcard out/*.txt *.no)] onename=[$(wildcard a.in no.in)])
__end__: ; @echo made
""", "a.in": "", "b.in": "", "zz.in": "", "out/o1.txt": "", "out/o2.txt": ""},
         ['$M -q -f vars.mk', '$M -f vars.mk']),
    Case("recursive and simple variables, and +=",
         {"flavours.mk": """\
A = $(B)
B := $(C) b
C = c
R = a
R += b
S := a
S += b
T = $(R)
T += $(S)
U := $(R)
U += $(S)
V =
V += later
W := $(V) [$(V)]
   SPACED   =   value with  spaces inside
TRAIL = a
$(info A=[$A] B=[$B] R=[$R] S=[$S] T=[$T] U=[$U] V=[$V] W=[$W])
$(info SPACED=[$SPACED] TRAIL=[$TRAIL])
__end__: ; @echo made
"""},
         ['$M -q -f flavours.mk']),
    Case("a variable of the command line stands over the makefile's",
         {"cmdline.mk": """\
X = file
Y = $(X)
X += more
Z ?= asked
$(info X=[$X] Y=[$Y] Z=[$Z])
__end__: ; @echo made
"""},
         ['$M -q -f cmdline.mk X=cmd', '$M -q -f cmdline.mk']),
    Case("warning tells of its line, and stops nothing",
         {"warn.mk": """\
A := 1
$(info parsed A)
B := $(info nested) 2
$(warning a warning)
$(info B=[$B])
__end__: ; @echo made
"""},
         ['$M -q -f warn.mk']),
    Case("error stops make",
         {"err.mk": """\
A := 1
$(error stop here)
$(info never printed)
__end__: ; @echo made
"""},
         ['$M -q -f err.mk']),
    Case("a variable that reads itself",
         {"loop.mk": """\
X = $(X)
$(info before)
$(info $(X))
$(info after)
__end__: ; @echo made
"""},
         ['$M -q -f loop.mk']),
    Case("two variables that read each other",
         {"loop2.mk": """\
X = $(Y)
Y = $(X)
A := $(X)
__end__: ; @echo made
"""},
         ['$M -q -f loop2.mk']),

    # ---- rules, and the making of files
    Case("a chain of copies: dry run, build, nothing to do, a source touched",
         {"mk": mk("""\
all: c
b: a
|\tcp a b
c: b
|\tcp b c
"""), "a": "base\n"},
         ['$M -n -f mk', '$M -f mk', '$M -f mk', 'echo more >> a; $M -f mk', '$M -B -f mk']),
    Case("several rules for one target: what ^ and < come to, and a recipe overriding another",
         {"mk": mk("""\
a: x
a: y
|\t@echo "1: ^=[$^] lt=[$<] q=[$?] +=[$+]"
b: y ; @echo "2: ^=[$^] lt=[$<]"
b: x
|\t@echo "3: ^=[$^] lt=[$<]"
c: x
|\t@echo 4-ran
c: x
|\t@echo "5: dup ^=[$^] x"
.PHONY: a b c
all: a b c
"""), "x": "", "y": "", "z": ""},
         ['$M -f mk all', '$M -s -f mk a']),
    Case("a pattern rule against a target in a directory",
         {"mk": mk("""\
%.o: %.c
|\t@echo "stem=[$*] lt=[$<] hat=[$@] D=[$(@D)] F=[$(@F)]"
out/all: out/foo.o out/bar.o
|\t@echo made $^
.PHONY: out/all
"""), "out/foo.c": "", "out/bar.c": ""},
         ['$M -f mk out/all']),
    Case("of two pattern rules that fit, the one with the shortest stem",
         {"mk": mk("""\
%.o: %.c
|\t@echo "short [$*]"
foo.%: foo.%.c
|\t@echo "long [$*]"
all: bar.o foo.o
.PHONY: all
"""),
          "mk2": mk("""\
%.out: %.in
|\t@echo "two [$*]"
%: %.in
|\t@echo "one [$*]"
all: a.out
.PHONY: all
"""),
          "foo.c": "", "bar.c": "", "a.in": "", "b.in": ""},
         ['$M -s -f mk all', '$M -s -f mk2 all']),
    Case("a pattern rule with a rule that only adds a prerequisite, as the programs of the build link",
         {"mk": mk("""\
OUT := out
$(OUT)/bin/%: $(OUT)/lib/start.o $(OUT)/obj/%.o $(OUT)/lib/lib.o
|\t@echo "link $@ with $^ first=$<"
$(OUT)/obj/gui.o: $(OUT)/lib/gui.o
$(OUT)/obj/%.o: $(OUT)/../src/%.c
|\t@echo "compile $< to $@"
all: $(OUT)/bin/a $(OUT)/bin/gui
.PHONY: all
"""),
          "out/lib/start.o": "", "out/lib/lib.o": "", "out/lib/gui.o": "",
          "src/a.c": "", "src/b.c": "", "src/gui.c": ""},
         ['$M -f mk all']),
    Case("prerequisites that only order: made first, and not making again",
         {"mk": mk("""\
out/x: src | out
|\t@echo "made $@ from $^ oo=$|"
|\tcp src $@
out:
|\tmkdir -p out
src:
|\tcp origin src
all: out/x
.PHONY: all
"""), "origin": "data\n"},
         ['$M -f mk all', '$M -f mk all', 'touch out; $M -f mk all', 'rm -rf out src; $M -n -f mk all']),
    Case("phony targets, made every time, and named on the command line",
         {"mk": mk("""\
.PHONY: all clean
all: mid ; @echo all
mid: ; @echo mid
clean: ; @echo clean
"""),
          "mk2": mk("""\
.PHONY: real
real: ; @echo real-ran
""")},
         ['$M -s -f mk all clean', '$M -s -f mk all all',
          'touch real; $M -s -f mk2 real; $M -s -f mk2 real']),
    Case("nothing to be done, and up to date",
         {"m4": "t1: x\n.PHONY: t1\n", "m5": "t2: x ; @echo ran\n", "m6": "all: x\n.PHONY: all\n",
          "m7": "all: x y\nx: ; touch x\n.PHONY: all x\n", "m8": "empty:\nall: empty ; @echo all-ran\n",
          "x": ""},
         ['$M -f m4 t1', '$M -f m5 t2', '$M -f m5 t2', '$M -f m5 x', '$M -f m6', 'rm x; $M -f m7',
          '$M -f m8 all', '$M -f m8 empty', '$M -s -f m5 t2', '$M -n -f m5 t2']),
    Case("a recipe that fails: it stops make, or is ignored, or -k goes on",
         {"m9": "t:\n\tcat /no/such/file\n\t@echo after\n",
          "m10": "t:\n\t-cat /no/such/file\n\t@echo after\n",
          "m11": "a:\n\tcat /no/such/file\n\t@echo after-a\nb:\n\t@echo b-ran\n",
          "m7": "all: a\n\t@echo all-ran\na:\n\tcat /no/such/file\nb:\n\t@echo b-ran\nc: a\n\t@echo c-ran\n"},
         ['$M -f m9 t', '$M -f m10 t', '$M -k -f m11 a b', '$M -k -f m7 all c', '$M -f m7 c']),
    Case("under -k the other prerequisites of a target are made all the same",
         {"mk": "all: a b c\na: ; @echo a-made\nb: ; cat /no/such/file\nc: ; @echo c-made\nd: ; @echo d-made\n"
                ".PHONY: all a b c d\n"},
         ['$M -k -f mk all d', '$M -k -n -f mk all']),
    Case("a target no rule makes",
         {"m8": "t: nothere\n\t@echo ran\n", "m8k": "all: nothere\n\t@echo all-ran\n",
          "m22": "ok: ; @echo ok-ran\n"},
         ['$M -f m8 t', '$M -f m8 nothere', '$M -k -f m8k all', '$M -f m22 ok nothere',
          '$M -f m22 nothere ok']),
    Case("dry run: what is printed and the one line that runs",
         {"mk": "all: ; @echo hidden\n\t+touch plusfile\n\t@echo after\n"},
         ['$M -n -f mk all', 'ls plusfile']),
    Case("-q: the status says whether anything is out of date",
         {"mk": "x: ; touch x\ny: x ; touch y\n"},
         ['$M -q -f mk y; echo status $?', '$M -f mk y', '$M -q -f mk y; echo status $?',
          'rm x; $M -q -f mk y; echo status $?']),
    Case("a circular dependency is dropped and said of",
         {"mk": "a: b\n\t@echo a\nb: a\n\t@echo b\n"},
         ['$M -f mk a']),
    Case("a line that names no target and no variable",
         {"m1": "just words here\n", "m8": "X = $(X)\nall: ; @echo $(X)\n"},
         ['$M -f m1', '$M -f m8']),
    Case(".DELETE_ON_ERROR: a file a failed recipe began is taken away",
         {"m1": ".DELETE_ON_ERROR:\nt:\n\ttouch t\n\tcat /no/such/file\n",
          "m2": "t:\n\ttouch t\n\tcat /no/such/file\n"},
         ['$M -f m1 t', 'ls t', '$M -f m2 t', 'ls t']),
    Case("a recipe that names no program",
         {"mk": "t:\n\tnosuchcmdxyz\n"},
         ['$M -f mk t']),
    Case("-C: the directory told of, and -s keeping it quiet",
         {"s1/s2/mk": "x: ; @echo deep\n", "mk": "y: ; @echo here\n"},
         ['$M -C s1/s2 -f mk x', '$M -s -C s1/s2 -f mk x', '$M -C s1 -C s2 -f mk x',
          '$M --no-print-directory -C s1/s2 -f mk x', '$M -C no/such/dir -f mk x']),
    Case("goals: the first, the default named, several named, and variables on the command line",
         {"m1": "first: ; @echo first\nsecond: ; @echo second\n",
          "m2": ".DEFAULT_GOAL := second\nfirst: ; @echo first\nsecond: ; @echo second\n",
          "m3": "x y z: ; @echo \"making $@\"\n.PHONY: x y z\n",
          "m4": "x: ; @echo \"X=[$(X)] Y=[$(Y)]\"\nY = $(X) more\n"},
         ['$M -s -f m1', '$M -s -f m2', '$M -s -f m3 x y', '$M -s -f m4 X=cmd', '$M -s -f m4']),
    Case("the prefixes of a recipe line, with blanks between them",
         {"mk": "all:\n\t-  @cat /no/such/file\n\t@-cat /no/such/file\n\t-@cat /no/such/file\n"
                "\t  -cat /no/such/file\n\t@\n\t-\n\t\n\t@echo end\n"},
         ['$M -f mk all']),
    Case("the automatic variables, as a file is newer or gone",
         {"mk": "out/o1: out/p1 out/p2\n\t@echo \"at=[$@] D=[$(@D)] F=[$(@F)] ltD=[$(<D)] ltF=[$(<F)] "
                "q=[$?] star=[$*]\"\n",
          "out/p1": "one\n", "out/p2": "two\n"},
         ['$M -s -f mk out/o1', '$M -s -f mk out/o1', 'echo x >> out/p2; $M -s -f mk out/o1',
          'rm out/o1; $M -s -f mk out/o1']),
    Case("makefile by its default name, and several -f in order",
         {"makefile": "x: ; @echo from-makefile\n", "other.mk": "y: ; @echo from-other\n",
          "third.mk": "z: y ; @echo z after $<\n"},
         ['$M -s x', 'rm makefile; $M -s -f other.mk -f third.mk z', 'rm other.mk third.mk; $M -s',
          '$M -f nofile.mk']),
    Case("a comment line in a recipe, and lines that depend on the ones before",
         {"mk": mk("""\
all:
|\t# a comment in a recipe
|\tmkdir -p d
|\tcp a d/b
|\tls d
"""), "a": "content\n"},
         ['$M -f mk all']),
    Case("a recipe line that goes on over the end of its line: said as written, run as one",
         {"mk": mk("""\
X := one
all:
|\t echo $(X) \\
|    two \\
|\t\tthree
|\t@echo $(X) \\
|    two
|\t@echo "a\\
|\tb" c
""")},
         ['$M -f mk all', '$M -n -f mk all']),
    Case("a program by its own name is one of /bin, and quotes keep words together",
         {"mk": "all: ; echo \"a b\"  c\n"},
         ['$M -f mk all']),
]

REFUSALS = [
    Refusal("a double-colon rule", {"m2": "a:: b\n\t@echo ab\n"}, ["-f", "m2", "all"],
            "m2:1: *** double-colon rules are not in this make.  Stop."),
    Refusal("include", {"m3": "include other.mk\n"}, ["-f", "m3", "all"],
            "m3:1: *** the 'include' directive is not in this make.  Stop."),
    Refusal("ifeq", {"m4": "ifeq (a,a)\nX := 1\nendif\n"}, ["-f", "m4", "all"],
            "m4:1: *** the 'ifeq' directive is not in this make.  Stop."),
    Refusal("define", {"m7": "define two\nline one\nline two\nendef\n"}, ["-f", "m7", "all"],
            "m7:1: *** the 'define' directive is not in this make.  Stop."),
    Refusal("a function no one has", {"m5": "all: ; @echo $(nosuchfun a,b)\n"}, ["-f", "m5", "all"],
            "m5:1: *** unknown function 'nosuchfun'.  Stop."),
    Refusal("the shell function", {"m6": "all: ; @echo $(shell echo hi)\n"}, ["-f", "m6", "all"],
            "m6:1: *** the 'shell' function is not in this make.  Stop."),
    Refusal("cd", {"m9": "all: ; cd sub\n"}, ["-f", "m9", "all"],
            "make: 'cd' is a command of the shell, and recipes here run with no shell: make -C DIR builds in DIR\n"
            "make: *** [m9:1: all] Error 2"),
    Refusal("a pipe", {"m10": "all: ; echo a | cat\n"}, ["-f", "m10", "all"],
            "make: '|' is for a shell, and recipes here run one command each, with no shell\n"
            "make: *** [m10:1: all] Error 2"),
    Refusal("a redirection", {"m11": "all: ; cat a > b\n"}, ["-f", "m11", "all"],
            "make: '>' is for a shell, and recipes here run one command each, with no shell\n"
            "make: *** [m11:1: all] Error 2"),
    Refusal("a variable set before the command", {"m12": "all: ; HOME=/x cat a\n"}, ["-f", "m12", "all"],
            "make: 'HOME=/x' sets a variable of a shell, and recipes here run with no shell\n"
            "make: *** [m12:1: all] Error 2"),
    Refusal("a variable of the shell in the words", {"m13": "all: ; echo \"$$HOME\"\n"}, ["-f", "m13", "all"],
            "make: a $ in a recipe is read by a shell, and recipes here run with no shell\n"
            "make: *** [m13:1: all] Error 2"),
    Refusal("test, a command of the shell", {"m14": "all: ; test -f a\n"}, ["-f", "m14", "all"],
            "make: 'test' is a command of the shell, and recipes here run with no shell\n"
            "make: *** [m14:1: all] Error 2"),
]


def show_difference(name, who, gnu, mine):
    print("[FAIL] %s (%s)" % (name, who))
    diff = list(difflib.unified_diff(gnu, mine, "gnu make", "this make", lineterm="", n=0))
    for line in diff[:16]:
        print("      " + line[:300])
    if len(diff) > 16:
        print("      ... %d more lines" % (len(diff) - 16))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--mcc", default="build/mcc-host", help="path of the mcc binary under test")
    ap.add_argument("--filter", default=None,
                    help="only the cases whose name contains this substring")
    ap.add_argument("--keep", action="store_true", help="keep the temporary directory")
    args = ap.parse_args()

    workdir = tempfile.mkdtemp(prefix="malix-test-make-")
    try:
        bins, crt, rt = build(workdir, args.mcc)
        print("[test-make] mcc under test: %s; GNU side: make %s" % (
            args.mcc, run(["make", "--version"])[1].splitlines()[0]))
        trees = {who: os.path.join(workdir, who) for who in ("gnu", "gcc", "mcc")}
        crash = build_crash(workdir, crt, rt)
        makes = {"gnu": "make", "gcc": bins["gcc"], "mcc": bins["mcc"]}
        nfail = 0
        npass = 0
        cases = list(CASES)
        for sig, word in (("TERM", "Terminated"), ("KILL", "Killed"), ("HUP", "Hangup")):
            cases.append(Case("a recipe whose program dies of %s is said so" % word,
                              {"mk": "t:\n\t@echo before\n\t./crash %s\n\t@echo after\n" % sig},
                              ["$M -f mk t"], extra=[("crash", crash, 0o755)]))
        if args.filter:
            cases = [c for c in cases if args.filter in c.name]
        for case in cases:
            # GNU make's run is the reference; the two builds must come to the same
            reference = play(case, makes["gnu"], trees["gnu"])
            bad = False
            for who in ("gcc", "mcc"):
                lines = play(case, makes[who], trees[who])
                if lines != reference:
                    bad = True
                    show_difference(case.name, who, reference, lines)
            if bad:
                nfail += 1
            else:
                npass += 1
                print("[pass] %s" % case.name)
            sys.stdout.flush()

        refusals = REFUSALS
        if args.filter:
            refusals = [r for r in refusals if args.filter in r.name]
        for refusal in refusals:
            case = Case(refusal.name, refusal.files, [])
            bad = False
            for who in ("gcc", "mcc"):
                lay_out(trees[who], refusal.files, (), ())
                proc = subprocess.run([makes[who]] + refusal.args, cwd=trees[who],
                                      capture_output=True, text=True, timeout=30)
                if proc.returncode != refusal.status or proc.stderr != refusal.stderr + "\n":
                    bad = True
                    print("[FAIL] refused: %s (%s): status %d, stderr:\n%s" % (
                        refusal.name, who, proc.returncode, proc.stderr[:400]))
            if bad:
                nfail += 1
            else:
                npass += 1
                print("[pass] refused: %s" % refusal.name)

        sys.stdout.flush()
        print("[test-make] summary: %d pass, %d fail" % (npass, nfail))
        return 1 if nfail else 0
    finally:
        if args.keep:
            print("kept %s" % workdir)
        else:
            shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
