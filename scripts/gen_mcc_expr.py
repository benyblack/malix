#!/usr/bin/env python3
"""A program of random expressions for the compiler, against gcc.

What the generator makes of a seed is a C program for tests/mcc: statements
of every shape the generator of mcc makes code for, over locals that live in
registers and in the frame, through pointers and members, arrays and
globals, of every integer type, with calls in any operand and around them,
and after each one what the whole of the state has come to.  The native
suite compiles the program with mcc and with gcc and wants the same words
from both.  Nothing in an expression has a side effect or reads a volatile,
so whatever order the operands are made in, the state is one and the same:
only code that is wrong can differ.

    python3 scripts/gen_mcc_expr.py [SEED] [-o FILE] [--statements N]

The program of a seed is always the same one.  A seed that shows a fault
makes a test of it: the program goes in tests/mcc and stays there.
"""

import argparse
import os
import random

# the integer types an expression is made in
TYPES = ["long", "unsigned long", "int", "unsigned", "short", "unsigned short",
         "signed char", "unsigned char"]
UNSIGNED = {"unsigned long", "unsigned", "unsigned short", "unsigned char"}

CONSTS = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15, 16, 17, 24, 31, 32, 33,
          63, 64, 65, 100, 127, 128, 129, 200, 255, 256, 257, 1000, 1023, 1024,
          4095, 4096, 9999, 32767, 32768, 65535, 65536, 65537, 100000, 1000000,
          2147483647, 4294967295, 4294967296, 4294967297,
          -1, -2, -3, -4, -5, -7, -8, -9, -16, -17, -31, -32, -33, -100, -128,
          -129, -255, -256, -1000, -1024, -32768, -65536, -2147483647]

# what a value is multiplied by: every shape the generator makes differently,
# a power of two, one more and one less than one, and any of those times one,
# and the others
MULTS = [2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 15, 16, 17, 20, 24, 31, 32, 33, 48, 63, 64,
         65, 96, 100, 127, 128, 129, 192, 255, 256, 257, 384, 512, 513, 768, 1000,
         1024, 1025, 2048, 4096, 4097, 10000, 65535, 65536, 65537, 1048576,
         16777216, 4294967296, 4294967297, 0x5555555555555555,
         -1, -2, -3, -4, -5, -6, -7, -8, -9, -10, -16, -17, -32, -33, -64, -65,
         -100, -128, -256, -1000, -1024, -65536, -65537]
# what a signed value is divided by or taken modulo: never 0, and never -1
DIVS = [2, 3, 4, 5, 6, 7, 8, 9, 10, 16, 17, 31, 32, 33, 100, 127, 128, 255, 256,
        1000, 1024, 4096, 32768, 65536, 12345,
        -2, -3, -4, -5, -7, -8, -9, -16, -17, -100, -1000, -1024]
ARITH = ["+", "-", "*", "&", "|", "^"]
CMPS = ["==", "!=", "<", "<=", ">", ">="]

GLOBALS = [("g0", "long"), ("g1", "unsigned"), ("g2", "int"), ("g3", "unsigned long"),
           ("g4", "short")]


def lit(c):
    """a constant as C has it, without a warning from either compiler"""
    if c == -2147483647:
        return "(-2147483647 - 1)"
    if abs(c) > 2147483647:
        return "(%dL)" % c if c > 0 else "(-%dL)" % -c
    return "(%d)" % c


class Gen:
    """the expressions and statements of one seed"""

    def __init__(self, seed):
        self.rng = random.Random(seed)
        # the scalar variables of the function being written: (name, type)
        self.scalars = []
        # whether expressions may call: a leaf function's may not
        self.calls = True
        # the functions of one call, and the statements not made yet to put
        # one in: where none is left, each is called where the part ends
        self.once_left = list(ONCE.keys())
        self.rng.shuffle(self.once_left)
        self.once_chance = 0.0

    def once_stmt(self, depth):
        """a statement with the one call of a function of one call: the value
        it returns put somewhere, or combined with an expression"""
        name = self.once_left.pop()
        text = ONCE[name](self, depth)
        if name == "o_void":
            return "%s;" % text
        longs = [n for n, t in self.scalars if t == "long"]
        lv = self.pick(longs)
        r = self.rng.random()
        if r < 0.5:
            return "%s = %s;" % (lv, text)
        if r < 0.75:
            return "%s %s= %s;" % (lv, self.pick(["+", "-", "^", "|", "*"]), text)
        return "%s = %s %s (%s);" % (lv, self.operand("long", depth), self.pick(ARITH), text)

    def pick(self, seq):
        return self.rng.choice(seq)

    def typed(self, ty, text):
        return "(%s)(%s)" % (ty, text)

    def const(self):
        """a constant, cast to a type at random: so narrow types see what
        their cast makes of large and negative values"""
        ty = self.pick(TYPES)
        return self.typed(ty, lit(self.pick(CONSTS))), ty, True

    def read(self):
        """a scalar read where it is: a register, a frame slot, a global,
        through a pointer in a register, a member, an element"""
        r = self.rng.random()
        if not self.calls or r < 0.46:
            name, ty = self.pick(self.scalars)
        elif r < 0.62:
            name, ty = self.pick(GLOBALS)
        elif r < 0.72:
            name, ty = self.pick([("st.a", "long"), ("st.b", "long"), ("st.i", "long"),
                                  ("rs[%d].a" % self.rng.randrange(4), "long"),
                                  ("rs[%d].b" % self.rng.randrange(4), "long")])
        elif r < 0.76:
            name, ty = self.pick([("st.c", "int"), ("rs[%d].c" % self.rng.randrange(4), "int")])
        elif r < 0.80:
            name, ty = self.pick([("st.d", "short"), ("rs[%d].d" % self.rng.randrange(4), "short")])
        elif r < 0.84:
            name, ty = self.pick([("st.e", "unsigned char"),
                                  ("rs[%d].e" % self.rng.randrange(4), "unsigned char")])
        elif r < 0.91:
            name, ty = self.pick([("p0->a", "long"), ("p1->b", "long"),
                                  ("p0->v[%d]" % self.rng.randrange(8), "long"),
                                  ("p1->v[%d]" % self.rng.randrange(8), "long"),
                                  ("rs[p0->i & 3].a", "long"),
                                  ("st.v[%d]" % self.rng.randrange(8), "long")])
        elif r < 0.96:
            name, ty = self.pick([("*q0", "long"), ("*q1", "long"),
                                  ("arr[%d]" % self.rng.randrange(8), "long"),
                                  ("gp[0]", "long"),
                                  ("rs[%d].v[%d]" % (self.rng.randrange(4), self.rng.randrange(8)), "long")])
        else:
            name, ty = self.pick([("iarr[%d]" % self.rng.randrange(6), "int"), ("gi", "int"),
                                  ("p1->c", "int"), ("arrg[1]", "long")])
        return name, ty, False

    def operand(self, ty, depth, other=None, same=True):
        """one operand of a type: an expression of the depth there is left,
        but never a constant where gcc folds one with another or with a
        value of a narrow type; and never the same text as the other side of
        a comparison, which gcc warns of too"""
        text, _, c = self.expr(depth)
        text = self.typed(ty, text)
        if c or (other is not None and same and text == other):
            text = self.typed(ty, self.read()[0])
        return text

    def call(self, depth):
        """a call: of a plain function or through a pointer, with arguments
        that are expressions of their own"""
        r = self.rng.random()
        if r < 0.20:
            return self.typed("long", "f1(%s)" % self.arg(depth, "long")), "long", False
        if r < 0.38:
            return self.typed("long", "f2(%s, %s)" % (self.arg(depth, "long"),
                                                      self.arg(depth, "long"))), "long", False
        if r < 0.48:
            return self.typed("long", "fp1(%s, %s)" % (self.arg(depth, "long"),
                                                      self.arg(depth, "long"))), "long", False
        if r < 0.56:
            return self.typed("unsigned", "f4(%s, %s)" % (self.arg(depth, "unsigned"),
                                                          self.arg(depth, "unsigned"))), "unsigned", False
        if r < 0.64:
            return self.typed("int", "f5(%s, %s, %s, %s)" % tuple(
                self.arg(depth, "int") for _ in range(4))), "int", False
        if r < 0.70:
            return self.typed("long", "f9(%s)" % ", ".join(
                self.arg(depth, "long") for _ in range(9))), "long", False
        if r < 0.74:
            return self.typed("long", "f12(%s)" % ", ".join(
                self.arg(depth, "long") for _ in range(12))), "long", False
        if r < 0.79:
            return self.typed("short", "fs(%s, %s)" % (self.arg(depth, "short"),
                                                      self.arg(depth, "short"))), "short", False
        if r < 0.83:
            return self.typed("signed char", "fc(%s)" % self.arg(depth, "signed char")), "signed char", False
        if r < 0.89:
            return self.typed("long", "fsm(%s)" % self.pick([
                "sl", "mk(%s)" % self.arg(depth, "long")])), "long", False
        if r < 0.94:
            return self.typed("long", "fbg(mkw(%s))" % self.arg(depth, "long")), "long", False
        r = self.rng.random()
        if r < 0.45:
            return self.typed("long", "mk(%s).%s" % (self.arg(depth, "long"),
                                                     self.pick(["x", "y", "s"]))), "long", False
        # small functions of other shapes, made where they are called: a
        # pointer parameter, parameters changed in the body, a static local,
        # returns in branches, a local an address is taken of, a loop
        if r < 0.85:
            k = self.pick(["fa", "fb", "fc2", "fd", "ff"])
            if k == "fa":
                first = _array(self)
                nargs = 2
            else:
                first = None
                nargs = 1 if k in ("fc2", "fd", "ff") else 2
            args = [first] if first else []
            args += [self.arg(depth, "long") for _ in range(nargs - len(args))]
            return self.typed("long", "%s(%s)" % (k, ", ".join(args))), "long", False
        return self.typed("long", "fg(%s)" % ", ".join(self.arg(depth, "long") for _ in range(2))), \
            "long", False

    def arg(self, depth, ty):
        """an argument of a type: a read or a constant for the most, and an
        expression of the depth there is left"""
        if depth <= 0 or self.rng.random() < 0.5:
            if self.rng.random() < 0.6:
                return self.typed(ty, self.read()[0])
            return self.typed(ty, lit(self.pick(CONSTS)))
        return self.typed(ty, self.expr(depth - 1)[0])

    def truth(self, depth):
        """what a branch, a loop, or a && or a || or a ! is told by: a
        comparison, or an expression against 0 (a bare multiplication or
        shift as a condition is what gcc warns of)"""
        ty = self.pick(TYPES)
        a = self.operand(ty, depth)
        if self.rng.random() < 0.7:
            return "%s %s %s" % (a, self.pick(CMPS), self.operand(ty, depth, a))
        return "%s != 0" % a

    def expr(self, depth):
        """an expression as C text, with the type of its outermost cast (none
        when it is a read or a constant on its own), and whether it is a
        constant from one end to the other"""
        t = self.typed
        r = self.rng.random()
        if depth <= 0 or r < 0.10:
            return self.read() if self.rng.random() < 0.6 else self.const()
        r -= 0.10
        if r < 0.15:
            if self.calls:
                return self.call(depth - 1)
            return self.expr(depth - 1)
        r -= 0.15
        ty = self.pick(TYPES)
        if r < 0.50:
            # an operation on two expressions of a type
            a = self.operand(ty, depth - 1)
            return t(ty, "(%s %s %s)" % (a, self.pick(ARITH), self.operand(ty, depth - 1))), ty, False
        r -= 0.50
        if r < 0.64:
            # times a constant, of every shape
            return t(ty, "(%s * %s)" % (self.operand(ty, depth - 1), lit(self.pick(MULTS)))), ty, False
        r -= 0.64
        if r < 0.72:
            # divided, or taken modulo, by a constant
            c = self.pick(DIVS if ty not in UNSIGNED else [abs(d) for d in DIVS] + [1])
            return t(ty, "(%s %s %s)" % (self.operand(ty, depth - 1), self.pick(["/", "%"]),
                                         lit(c))), ty, False
        r -= 0.72
        if r < 0.77:
            # divided, or taken modulo, by an expression that is never 0 nor -1
            return t(ty, "(%s %s %s)" % (self.operand(ty, depth - 1), self.pick(["/", "%"]),
                                         self.divisor(ty, depth))), ty, False
        r -= 0.77
        if r < 0.85:
            # shifted, by a constant and by an expression: to the left on
            # unsigned values only, and to the right on any
            if self.rng.random() < 0.55 or ty in UNSIGNED:
                sty, op = self.pick(["unsigned long", "unsigned"]), "<<"
            else:
                sty, op = self.pick(["long", "int"]), ">>"
            bits = 64 if sty in ("unsigned long", "long") else 32
            if self.rng.random() < 0.7:
                k = lit(self.rng.randrange(bits))
            else:
                k = "(%s & %d)" % (self.operand("unsigned", depth - 1), bits - 1)
            return t(ty, "(%s %s %s)" % (self.operand(sty, depth - 1), op, k)), ty, False
        r -= 0.85
        if r < 0.92:
            # a comparison of two values of a type
            a = self.operand(ty, depth - 1)
            return "(int)(%s %s %s)" % (a, self.pick(CMPS), self.operand(ty, depth - 1, a)), "int", False
        r -= 0.92
        if r < 0.95:
            return "(int)(%s %s %s)" % (self.truth(depth - 1), self.pick(["&&", "||"]),
                                        self.truth(depth - 1)), "int", False
        r -= 0.95
        if r < 0.96:
            return "(int)(!(%s))" % self.truth(depth - 1), "int", False
        if r < 0.975:
            # one of two values of a type, by a condition
            a = self.operand(ty, depth - 1)
            return "(%s ? %s : %s)" % (self.truth(depth - 1), a,
                                       self.operand(ty, depth - 1)), ty, False
        if r < 0.99:
            return t(ty, "(%s%s)" % (self.pick(["-", "~"]), self.operand(ty, depth - 1))), ty, False
        return t(ty, "((void)(%s), %s)" % (self.expr(depth - 1)[0],
                                             self.operand(ty, depth - 1))), ty, False

    def divisor(self, ty, depth):
        """what a value of a type is divided by: never 0, and never -1"""
        e = self.operand(ty, depth)
        if ty in UNSIGNED:
            return "(%s | 1)" % e
        return "(%s %% 1000 + 1001)" % e

    def lvalue(self):
        """where a statement writes: its name and its type"""
        r = self.rng.random()
        if not self.calls or r < 0.56:
            return self.pick(self.scalars)
        if r < 0.70:
            return self.pick(GLOBALS + [("gi", "int")])
        if r < 0.82:
            return self.pick([("st.a", "long"), ("st.b", "long"), ("st.i", "long"), ("st.c", "int"),
                              ("st.d", "short"), ("st.e", "unsigned char"),
                              ("rs[%d].a" % self.rng.randrange(4), "long"),
                              ("rs[%d].c" % self.rng.randrange(4), "int"),
                              ("rs[%d].d" % self.rng.randrange(4), "short"),
                              ("rs[%d].e" % self.rng.randrange(4), "unsigned char")])
        if r < 0.92:
            return self.pick([("p0->a", "long"), ("p1->b", "long"),
                              ("p0->v[%d]" % self.rng.randrange(8), "long"),
                              ("p1->v[%d]" % self.rng.randrange(8), "long"),
                              ("p1->c", "int"), ("p1->d", "short"),
                              ("p0->e", "unsigned char"),
                              ("*q0", "long"), ("*q1", "long"), ("gp[0]", "long"),
                              ("arrg[2]", "long"), ("sl.x", "long"), ("sl.y", "long"),
                              ("sl.s", "short")])
        return self.pick([("st.v[%s]" % self.idx(3), "long"),
                          ("arr[%s]" % self.idx(3), "long"),
                          ("iarr[%s]" % self.idx(4), "int"),
                          ("rs[%s].v[%s]" % (self.idx(2), self.idx(3)), "long"),
                          ("arrg[%s]" % self.idx(5), "long")])

    def idx(self, depth):
        """an index that stays in what it names"""
        if depth <= 0 or self.rng.random() < 0.7:
            return str(self.rng.randrange(4))
        return "(int)(%s & 3)" % self.operand("unsigned", depth - 1)

    def pointer_set(self):
        """one of the pointers onto something it may name"""
        r = self.rng.random()
        if r < 0.25:
            return "p0 = &rs[%s];" % self.idx(2)
        if r < 0.50:
            return "p1 = &rs[%s];" % self.idx(2)
        if r < 0.66:
            return "q0 = %s;" % self.pick(["&arr[%s]" % self.idx(3), "&m0", "&m1", "&g0",
                                           "&st.a", "&rs[%s].v[%s]" % (self.idx(2), self.idx(3))])
        if r < 0.82:
            return "q1 = %s;" % self.pick(["&arr[%s]" % self.idx(3), "&m1", "&m0", "&g0",
                                           "&st.v[%s]" % self.idx(3)])
        return "fp1 = %s;" % self.pick(["f2", "f21"])

    def statement(self, level, depth):
        """one statement"""
        pad = "    " * level
        inner = "    " * (level + 1)
        if (self.calls and level == 1 and self.once_left and self.once_chance and
                self.rng.random() < self.once_chance):
            return self.once_stmt(depth)
        r = self.rng.random()
        if r < 0.34:
            name, ty = self.lvalue()
            if ty == "_Bool":
                # not a cast to _Bool: of what ends in a multiplication gcc
                # warns
                return "%s = (%s != 0);" % (name, self.expr(depth)[0])
            return "%s = %s;" % (name, self.operand(ty, depth))
        if r < 0.50:
            # operated on in place
            name, ty = self.lvalue()
            if ty == "_Bool":
                return "%s = (%s != 0);" % (name, self.expr(depth)[0])
            if self.rng.random() < 0.25:
                # divided, or taken modulo, by what is never 0 nor -1
                wide = "long" if ty in ("long", "unsigned long") else "int"
                if self.rng.random() < 0.5:
                    d = self.divisor("unsigned long" if ty == "unsigned long" else wide, depth)
                else:
                    d = lit(self.pick(DIVS if ty not in UNSIGNED else [2, 3, 7, 8, 16, 1000]))
                return "%s %s= %s;" % (name, self.pick(["/", "%"]), d)
            return "%s %s= %s;" % (name, self.pick(ARITH), self.expr(depth)[0])
        if r < 0.55:
            # shifted in place: to the left on unsigned values only
            name, ty = self.lvalue()
            if ty == "_Bool":
                return "%s = (%s != 0);" % (name, self.expr(depth)[0])
            if ty in UNSIGNED:
                bits = {"unsigned long": 63, "unsigned": 31, "unsigned short": 15,
                        "unsigned char": 7}[ty]
                return "%s %s= %d;" % (name, self.pick(["<<", ">>"]), self.rng.randrange(bits))
            bits = {"long": 63, "int": 31, "short": 15, "signed char": 7}[ty]
            return "%s >>= %d;" % (name, self.rng.randrange(bits))
        if r < 0.64:
            name, ty = self.lvalue()
            if ty == "_Bool":
                return "%s = (%s != 0);" % (name, self.expr(depth)[0])
            return "(%s)%s;" % (name, self.pick(["++", "--"]))
        if not self.calls:
            name, ty = self.pick(self.scalars)
            return "%s = %s;" % (name, self.operand(ty, depth + 2))
        if r < 0.68:
            return self.pointer_set()
        if r < 0.71:
            return "sl.x = %s; sl.y = %s; sl.s = %s;" % (
                self.operand("long", depth), self.operand("long", depth), self.operand("short", depth))
        if r < 0.79 and depth > 0:
            cond = self.cond(depth - 1)
            a = self.block(level + 1, depth - 1, self.rng.randrange(1, 4))
            if self.rng.random() < 0.5:
                b = self.block(level + 1, depth - 1, self.rng.randrange(1, 4))
                return "if (%s) {\n%s\n%s} else {\n%s\n%s}" % (cond, a, pad, b, pad)
            return "if (%s) {\n%s\n%s}" % (cond, a, pad)
        if r < 0.90 and depth > 0:
            v = "k%d" % self.rng.randrange(3)
            n = self.rng.randrange(1, 5)
            body = self.block(level + 1, depth - 1, self.rng.randrange(2, 5))
            return "for (int %s = 0; %s < %d; %s++) {\n%s\n%s}" % (v, v, n, v, body, pad)
        if r < 0.94 and depth > 0:
            labels = sorted(self.rng.sample(range(0, 6), self.rng.randrange(2, 5)))
            cases = []
            for c in labels:
                cases.append("case %d:" % c)
                cases.append(self.block(level + 1, depth - 1, self.rng.randrange(1, 3)))
                cases.append(inner + "break;")
            if self.rng.random() < 0.5:
                cases.append("default:")
                cases.append(self.block(level + 1, depth - 1, 1))
                cases.append(inner + "break;")
            return "switch ((int)(%s) %% %d) {\n%s\n%s}" % (
                self.expr(depth - 1)[0], max(labels) + 1, ("\n" + inner).join(cases), pad)
        if r < 0.955:
            # a call on its own, of a function called for what it does
            return "fe(%s);" % self.operand("long", depth)
        # a call on its own, of one to twelve arguments made of expressions
        n = self.pick([1, 2, 3, 4, 9, 12])
        fn = {1: "pv1", 2: "pv2", 3: "pv3", 4: "pv4", 9: "pv9", 12: "pv12"}[n]
        return "%s(%s);" % (fn, ", ".join(self.operand("long", max(depth - (i % 2), 0))
                                          for i in range(n)))

    def cond(self, depth):
        """what a branch or a loop is decided on"""
        r = self.rng.random()
        if r < 0.80:
            return "(%s %s (%s))" % (self.cond(depth - 1) if depth > 0 else self.truth(depth),
                                     self.pick(["&&", "||"]),
                                     self.cond(depth - 1) if depth > 0 else self.truth(depth))
        return "(%s)" % self.truth(depth)

    def block(self, level, depth, n):
        return "\n".join(self.statement(level, depth) for _ in range(n))


# What the one call of a function of one call looks like.  The arguments are
# reads and constants and expressions without side effects, as everywhere; the
# count o_sum is given stays small, and the arrays it may be given have eight.
def _array(g):
    return g.pick(["arr", "&st.v[0]", "arrg", "&rs[%d].v[0]" % g.rng.randrange(4)])


ONCE = {
    "o_sum": lambda g, d: "(o_sum(%s, (long)((unsigned long)(%s) & 15UL)))" % (_array(g), g.operand("unsigned long", d)),
    "o_mix": lambda g, d: "(o_mix(%s, %s))" % (g.arg(d, "long"), g.arg(d, "long")),
    "o_addr": lambda g, d: "(o_addr(%s))" % g.arg(d, "long"),
    "o_state": lambda g, d: "(o_state(%s))" % g.arg(d, "long"),
    "o_outer": lambda g, d: "(o_outer(%s))" % g.arg(d, "long"),
    "o_kept": lambda g, d: "(o_kept(%s) + (o_fp == o_kept ? 1 : 0))" % g.arg(d, "long"),
    "o_void": lambda g, d: "o_void(%s, %s)" % (g.arg(d, "long"), g.arg(d, "long")),
}


PROLOGUE = r'''/* expressions at random, of every shape the generator makes code for, and
 * the state told after each one: made by scripts/gen_mcc_expr.py of its
 * seed, and the same program every time.  Nothing in an expression has a
 * side effect, so any order the operands are made in comes to one state. */
#include <ulibc.h>

struct rec {
    long a, b;
    int c;
    short d;
    unsigned char e;
    long i;
    long v[8];
};

struct small {
    long x, y;
    short s;
};

struct wide {
    long w[4];
};

static long f1(long a) {
    return (long)((unsigned long)a * 3UL + 1UL);
}

static long f2(long a, long b) {
    return (long)((unsigned long)a * 31UL + (unsigned long)b * 7UL + 3UL);
}

static long f21(long a, long b) {
    return (long)(((unsigned long)a << 9) ^ (unsigned long)b ^ 0xffffUL);
}

static unsigned f4(unsigned a, unsigned b) {
    return a * 33u + b * 7u + 1u;
}

static int f5(int a, int b, int c, int d) {
    return (int)((unsigned)a * 5u + (unsigned)b * 3u + (unsigned)c * 11u + (unsigned)d);
}

static long f9(long a, long b, long c, long d, long e, long f, long g, long h, long i) {
    return (long)((unsigned long)a + (unsigned long)b * 2UL + (unsigned long)c * 3UL +
                  (unsigned long)d * 4UL + (unsigned long)e * 5UL + (unsigned long)f * 6UL +
                  (unsigned long)g * 7UL + (unsigned long)h * 8UL + (unsigned long)i * 9UL);
}

static long f12(long a, long b, long c, long d, long e, long f, long g, long h, long i, long j,
                long k, long l) {
    return (long)((unsigned long)a * 13UL + (unsigned long)b + (unsigned long)c * 17UL +
                  (unsigned long)d + (unsigned long)e * 19UL + (unsigned long)f +
                  (unsigned long)g * 23UL + (unsigned long)h + (unsigned long)i * 29UL +
                  (unsigned long)j + (unsigned long)k + (unsigned long)l * 31UL);
}

static short fs(short a, short b) {
    return (short)(a * 3 + b);
}

static signed char fc(signed char a) {
    return (signed char)(a + 40);
}

static long fsm(struct small s) {
    return (long)((unsigned long)s.x * (unsigned long)s.y + (unsigned long)(unsigned short)s.s);
}

static long fbg(struct wide w) {
    return (long)((unsigned long)w.w[0] + (unsigned long)w.w[1] * 3UL +
                  (unsigned long)w.w[2] * 5UL + (unsigned long)w.w[3] * 7UL);
}

static struct small mk(long a) {
    struct small s;
    s.x = a;
    s.y = (long)((unsigned long)a * 2UL + 1UL);
    s.s = (short)(unsigned short)(unsigned long)a;
    return s;
}

static struct wide mkw(long a) {
    struct wide w;
    for (int i = 0; i < 4; i++) {
        w.w[i] = (long)((unsigned long)a * (unsigned long)(i + 3) + (unsigned long)i);
    }
    return w;
}

static long g0;
static unsigned g1;
static int g2;
static unsigned long g3;
static short g4;
static int gi;
static long arrg[8];
static long *gp = &g0;
static long (*fp1)(long, long) = f2;

/* Small functions of other shapes than those above, each made where it is
 * called: a pointer for a parameter, parameters changed in the body, a static
 * local of its own, returns in branches and in a loop, a local an address is
 * taken of, a loop, and one called for what it does. */
static long fa(long *p, long i) {
    return (long)((unsigned long)p[i & 7] + (unsigned long)i * 2UL);
}

static long fb(long a, long b) {
    /* parameters changed in the body */
    a = (long)((unsigned long)a * 2UL + (unsigned long)b);
    b = (long)((unsigned long)b ^ (unsigned long)a);
    if (a > b) {
        return (long)((unsigned long)a - (unsigned long)b);
    }
    return (long)((unsigned long)b - (unsigned long)a);
}

static long fc2(long a) {
    static long c;
    c = (long)((unsigned long)c * 5UL + (unsigned long)a);
    return (long)((unsigned long)c ^ ((unsigned long)c >> 3));
}

static long fd(long a) {
    /* returns in a loop and in a branch */
    unsigned long x = (unsigned long)a;
    for (long i = 0; i < 3; i++) {
        x = x * 2UL + 1UL;
        if (x > 100000UL) {
            return (long)(x >> 3);
        }
    }
    if ((x & 1UL) != 0) {
        return (long)(x + 7UL);
    }
    return (long)(x ^ 9UL);
}

static long ff(long a) {
    /* a local an address is taken of */
    unsigned long t = (unsigned long)a * 3UL + 1UL;
    unsigned long *p = &t;
    *p += 7UL;
    if (*p > t) {
        t = *p - t;
    }
    return (long)(t * 2UL + *p);
}

static long fg(long a, long b) {
    /* a loop, of at most sixteen turns whatever it is given */
    unsigned long x = (unsigned long)a;
    for (long i = 0; i < (b & 15); i++) {
        x += (unsigned long)i * 2UL;
    }
    return (long)(x - (unsigned long)b);
}

static void fe(long a) {
    g4 = (short)(unsigned short)((unsigned short)g4 + (unsigned short)a * 3u);
}

static long o_kept(long a);

/* Functions of one call in the whole program: that call is where each is
 * made, the body too much to be made where it is read.  One is called from
 * another only, one has a static local, one has its address in a pointer,
 * one is called for what it does. */
static long o_sum(const long *p, long n) {
    unsigned long s = 0, k = 1;
    for (long i = 0; i < n; i++) {
        s += (unsigned long)p[i & 7] * k;
        k = k * 3UL + 1UL;
        if (s > 100000UL) {
            s -= 100000UL;
        }
    }
    for (long i = 0; i < 3; i++) {
        k = k * 7UL + (unsigned long)p[i] + (unsigned long)i;
        if (k > 1000000UL) {
            k -= 1000000UL;
        }
    }
    if (s > 1000UL) {
        return (long)(s - 1000UL + k);
    }
    return (long)(s ^ k);
}

static long o_mix(long a, long b) {
    /* a switch with returns, and a loop */
    unsigned long x = (unsigned long)a * 2UL + (unsigned long)b;
    unsigned long y = (unsigned long)b;
    switch (x & 3UL) {
    case 0:
        return (long)(x + 1UL);
    case 1:
        y += 5UL;
        break;
    case 2:
        if ((x & 4UL) != 0) {
            return (long)(x * 3UL);
        }
        break;
    default:
        y = 0UL - y;
    }
    while (y > 100UL) {
        y = y / 2UL + 1UL;
    }
    return (long)(x * 5UL + y);
}

static long o_addr(long a) {
    /* a local an address is taken of, and a loop */
    unsigned long t = (unsigned long)a * 5UL + 3UL;
    unsigned long *p = &t;
    *p += 7UL;
    for (long i = 0; i < 3; i++) {
        t = t * 2UL + (unsigned long)i;
    }
    if (*p > t) {
        t = *p - t;
    }
    return (long)(t * 2UL + *p);
}

static long o_state(long a) {
    /* a static local of its own: one state, wherever this is made */
    static unsigned long c = 7;
    c = c * 3UL + (unsigned long)a;
    if (c > 100000UL) {
        c -= 100000UL;
    }
    for (long i = 0; i < 2; i++) {
        c ^= c >> 5;
    }
    return (long)(c + 1UL);
}

static long o_inner(long a) {
    unsigned long r = 0;
    for (long i = 0; i < a; i++) {
        r += (unsigned long)i * 3UL;
        if (r > 5000UL) {
            return (long)(r ^ (unsigned long)a);
        }
    }
    return (long)(r + 17UL);
}

static long o_outer(long a) {
    /* the one call of o_inner is here: made here first, then this where
     * it is called */
    unsigned long x = (unsigned long)o_inner(a & 15);
    if (a < 0) {
        x += 11UL;
    } else if (a > 1000) {
        return (long)(x * 2UL);
    }
    return (long)(x * 3UL + (unsigned long)o_kept((long)x));
}

static long o_kept(long a) {
    unsigned long x = (unsigned long)a * 2654435761UL + 1UL;
    x ^= x >> 13;
    x *= 1274126177UL;
    return (long)(x ^ (x >> 16));
}

static long (*const o_fp)(long) = o_kept;

static void o_void(long a, long b) {
    g2 = (int)((unsigned)g2 + (unsigned)a * 3u + (unsigned)b);
    gi = (int)((unsigned)gi + (unsigned)(a & 0xff));
}

static void pv1(long a) {
    g0 = (long)((unsigned long)g0 * 31UL + (unsigned long)a);
}

static void pv2(long a, long b) {
    pv1(a);
    pv1(b);
}

static void pv3(long a, long b, long c) {
    pv1(a + b * 2);
    pv1(c);
}

static void pv4(long a, long b, long c, long d) {
    pv1((long)((unsigned long)a * (unsigned long)b + (unsigned long)c * 3UL + (unsigned long)d));
}

static void pv9(long a, long b, long c, long d, long e, long f, long g, long h, long i) {
    pv1(f12(a, b, c, d, e, f, g, h, i, 1, 2, 3));
}

static void pv12(long a, long b, long c, long d, long e, long f, long g, long h, long i, long j,
                 long k, long l) {
    pv1(f12(a, b, c, d, e, f, g, h, i, j, k, l));
    pv1(f9(a, b, c, d, e, f, g, h, i));
}

/* what the whole of the state has come to, in one word: everything a
 * statement can write is folded in (TELL_ALL, made with the function), and
 * the word is told */
#define TELL(c)                                                    \
    do {                                                           \
        unsigned long h_ = 0x9e3779b97f4a7c15UL;                   \
        TELL_ALL                                                   \
        printf("%c=%lu\n", (c), h_);                               \
    } while (0)

'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("seed", nargs="?", type=int, default=1)
    ap.add_argument("-o", "--output")
    ap.add_argument("--statements", type=int, default=70)
    args = ap.parse_args()
    g = Gen(args.seed)
    rng = g.rng

    # the scalar locals of the function everything is written in: more than
    # could live in registers, of every type
    scalars = []
    for i in range(6):
        scalars.append(("L%d" % i, "long"))
    for i in range(3):
        scalars.append(("UL%d" % i, "unsigned long"))
    for i in range(4):
        scalars.append(("I%d" % i, "int"))
    for i in range(2):
        scalars.append(("U%d" % i, "unsigned"))
    for i in range(2):
        scalars.append(("S%d" % i, "short"))
    scalars.append(("US0", "unsigned short"))
    for i in range(2):
        scalars.append(("C%d" % i, "signed char"))
    scalars.append(("UC0", "unsigned char"))
    for i in range(2):
        scalars.append(("B%d" % i, "_Bool"))
    g.scalars = scalars

    # what the state is told of
    reads = [n for n, _ in scalars] + [n for n, _ in GLOBALS] + ["gi", "m0", "m1"]
    reads += ["st.%s" % f for f in "abcde"] + ["st.v[%d]" % i for i in range(8)]
    reads += ["sl.x", "sl.y", "sl.s"]
    reads += ["arr[%d]" % i for i in range(8)] + ["iarr[%d]" % i for i in range(6)]
    reads += ["arrg[%d]" % i for i in range(8)]
    reads += ["rs[%d].%s" % (i, f) for i in range(4) for f in "abcde"]
    reads += ["rs[%d].v[%d]" % (i, j) for i in range(4) for j in range(8)]

    out = ["/* made with the function: what a statement can write */\n#define TELL_ALL \\\n"]
    for n in reads:
        out.append("        h_ = h_ * 1099511628211UL + (unsigned long)%s; \\\n" % n)
    out[-1] = out[-1][:-3] + "\n"
    out.append("\n")
    out.append(PROLOGUE)

    # the function everything is written in
    fn = ["static void part(void) {\n"]
    fn.append("    struct rec rs[4];\n    struct rec st;\n    struct small sl;\n")
    fn.append("    long arr[8];\n    int iarr[6];\n    long m0, m1;\n")
    fn.append("    struct rec *p0, *p1;\n    long *q0, *q1;\n")
    for name, ty in scalars:
        fn.append("    %s %s = %s;\n" % (ty, name, g.typed(ty, lit(rng.randrange(-3000, 3000)))))
    fn.append('''    for (int i = 0; i < 8; i++) {
        arr[i] = i * 11;
        st.v[i] = i * 7;
        arrg[i] = i * 13;
    }
    for (int i = 0; i < 6; i++) {
        iarr[i] = i * 3 - 7;
    }
    for (int i = 0; i < 4; i++) {
        rs[i].a = i * 101;
        rs[i].b = i * 1009;
        rs[i].c = i * 7 - 3;
        rs[i].d = i * 37;
        rs[i].e = (unsigned char)(i * 91);
        rs[i].i = i;
        for (int j = 0; j < 8; j++) {
            rs[i].v[j] = i * 100 + j;
        }
    }
    st.a = 5;
    st.b = -9;
    st.c = 77;
    st.d = -300;
    st.e = 200;
    st.i = 2;
    sl.x = 3;
    sl.y = 4;
    sl.s = -5;
    m0 = 1000;
    m1 = -1000;
    p0 = &rs[0];
    p1 = &rs[3];
    q0 = &arr[0];
    q1 = &m1;
    g0 = 1;
    g1 = 2u;
    g2 = 3;
    g3 = 4UL;
    g4 = 5;
    gi = 6;
    arrg[1] = 8;
    arrg[2] = 9;
    gp[0] = g0 + 1;
    /* every function once, so that none is one nobody comes to */
    L0 = f1(1) + f2(3, 4) + f21(4, 5) + f4(5u, 6u) + f5(6, 7, 8, 9) +
         f9(1, 2, 3, 4, 5, 6, 7, 8, 9) + f12(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12) +
         fs(1, 2) + fc(3) + fsm(mk(4)) + fbg(mkw(5));
    L1 = fa(arr, 1) + fb(2, 3) + fc2(4) + fd(5) + ff(6) + fg(7, 2);
    fe(1);
    fp1 = f21;
    fp1(7, 8);
    fp1 = f2;
    pv12(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12);
    pv9(1, 2, 3, 4, 5, 6, 7, 8, 9);
    pv4(1, 2, 3, 4);
    pv3(1, 2, 3);
    pv2(1, 2);
    pv1(1);
    TELL('#');
''')
    n = 0
    g.once_chance = 0.08
    while n < args.statements:
        depth = rng.choice([1, 1, 2, 2, 2, 3, 3, 4])
        nstmt = rng.randrange(1, 4)
        fn.append(g.block(1, depth, nstmt))
        fn.append("")
        n += nstmt
        fn.append("    TELL('%c');\n" % (ord('a') + n % 26))
    # the functions of one call that no statement came to be the call of
    while g.once_left:
        fn.append("    " + g.once_stmt(2) + "\n")
        n += 1
        fn.append("    TELL('%c');\n" % (ord('a') + n % 26))
    fn.append("}\n")

    # a leaf: it calls nothing, so its locals are in x17 down and what is
    # left is five registers for expressions nested as deep as they go here
    leaf = ["static long leaf(long a, long b, long c, long d, long e, long f, long g, long h) {\n"]
    leaf_scalars = [(c, "long") for c in "abcdefgh"] + [("t0", "long"), ("t1", "int"),
                                                        ("t2", "unsigned"), ("t3", "short"),
                                                        ("t4", "unsigned char"), ("t5", "unsigned long")]
    leaf.append("    long t0 = a * 3;\n    int t1 = b + 1;\n    unsigned t2 = c * 7u;\n")
    leaf.append("    short t3 = (short)(d - e);\n    unsigned char t4 = (unsigned char)f;\n")
    leaf.append("    unsigned long t5 = (unsigned long)g * 5UL + (unsigned long)h;\n")
    g.scalars = leaf_scalars
    g.calls = False
    n = 0
    while n < 30:
        depth = rng.choice([2, 3, 3, 4, 5, 6])
        nstmt = rng.randrange(1, 3)
        leaf.append(g.block(1, depth, nstmt))
        leaf.append("")
        n += nstmt
    leaf.append("    return a + b * 2 + c * 3 + d + e + f + g + h + t0 + t1 + (long)t2 + t3 + t4 +\n"
                "           (long)t5;\n}\n")

    out.append("".join(fn))
    out.append("".join(leaf))
    out.append('''
int main(void) {
    part();
    printf("leaf=%lu\\n", (unsigned long)leaf(1, 2, 3, 4, 5, 6, 7, 8));
    printf("leaf=%lu\\n", (unsigned long)leaf(-5, 100, -3000, 7, 60000, 250, 123456789L, -1L));
    return 0;
}
''')
    text = "".join(out)
    path = args.output or os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                                       "tests", "mcc", "expr_random.c")
    with open(path, "w") as f:
        f.write(text)
    print(path)


if __name__ == "__main__":
    main()
