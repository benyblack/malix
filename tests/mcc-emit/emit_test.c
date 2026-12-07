/* What the compiler's instruction emitters make, run on the CPU that built
 * this file.
 *
 * The compiler is compiled into this program, with its main put aside, and
 * every form its code generator emits is made here the way the generator
 * makes it: a case calls the emitters, the words become a little function
 * that stores the registers named and returns, that function is called with
 * in[] as its arguments, and what it left in its registers and in memory is
 * compared with the value C makes of the same operation.  The cases are the
 * operations on every integer type, constants, comparisons, casts, loads and
 * stores at every kind of offset, the stack, the registers kept around a
 * call, the branches, the start and the end of a function with its locals in
 * registers, and the block copy.
 *
 * It runs on the build host, linked with the host's C library, which has
 * what the compiler's own library has not (mmap of a page that can be
 * executed, vprintf, sigaction with the faulting address) and has not what
 * the compiler calls to open its output: the declarations below are that
 * meeting.
 *
 *   make test-mcc-emit
 *   ./build/mcc-emit-test OUT.bin     the words of every case, for objdump
 */
#define main mcc_main
#include "mcc.c"
#undef main

#include <stdarg.h>
void vprintf(const char *fmt, va_list ap);
int openat(int dirfd, const char *path, int flags, ...);

/* the compiler opens its output with the library's open_mode */
int open_mode(const char *path, uint32_t flags, uint32_t mode) {
    return openat(-100 /* AT_FDCWD */, path, (int)flags, (int)mode);
}

/* the host's sigaction: a handler of three arguments, a mask of 128 bits,
 * the flags, and the restorer the C library puts in itself */
struct h_sigaction {
    void (*handler)(int, void *, void *);
    unsigned char mask[128];
    int flags;
    void (*restorer)(void);
};
int sigaction(int sig, const struct h_sigaction *act, struct h_sigaction *old);

#define HT_PROT_RWX 7
#define HT_MAP_PRIVATE 0x02
#define HT_MAP_ANON 0x20

static uint32_t *page;
static uint32_t *all; /* every case's words, for the disassembler */
static int all_len, all_cap;
static long in[8];
static long out[16];
static unsigned char mem[262144] __attribute__((aligned(16)));
static int ncase, nfail;
static int case_start;
static const char *case_name;

typedef long (*fn8)(long, long, long, long, long, long, long, long);

/* a case whose instructions fault: say which, where, and what its words are */
static void on_fault(int sig, void *info, void *ctx) {
    /* Linux on AArch64: the faulting address is 16 bytes into siginfo, the
     * program counter 440 bytes into the context */
    unsigned long pcv = *(unsigned long *)((char *)ctx + 440);
    printf("case %s died with signal %d code %d at 0x%lx (the page of code + 0x%lx); "
           "its words:", case_name, sig, *(int *)((char *)info + 8),
           *(unsigned long *)((char *)info + 16), pcv - (unsigned long)page);
    for (int i = 0; i < codelen; i++) {
        printf(" %08x", codebuf[i]);
    }
    printf("\n");
    exit(98);
}

/* a case begins: no words, no labels, no scratch register in use */
static void begin(const char *name) {
    codelen = 0;
    jfix_len = 0;
    nlabels = 0;
    scratch_top = 0;
    memset(slot_on_stack, 0, sizeof(slot_on_stack));
    memset(slot_holds, 0, sizeof(slot_holds));
    case_name = name;
    case_start = all_len;
}

/* str xreg, [x7, #8*i]: where the case leaves what it is asked about */
static void store_out(int i, int reg) {
    emit(0xF9000000u | ((uint32_t)i << 10) | (7u << 5) | (uint32_t)reg);
}

/* the words so far are the whole of a function: made executable and called
 * with in[] as its arguments and out[] as its eighth */
static void call_case(void) {
    if (all_len + codelen > all_cap) {
        all_cap = (all_len + codelen) * 2;
        all = (uint32_t *)xrealloc(all, sizeof(uint32_t) * (size_t)all_cap);
    }
    memcpy(page, codebuf, sizeof(uint32_t) * (size_t)codelen);
    for (int i = 0; i < codelen; i++) {
        all[all_len++] = codebuf[i];
    }
    __builtin___clear_cache((char *)page, (char *)(page + codelen));
    ((fn8)page)(in[0], in[1], in[2], in[3], in[4], in[5], in[6], (long)out);
}

/* the words so far become a function that stores the registers named and
 * returns; it is called with in[] as its arguments */
static void run(const int *regs, int n) {
    for (int i = 0; i < n; i++) {
        store_out(i, regs[i]);
    }
    emit(0xD65F03C0u); /* ret */
    call_case();
}

/* the same with x19 and x20, which a case kept values in, put back first */
static void run_saved(const int *regs, int n) {
    for (int i = 0; i < n; i++) {
        store_out(i, regs[i]);
    }
    e_ldp_post(19, 20);
    emit(0xD65F03C0u); /* ret */
    call_case();
}

#define RUNSAVED2(a, b)                   \
    do {                                  \
        int rr_[2] = {a, b};              \
        run_saved(rr_, 2);                \
    } while (0)

/* what a case got and what it should have; the rest says which one it was,
 * printed when the two differ */
static void expect(long got, long want, ...) {
    if (got != want) {
        va_list ap;
        va_start(ap, want);
        if (nfail < 100) {
            printf("FAIL %s: got %ld (0x%lx), want %ld (0x%lx) [", case_name, got,
                   (uint64_t)got, want, (uint64_t)want);
            vprintf(va_arg(ap, const char *), ap);
            printf("] words %d..%d\n", case_start, all_len);
        }
        va_end(ap);
        nfail++;
    }
    ncase++;
}

#define RUN1(a)                  \
    do {                         \
        int rr_[1] = {a};        \
        run(rr_, 1);             \
    } while (0)
#define RUN2(a, b)               \
    do {                         \
        int rr_[2] = {a, b};     \
        run(rr_, 2);             \
    } while (0)
#define RUN3(a, b, c)            \
    do {                         \
        int rr_[3] = {a, b, c};  \
        run(rr_, 3);             \
    } while (0)

/* the value of a type in a register, as the code generator keeps them: 8
 * bytes fill it, the rest sit in the low 32 with everything above zero */
static long canon(Type *ty, long v) {
    if (ty->size == 8) {
        return v;
    }
    uint32_t w;
    if (ty->size == 4) {
        w = (uint32_t)v;
    } else if (ty->size == 2) {
        w = ty->is_unsigned ? (uint32_t)(uint16_t)v : (uint32_t)(int32_t)(int16_t)(uint16_t)v;
    } else if (ty->kind == TY_BOOL) {
        w = (uint32_t)(uint8_t)v; /* the byte as stored */
    } else {
        w = ty->is_unsigned ? (uint32_t)(uint8_t)v : (uint32_t)(int32_t)(int8_t)(uint8_t)v;
    }
    return (long)w;
}

/* the value a type's signed comparisons and divisions see: sign-extended
 * from the 32 bits a narrow type keeps its value in */
static long sval(Type *ty, long v) {
    if (ty->size == 8) {
        return v;
    }
    return ty->is_unsigned ? v : (long)(int32_t)(uint32_t)v;
}

/* a binary operation of the type, as C makes it: in the width the type's
 * operations run in, the result a value of the type */
static long opv(int kind, Type *ty, long a, long b) {
    int bits = ty->size == 8 ? 64 : 32;
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b, r = 0;
    int sh = (int)(bits == 32 ? (ub & 31) : (ub & 63));
    switch (kind) {
    case ND_ADD:
        r = ua + ub;
        break;
    case ND_SUB:
        r = ua - ub;
        break;
    case ND_MUL:
        r = ua * ub;
        break;
    case ND_DIV:
        if (ty->is_unsigned) {
            r = bits == 32 ? (uint64_t)((uint32_t)ua / (uint32_t)ub) : ua / ub;
        } else {
            r = (uint64_t)((int64_t)sval(ty, a) / (int64_t)sval(ty, b));
        }
        break;
    case ND_MOD:
        if (ty->is_unsigned) {
            r = bits == 32 ? (uint64_t)((uint32_t)ua % (uint32_t)ub) : ua % ub;
        } else {
            r = (uint64_t)((int64_t)sval(ty, a) % (int64_t)sval(ty, b));
        }
        break;
    case ND_AND:
        r = ua & ub;
        break;
    case ND_OR:
        r = ua | ub;
        break;
    case ND_XOR:
        r = ua ^ ub;
        break;
    case ND_SHL:
        r = bits == 32 ? (uint64_t)((uint32_t)ua << sh) : ua << sh;
        break;
    case ND_SHR:
        if (ty->is_unsigned) {
            r = bits == 32 ? (uint64_t)((uint32_t)ua >> sh) : ua >> sh;
        } else {
            r = (uint64_t)((int64_t)sval(ty, a) >> sh);
        }
        break;
    }
    if (bits == 32) {
        r = (uint32_t)r;
    }
    return ty->kind == TY_BOOL ? (long)(r != 0) : canon(ty, (long)r);
}

static const int ops[] = {ND_ADD, ND_SUB, ND_MUL, ND_DIV, ND_MOD, ND_AND, ND_OR, ND_XOR, ND_SHL,
                          ND_SHR};
static const char *opname[] = {"add", "sub", "mul", "div", "mod", "and", "or", "xor", "shl", "shr"};
static Type *types[] = {ty_bool,    ty_char, ty_schar, ty_uchar, ty_short,
                        ty_ushort, ty_int,   ty_uint,  ty_long,  ty_ulong};
static const char *tyname[] = {"bool", "char", "schar", "uchar", "short",
                               "ushort", "int", "uint", "long", "ulong"};

static void label_here(char *name) {
    define_label(name);
}

/* the words of every case as one file, for a disassembler */
static int write_words(const char *path) {
    int fd = open_mode(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return 1;
    }
    long n = write(fd, all, (size_t)all_len * 4);
    close(fd);
    return n == (long)all_len * 4 ? 0 : 1;
}

int main(int argc, char **argv) {
    struct h_sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.handler = on_fault;
    sa.flags = 4; /* SA_SIGINFO */
    sigaction(4, &sa, NULL);  /* SIGILL */
    sigaction(7, &sa, NULL);  /* SIGBUS */
    sigaction(11, &sa, NULL); /* SIGSEGV */
    page = (uint32_t *)mmap(0, 65536, HT_PROT_RWX, HT_MAP_PRIVATE | HT_MAP_ANON, -1, 0);
    if ((long)page < 0 && (long)page > -4096) {
        printf("mmap of a page for code failed\n");
        return 2;
    }
    for (int i = 0; i < (int)sizeof(mem); i++) {
        mem[i] = (unsigned char)(i * 37 + 11);
    }
    in[2] = (long)mem;

    /* --- constants --- */
    static const int64_t consts[] = {
        0,     1,        -1,        2,        3,         7,         15,        16,
        0xff,  0x100,    0xffff,    0x10000,  0x7fff,    0x8000,    0x101,      0x10001,
        0x100000001LL, 0x80000000, 0xffffffff, -2147483648LL, 0x7fffffff, -65536, -65537,
        0x5555555555555555LL, 0x3333333333333333LL, 0x0f0f0f0f0f0f0f0fLL, 0x0000ffff0000ffffLL,
        0x00ff00ff00ff00ffLL, 0x7f8000007f800000LL, 0xfff0000000000000LL, 0x123456789abcdef0LL,
        INT64_MIN, INT64_MAX, -4096, 4096, 0x123456, 0x1234500000000000LL, 0x8000000000000001LL,
        0x0000000000ffffffLL, 0x00007ffffffffff000LL, 0xffffffff00000000LL, 0xffff000000000001LL,
        0x7fffffffffffLL, 0x4000000000000000LL, 0x7c00000000000000LL, 0x000000000000007fLL,
        0x8000800080008000LL, 0x01111111LL, 0xfedcba9876543210LL,
    };
    for (size_t i = 0; i < sizeof(consts) / sizeof(consts[0]); i++) {
        begin("load imm");
        e_load_imm(9, consts[i]);
        RUN1(9);
        expect(out[0], consts[i], "0x%llx", (unsigned long long)consts[i]);
        begin("load imm32");
        e_load_imm32(9, consts[i]);
        RUN1(9);
        expect(out[0], (long)(uint32_t)(uint64_t)consts[i], "0x%llx",
               (unsigned long long)consts[i]);
    }

    /* --- add and subtract, a constant --- */
    static const int64_t adds[] = {0,     1,      -1,   4095,  -4095, 4096,  -4096, 65536,
                                   70000, -70000, 1 << 20, 0x7fffffffffffffffLL, INT64_MIN};
    for (size_t i = 0; i < sizeof(adds) / sizeof(adds[0]); i++) {
        long a = 123456789;
        in[0] = a;
        begin("add imm");
        e_mov_reg(10, 0);
        e_add_imm(0, 10, adds[i]);
        RUN1(0);
        expect(out[0], (long)((uint64_t)a + (uint64_t)adds[i]), "%ld + %ld", a, (long)adds[i]);
        begin("sub imm");
        e_mov_reg(10, 0);
        e_sub_imm(0, 10, adds[i]);
        RUN1(0);
        expect(out[0], (long)((uint64_t)a - (uint64_t)adds[i]), "%ld - %ld", a, (long)adds[i]);
        /* the destination the register itself, the value in a scratch
         * register that a deeper one must leave alone */
        begin("add imm same");
        int r10 = take_scratch(-1);
        take_scratch(-1);
        e_mov_reg(r10, 0);
        e_add_imm(r10, r10, adds[i]);
        give_scratch();
        give_scratch();
        RUN1(r10);
        expect(out[0], (long)((uint64_t)a + (uint64_t)adds[i]), "same %ld", (long)adds[i]);
    }

    /* --- register moves and the shifted add --- */
    in[0] = 0x1122334455667788L;
    long twice = (long)((uint64_t)in[0] + (uint64_t)in[0]);
    begin("moves");
    e_mov_reg(10, 0);
    e_mov_reg(11, 10);
    e_add_reg(9, 10, 11);
    e_sub_reg(12, 11, 10);
    e_add_lsl(13, 10, 11, 0);
    e_add_lsl(14, 10, 11, 4);
    e_mov_reg(15, R_SP);
    RUN2(9, 15);
    expect(out[0], twice, "add reg");
    begin("moves 2");
    e_mov_reg(10, 0);
    e_mov_reg(11, 10);
    e_sub_reg(12, 11, 10);
    e_add_lsl(13, 10, 11, 0);
    e_add_lsl(14, 10, 11, 4);
    RUN3(12, 13, 14);
    expect(out[0], 0, "sub reg");
    expect(out[1], twice, "add lsl 0");
    expect(out[2], (long)((uint64_t)0x1122334455667788L + ((uint64_t)0x1122334455667788L << 4)),
           "add lsl 4");

    /* --- a move of a type: the low 32 bits alone for a narrow one, and then
     * what a parameter comes to in its register, made a value of its type ---
     */
    in[0] = 0xdeadbeeffedcba98L;
    in[1] = 0x0123456789abcdefL;
    for (int t = 0; t < (int)(sizeof(types) / sizeof(types[0])); t++) {
        for (int k = 0; k < 2; k++) {
            begin("typed move");
            e_stp_pre(19, 20);
            e_mov_typed(types[t], 19, k);
            int rr_[1] = {19};
            run_saved(rr_, 1);
            expect(out[0], types[t]->size == 8 ? in[k] : (long)(uint32_t)in[k], "%s from x%d",
                   tyname[t], k);
            begin("parameter");
            e_stp_pre(19, 20);
            e_mov_typed(types[t], 19, k);
            canon_narrow(types[t], 19);
            run_saved(rr_, 1);
            long want = types[t]->size == 8        ? in[k]
                        : types[t]->kind == TY_BOOL ? ((uint32_t)in[k] != 0)
                                                    : canon(types[t], (long)(uint32_t)in[k]);
            expect(out[0], want, "%s parameter from x%d", tyname[t], k);
        }
    }

    /* --- the operations, in the instruction when the constant fits --- */
    static const int64_t imms[] = {1,    2,    3,    4,     5,     6,     7,     9,    10,
                                   12,   15,   16,   17,    24,    31,    32,    33,   40,
                                   48,   63,   64,   100,   0xff,  0x100,  0x101,  0x7f,  0x40,
                                   127,  129,  255,  4095,  4096,  2047,  0xffff, 0x10000,
                                   0x10001, 0x100000001LL, 0x8000, 0x40000001LL, -1, -2, -3,
                                   -5,   -6,   -7,   -9,    -10,   -16,   -17,   -33,  -100,
                                   -0x7fffffffLL - 1, -4096, -0x100000001LL, -0x40000000LL};
    static const int64_t shifts[] = {1, 4, 7, 15, 16, 31, 32, 63};
    for (int t = 5; t < 10; t++) { /* int .. ulong */
        Type *ty = types[t];
        for (int o = 0; o < 10; o++) {
            int kind = ops[o];
            bool is_shift = kind == ND_SHL || kind == ND_SHR;
            const int64_t *list = is_shift ? shifts : imms;
            int n = is_shift ? 8 : (int)(sizeof(imms) / sizeof(imms[0]));
            for (int i = 0; i < n; i++) {
                long vals[3] = {0x7fffffffffffffffL, 12345, -12345};
                for (int k = 0; k < 3; k++) {
                    long a = canon(ty, vals[k]);
                    long b = canon(ty, list[i]);
                    begin("binop imm");
                    in[0] = a;
                    e_mov_reg(10, 0);
                    bool fit = e_binop_imm(kind, ty, 10, list[i]);
                    RUN1(10);
                    expect(out[0], fit ? opv(kind, ty, a, b) : a, "%s %s 0x%llx fit=%d",
                           tyname[t], opname[o], (unsigned long long)list[i], (int)fit);
                }
            }
        }
    }

    /* --- a multiplication, a division and a remainder by a constant, on
     * every integer type: in a shift and an add when the constant has the
     * shape for it, and by a multiply otherwise --- */
    static const int64_t muls[] = {0,    1,    2,     3,     5,     6,     7,     9,    10,
                                   12,   17,   24,    31,    32,    33,    100,   255,  4096,
                                   -1,   -2,   -3,    -5,    -6,    -7,    -9,    -16,  -100,
                                   -256, 1000, 65536, 65537, -32768};
    int nmuls = (int)(sizeof(muls) / sizeof(muls[0]));
    for (int t = 0; t < (int)(sizeof(types) / sizeof(types[0])); t++) {
        Type *ty = types[t];
        if (ty->kind == TY_BOOL) {
            continue;
        }
        for (int op = 0; op < 3; op++) {
            int kind = op == 0 ? ND_MUL : op == 1 ? ND_DIV : ND_MOD;
            for (int q = 0; q < nmuls; q++) {
                long vals[4] = {0x7fffffffffffffffL, 12345, -12345, INT64_MIN};
                for (int k = 0; k < 4; k++) {
                    long a = canon(ty, vals[k]);
                    long b = canon(ty, muls[q]);
                    if (op != 0 && b == 0) {
                        continue;
                    }
                    begin("mul div mod imm");
                    in[0] = a;
                    e_mov_reg(10, 0);
                    bool fit = e_binop_imm(kind, ty, 10, muls[q]);
                    RUN1(10);
                    expect(out[0], fit ? opv(kind, ty, a, b) : a, "%s %s 0x%llx on 0x%lx fit=%d",
                           tyname[t], op == 0 ? "mul" : op == 1 ? "div" : "mod",
                           (unsigned long long)muls[q], (unsigned long)a, (int)fit);
                }
            }
        }
    }

    /* --- the operations, register by register --- */
    for (int t = 0; t < 10; t++) {
        Type *ty = types[t];
        long av[] = {0x7fffffffffffffffL, 100, -100, 1, 0x123456789abcdef0L};
        long bv[] = {-3, 7, 0x5555555555555555L, 1, 2};
        for (int o = 0; o < 10; o++) {
            int kind = ops[o];
            for (int k = 0; k < 5; k++) {
                long a = canon(ty, av[k]);
                long b = canon(ty, bv[k]);
                begin("binop reg");
                in[0] = a;
                in[1] = b;
                e_mov_reg(10, 0);
                e_mov_reg(11, 1);
                e_binop_reg(kind, ty, 10, 11);
                RUN1(10);
                expect(out[0], opv(kind, ty, a, b), "%s %s %lx,%lx", tyname[t], opname[o],
                       (unsigned long)a, (unsigned long)b);
                /* the left operand in an argument register */
                begin("binop reg x0");
                e_mov_reg(0, 0);
                e_mov_reg(11, 1);
                e_binop_reg(kind, ty, 0, 11);
                RUN1(0);
                expect(out[0], opv(kind, ty, a, b), "x0 %s %s %lx,%lx", tyname[t], opname[o],
                       (unsigned long)a, (unsigned long)b);
                /* every scratch register in use before: a third register, for
                 * the quotient of a remainder, comes from one pushed away */
                begin("binop reg deep");
                for (int d = 0; d < 9; d++) {
                    take_scratch(-1);
                }
                e_mov_reg(17, 0);
                take_scratch(17);
                e_mov_reg(9, 1); /* the register the deepest slot was handed */
                e_binop_reg(kind, ty, 17, 9);
                give_scratch();
                RUN1(17);
                expect(out[0], opv(kind, ty, a, b), "deep %s %s %lx,%lx", tyname[t], opname[o],
                       (unsigned long)a, (unsigned long)b);
                for (int d = 0; d < 9; d++) {
                    give_scratch();
                }
            }
        }
    }

    /* --- comparisons --- */
    static const int conds[] = {0, 1, 3, 9, 10, 11, 12, 13};
    long cv[][2] = {{5, 5}, {5, 6}, {6, 5}, {-1, 1}, {0xffffffff, 1}, {-1, -5}, {0x80000000, 1}};
    for (int t = 6; t < 10; t++) {
        Type *ty = types[t];
        for (int c = 0; c < 8; c++) {
            if (ty->is_unsigned && conds[c] > 9) {
                continue; /* the generator compares unsigned with cc and ls */
            }
            for (int k = 0; k < 7; k++) {
                long a = canon(ty, cv[k][0]), b = canon(ty, cv[k][1]);
                long sa = sval(ty, a), sb = sval(ty, b);
                bool r = false;
                switch (conds[c]) {
                case 0: r = a == b; break;
                case 1: r = a != b; break;
                case 3: r = (uint64_t)a < (uint64_t)b; break;
                case 9: r = (uint64_t)a <= (uint64_t)b; break;
                case 10: r = sa >= sb; break;
                case 11: r = sa < sb; break;
                case 12: r = sa > sb; break;
                default: r = sa <= sb; break;
                }
                begin("cmp reg cset");
                in[0] = a;
                in[1] = b;
                e_mov_reg(10, 0);
                e_mov_reg(11, 1);
                gen_compare(ty, 10, 11);
                emit(0x9A9F07E0u | ((uint32_t)(conds[c] ^ 1) << 12) | 9u);
                RUN1(9);
                expect(out[0], r, "%s cond %d %lx,%lx", tyname[t], conds[c], (unsigned long)a,
                       (unsigned long)b);
            }
            static const int64_t ci[] = {5, 6, 0, -1, -5, 4095};
            for (int q = 0; q < 6; q++) {
                long a = canon(ty, 100);
                long cc = canon(ty, ci[q]);
                long sa = sval(ty, a), sc = sval(ty, cc);
                bool r = false;
                switch (conds[c]) {
                case 0: r = a == cc; break;
                case 1: r = a != cc; break;
                case 3: r = (uint64_t)a < (uint64_t)cc; break;
                case 9: r = (uint64_t)a <= (uint64_t)cc; break;
                case 10: r = sa >= sc; break;
                case 11: r = sa < sc; break;
                case 12: r = sa > sc; break;
                default: r = sa <= sc; break;
                }
                begin("cmp imm cset");
                in[0] = a;
                e_mov_reg(10, 0);
                bool fit = e_cmp_imm(ty, 10, ci[q]);
                emit(0x9A9F07E0u | ((uint32_t)(conds[c] ^ 1) << 12) | 9u);
                RUN1(9);
                expect(out[0], fit ? r : out[0], "%s cond %d vs %lx fit=%d", tyname[t], conds[c],
                       (unsigned long)cc, (int)fit);
            }
        }
    }

    /* --- casts, from what sits in a register of one type to another --- */
    static Node cn, cl;
    cl.kind = ND_NUM;
    cn.kind = ND_CAST;
    cn.lhs = &cl;
    for (int f = 0; f < 10; f++) {
        cl.ty = types[f];
        for (int t = 0; t < 10; t++) {
            cn.ty = types[t];
            long raws[] = {0, 1, -1, 0x80, 0xff, 0x7f, 0x8000, 0xffff, 0x7fff, 0x80000000,
                           0xffffffff, 0x123456789abcdef0L, 0xffffffffffffff85L};
            for (int k = 0; k < 13; k++) {
                long v = canon(types[f], raws[k]);
                long sv = types[f]->kind == TY_BOOL ? (v != 0) : sval(types[f], v);
                long want = types[t]->kind == TY_BOOL ? (sv != 0) : canon(types[t], sv);
                begin("cast");
                in[0] = v;
                e_mov_reg(10, 0);
                gen_cast(&cn, 10);
                RUN1(10);
                expect(out[0], want, "(%s)%s 0x%lx", tyname[t], tyname[f], (unsigned long)v);
            }
        }
    }

    /* --- what a call leaves: the bits above a narrow result made nothing --- */
    for (int t = 0; t < 10; t++) {
        begin("canon result");
        in[0] = 0xabcdef12ffffff85L;
        e_mov_reg(10, 0);
        canon_result(types[t], 10);
        RUN1(10);
        /* a bool comes back 0 or 1, whatever byte the callee left */
        expect(out[0],
               types[t]->size == 8 ? in[0]
                                   : types[t]->kind == TY_BOOL ? 1 : canon(types[t], 0xffffff85L),
               "%s", tyname[t]);
    }

    /* --- loads and stores of every type at many offsets --- */
    static const int64_t offs[] = {0,     1,    3,     8,     100,   4088,  8184,
                                   16376, 32760, 32768, -8,    -16,   65528};
    static const long vals[] = {-1, 0, 0x7f, 0x80, 0xff, 0x1234, -32768, 0x7fffffff,
                               -2147483648LL, 0x123456789abcdef0L, INT64_MIN};
    for (int t = 0; t < 10; t++) {
        Type *ty = types[t];
        long mask = ty->size == 8 ? -1L : (1L << (ty->size * 8)) - 1;
        for (size_t o = 0; o < sizeof(offs) / sizeof(offs[0]); o++) {
            unsigned char *at = mem + 65536 + offs[o];
            for (size_t k = 0; k < sizeof(vals) / sizeof(vals[0]); k++) {
                long v = canon(ty, vals[k]);
                memset(mem, 0xee, sizeof(mem));
                in[0] = (long)(mem + 65536);
                in[1] = v;
                begin("store at");
                int rb = take_scratch(-1), rv = take_scratch(-1);
                e_mov_reg(rb, 0);
                e_mov_reg(rv, 1);
                gen_store_at(ty, rb, offs[o], rv);
                give_scratch();
                give_scratch();
                RUN1(11);
                long got = 0;
                memcpy(&got, at, (size_t)ty->size);
                expect(got, v & mask, "%s at %ld = %lx", tyname[t], (long)offs[o],
                       (unsigned long)v);
                /* the bytes beside it are as they were */
                expect((long)((uint32_t)at[-1] | (uint32_t)at[-2] << 8 |
                              (uint32_t)at[ty->size] << 16 | (uint32_t)at[ty->size + 1] << 24),
                       0xeeeeeeeeL, "%s at %ld: bytes beside", tyname[t], (long)offs[o]);
                /* a load, from the pattern */
                for (int i = 0; i < (int)sizeof(mem); i++) {
                    mem[i] = (unsigned char)(i * 37 + 11);
                }
                long raw = 0;
                memcpy(&raw, at, (size_t)ty->size);
                /* the base in a scratch register and the value in an argument
                 * register; then with every other scratch register taken
                 * before them, so the offset's own register is pushed off one */
                for (int deep = 0; deep < 2; deep++) {
                    begin("load at");
                    int taken = deep ? 8 : 0;
                    for (int d = 0; d < taken; d++) {
                        take_scratch(-1);
                    }
                    int rbase = take_scratch(-1);
                    e_mov_reg(rbase, 0);
                    int rt = deep ? 0 : 1;
                    if (deep) {
                        take_scratch(rbase);
                        take_scratch(rbase);
                    }
                    gen_load_at(ty, rbase, offs[o], rt);
                    if (rt == 0) {
                        e_mov_reg(1, 0); /* x0 is given back to a deeper slot */
                        rt = 1;
                    }
                    for (int d = 0; d < taken + (deep ? 3 : 1); d++) {
                        give_scratch();
                    }
                    RUN1(rt);
                    expect(out[0], canon(ty, raw), "%s from %ld, deep %d", tyname[t],
                           (long)offs[o], deep);
                }
            }
        }
        /* through an index */
        for (int by = 0; by < 2; by++) {
            for (long idx = 0; idx < 9; idx++) {
                long addr = (long)mem + (idx << (by ? size_shift(ty) : 0));
                long raw = 0;
                memcpy(&raw, (void *)addr, (size_t)ty->size);
                in[0] = (long)mem;
                in[1] = idx;
                begin("load indexed");
                e_mov_reg(10, 0);
                e_mov_reg(11, 1);
                gen_ls_indexed(ty, true, 10, 11, by != 0, 9);
                RUN1(9);
                expect(out[0], canon(ty, raw), "%s idx %ld by %d", tyname[t], idx, by);
                memset(mem, 0xee, sizeof(mem));
                long v = canon(ty, vals[t + 1]);
                in[2] = v;
                begin("store indexed");
                e_mov_reg(10, 0);
                e_mov_reg(11, 1);
                e_mov_reg(9, 2);
                gen_ls_indexed(ty, false, 10, 11, by != 0, 9);
                RUN1(11);
                long got = 0;
                memcpy(&got, (void *)addr, (size_t)ty->size);
                expect(got, v & mask, "%s idx %ld by %d, store", tyname[t], idx, by);
            }
        }
    }

    /* --- pairs --- */
    in[1] = 0x1122334455667788L;
    in[3] = 0x99aabbccddeeff00L;
    for (int mode = 0; mode < 2; mode++) {
        for (int steps = -4; steps <= 3; steps++) {
            if (mode == 1 && steps == 0) {
                continue;
            }
            in[0] = (long)(mem + 1000);
            memset(mem, 0xee, sizeof(mem));
            begin("pair store");
            e_mov_reg(10, 0);
            e_mov_reg(11, 1);
            e_mov_reg(13, 3);
            e_pair(mode, false, 11, 13, 10, steps);
            RUN1(10);
            long g0 = 0, g1 = 0;
            memcpy(&g0, mem + 1000 + 8 * steps, 8); /* mode 1 stores at the base */
            memcpy(&g1, mem + 1000 + 8 * steps + 8, 8);
            if (mode == 1) {
                memcpy(&g0, mem + 1000, 8);
                memcpy(&g1, mem + 1008, 8);
            }
            expect(g0, in[1], "stp mode %d steps %d", mode, steps);
            expect(g1, in[3], "stp mode %d steps %d", mode, steps);
            if (mode == 1) {
                expect(out[0], (long)(mem + 1000 + 8 * steps), "base after stp %d", steps);
            }
            begin("pair load");
            e_mov_reg(10, 0);
            e_pair(mode, true, 11, 13, 10, steps);
            RUN3(11, 13, 10);
            expect(out[0], in[1], "ldp mode %d steps %d", mode, steps);
            expect(out[1], in[3], "ldp mode %d steps %d", mode, steps);
            if (mode == 1) {
                expect(out[2], (long)(mem + 1000 + 8 * steps), "base after ldp %d", steps);
            }
        }
    }

    /* --- the stack --- */
    in[0] = 0x123456789abcdef0L;
    in[1] = 0x0fedcba987654321L;
    in[3] = 0x5555aaaa5555aaaaL;
    begin("stack");
    e_mov_reg(10, 0);
    e_mov_reg(11, 1);
    e_mov_reg(13, 3);
    e_push_xreg(10);
    e_stp_pre(11, 13);
    e_ldp_post(11, 13);
    e_pop(9);
    RUN3(9, 11, 13);
    expect(out[0], in[0], "push/pop");
    expect(out[1], in[1], "stp/ldp");
    expect(out[2], in[3], "stp/ldp");

    /* --- the registers in use around a call: saved before it and back after
     * it, and past the ninth slot a register pushed off for the deeper ones
     * --- */
    for (int n = 1; n <= 12; n++) {
        for (int skip = 0; skip < 2; skip++) {
            begin("live");
            int regs[12];
            for (int i = 0; i < n; i++) {
                regs[i] = take_scratch(-1);
                e_load_imm(regs[i], 1000 + i);
            }
            int dst = skip ? regs[0] : -1;
            int saved[MAX_SLOTS];
            int nsaved = live_for_call(dst, saved);
            push_regs(saved, nsaved);
            for (int i = 0; i < 9; i++) {
                e_load_imm(R_X9 + i, 0);
            }
            pop_regs(saved, nsaved);
            /* what each register shows: the value of the last slot in it,
             * when that slot was not pushed onto the stack for a deeper one
             * and its register is not the call's destination */
            long want[12];
            for (int i = 0; i < n; i++) {
                int last = i;
                for (int j = i + 1; j < n; j++) {
                    if (regs[j] == regs[i]) {
                        last = j;
                    }
                }
                want[i] = regs[i] == dst ? 0 : 1000 + last;
            }
            /* the stack as the function found it: a register pushed off for a
             * deeper slot is left there, as no deeper slot is given back */
            int pushes = 0;
            for (int d = 0; d < n; d++) {
                if (slot_gave[d] >= 0 && !slot_gave_empty[d]) {
                    pushes++;
                }
            }
            if (pushes) {
                e_add_imm(R_SP, R_SP, 16 * pushes);
            }
            run(regs, n);
            for (int i = 0; i < n; i++) {
                expect(out[i], want[i], "%d in use, dst %d, slot %d", n, dst, i);
            }
        }
    }

    /* --- a slot that holds nothing: not saved around a call, the first to
     * give its register, and pushed for nothing when it does --- */
    for (int n = 1; n <= N_SCRATCH + 3; n++) {
        begin("nothing held");
        int regs[16];
        /* the first is as a statement's register is: empty from before its
         * expression is made in it */
        regs[0] = take_scratch(-1);
        scratch_empty(regs[0]);
        for (int i = 1; i < n; i++) {
            regs[i] = take_scratch(-1);
        }
        int saved[MAX_SLOTS];
        int nsaved = live_for_call(regs[n - 1], saved);
        /* those in their registers with a value waited for, but not the last, which is the call's own */
        int want = 0;
        for (int i = 1; i < n - 1; i++) {
            bool in_register = true;
            for (int j = i + 1; j < n; j++) {
                in_register = in_register && regs[j] != regs[i];
            }
            want += in_register;
        }
        expect(nsaved, want, "%d slots, the first holding nothing", n);
        scratch_top = 0;
        for (int held = 0; held < 2; held++) {
            /* every register in use, then one more: a register is pushed for
             * it, or nothing is when the slot that gives it held nothing */
            begin(held ? "all held, giving" : "nothing held, giving");
            for (int i = 0; i < n_scratch; i++) {
                take_scratch(-1);
            }
            if (!held) {
                scratch_empty(scratch_regs[0]);
            }
            int t = take_scratch(scratch_regs[1]);
            int pushed = codelen;
            give_scratch();
            int popped = codelen - pushed;
            expect(pushed + popped, held ? 2 : 0, "%d registers in use, %s", n_scratch,
                   held ? "all holding" : "the first holding nothing");
            expect(t, scratch_regs[0], "... and it is the first register");
            scratch_top = 0;
        }
    }

    /* --- branches --- */
    for (int k = 0; k < 3; k++) {
        long v = k == 0 ? 0 : (k == 1 ? 1 : -1);
        in[0] = v;
        for (int nz = 0; nz < 2; nz++) {
            begin("cbz");
            e_mov_reg(10, 0);
            branch_zero(10, (char *)"L", nz != 0);
            e_load_imm(9, 1);
            branch_to((char *)"M", false, 0, false);
            label_here((char *)"L");
            e_load_imm(9, 2);
            label_here((char *)"M");
            resolve_jumps();
            RUN1(9);
            expect(out[0], ((v != 0) == (nz != 0)) ? 2 : 1, "cbnz %d on %ld", nz, v);
        }
        /* backward: a loop of five */
        begin("backward");
        e_mov_reg(10, 0);
        e_load_imm(9, 0);
        label_here((char *)"L");
        e_add_imm(9, 9, 1);
        e_cmp_imm(ty_long, 9, 5);
        branch_to((char *)"L", true, 11 /* lt */, false);
        branch_to((char *)"M", false, 0, false);
        label_here((char *)"N");
        e_load_imm(9, 99);
        label_here((char *)"M");
        resolve_jumps();
        RUN1(9);
        expect(out[0], 5, "loop");
        /* every condition the generator names, against zero */
        static const int allc[] = {0, 1, 2, 3, 4, 5, 8, 9, 10, 11, 12, 13};
        for (int q = 0; q < 12; q++) {
            int c = allc[q];
            bool r = false;
            switch (c) {
            case 0: r = v == 0; break;
            case 1: r = v != 0; break;
            case 2: r = true; break;  /* cs */
            case 3: r = false; break; /* cc */
            case 4: r = v < 0; break;
            case 5: r = v >= 0; break;
            case 8: r = (uint64_t)v > 0; break;
            case 9: r = (uint64_t)v <= 0; break;
            case 10: r = v >= 0; break;
            case 11: r = v < 0; break;
            case 12: r = v > 0; break;
            default: r = v <= 0; break;
            }
            begin("b.cond");
            e_mov_reg(10, 0);
            e_cmp_imm(ty_long, 10, 0);
            branch_to((char *)"L", true, c, false);
            e_load_imm(9, 0);
            branch_to((char *)"M", false, 0, false);
            label_here((char *)"L");
            e_load_imm(9, 1);
            label_here((char *)"M");
            resolve_jumps();
            RUN1(9);
            expect(out[0], r ? 1 : 0, "cond %d on %ld vs 0", c, v);
            /* the same branch inverted */
            begin("b.cond inverted");
            e_mov_reg(10, 0);
            e_cmp_imm(ty_long, 10, 0);
            branch_to((char *)"L", true, c ^ 1, false);
            e_load_imm(9, 0);
            branch_to((char *)"M", false, 0, false);
            label_here((char *)"L");
            e_load_imm(9, 1);
            label_here((char *)"M");
            resolve_jumps();
            RUN1(9);
            expect(out[0], r ? 0 : 1, "cond %d inverted on %ld", c, v);
        }
    }

    /* --- a variable in a register where a branch reads it, and one compared
     * with another --- */
    for (int k = 0; k < 3; k++) {
        long v = k == 0 ? 0 : (k == 1 ? 1 : -1);
        in[0] = v;
        in[1] = -1;
        for (int nz = 0; nz < 2; nz++) {
            begin("cbz x19");
            e_stp_pre(19, 20);
            e_mov_typed(ty_long, 19, 0);
            branch_zero(19, (char *)"L", nz != 0);
            e_load_imm(9, 1);
            branch_to((char *)"M", false, 0, false);
            label_here((char *)"L");
            e_load_imm(9, 2);
            label_here((char *)"M");
            resolve_jumps();
            int rr_[1] = {9};
            run_saved(rr_, 1);
            expect(out[0], ((v != 0) == (nz != 0)) ? 2 : 1, "cbz x19 %d on %ld", nz, v);
        }
        begin("cmp x19, x20");
        e_stp_pre(19, 20);
        e_mov_typed(ty_long, 19, 0);
        e_mov_typed(ty_long, 20, 1);
        gen_compare(ty_long, 19, 20);
        emit(0x9A9F07E0u | (11u << 12) | 9u); /* cset x9, ge */
        resolve_jumps();
        int rr_[1] = {9};
        run_saved(rr_, 1);
        expect(out[0], v >= -1, "x19 >= x20 on %ld", v);
    }

    /* --- the start and the end of a function: every number of locals kept in
     * registers, a frame of either size and of the three sizes round the most
     * the one instruction can say (496 and 512 bytes it makes with a store and
     * a load that carry the frame, 528 with a subtract and an add; 512 is
     * signed and fits the store, not the load), the caller's stack arguments
     * read back at [x29 + frame], a local written above the saved registers,
     * and sp where it was when the end was reached ---
     */
    static const long args[8] = {100, 101, 102, 103, 104, 105, 106, 107};
    static const int64_t frames[] = {0, 496, 512, 528, -1};
    static const char *const frame_names[] = {"a small frame", "a frame of 496 bytes",
                                             "a frame of 512 bytes", "a frame of 528 bytes",
                                             "a large frame"};
    for (int nregs = 0; nregs <= N_LOCAL_REGS; nregs++) {
        for (int sz = 0; sz < 5; sz++) {
            int64_t save = align_to(nregs * 8, 16);
            const char *fname = frame_names[sz];
            int64_t frame = frames[sz] > 0   ? frames[sz]
                            : frames[sz] < 0 ? align_to(16 + save + 600, 16)
                                             : align_to(16 + save + 16, 16);
            for (int i = 0; i < 8; i++) {
                in[i] = args[i];
            }
            begin("function");
            /* two stack arguments of the caller's */
            e_sub_imm(R_SP, R_SP, 32);
            e_load_imm(9, 777);
            gen_store_at(ty_long, R_SP, 0, 9);
            e_load_imm(9, 888);
            gen_store_at(ty_long, R_SP, 8, 9);
            gen_prologue(frame, nregs);
            for (int i = 0; i < nregs; i++) {
                if (i < 8) {
                    e_mov_typed(ty_long, FIRST_LOCAL_REG + i, i);
                } else {
                    e_load_imm(FIRST_LOCAL_REG + i, 1000 + i);
                }
            }
            /* a local in the first slot above the saved registers */
            e_load_imm(9, 4242);
            gen_store_at(ty_long, R_X29, 16 + save, 9);
            for (int i = 0; i < nregs; i++) {
                e_add_imm(FIRST_LOCAL_REG + i, FIRST_LOCAL_REG + i, 1);
            }
            for (int i = 0; i < nregs; i++) {
                store_out(i, FIRST_LOCAL_REG + i);
            }
            gen_load_at(ty_long, R_X29, 16 + save, 9);
            store_out(nregs, 9);
            gen_load_at(ty_long, R_X29, frame, 10);
            store_out(nregs + 1, 10);
            gen_load_at(ty_long, R_X29, frame + 8, 11);
            store_out(nregs + 2, 11);
            /* where sp is to be once the end is come past: the frame and the
             * two stack arguments below it; x8 and x9 live through the end */
            e_mov_reg(9, R_SP);
            e_add_imm(9, 9, frame + 32);
            gen_epilogue(frame, nregs);
            e_add_imm(R_SP, R_SP, 32);
            e_mov_reg(8, R_SP);
            e_binop_reg(ND_SUB, ty_long, 9, 8);
            /* sp put right were it not, so that what is wrong is told, not
             * suffered: register 31 is sp where an add reads it, and zr where
             * a subtract would */
            e_binop_reg(ND_ADD, ty_long, R_SP, 9);
            store_out(nregs + 3, 9);
            emit(0xD65F03C0u); /* ret */
            call_case();
            for (int i = 0; i < nregs; i++) {
                /* the eighth argument of the function that runs a case is out[] */
                expect(out[i], (i < 7 ? args[i] : i == 7 ? (long)out : 1000 + i) + 1,
                       "%d registers, %s, x%d", nregs, fname, FIRST_LOCAL_REG + i);
            }
            expect(out[nregs], 4242, "%d registers, %s, the local", nregs, fname);
            expect(out[nregs + 1], 777, "%d registers, %s, stack argument 9", nregs, fname);
            expect(out[nregs + 2], 888, "%d registers, %s, stack argument 10", nregs, fname);
            expect(out[nregs + 3], 0, "%d registers, %s, sp after the end", nregs, fname);
        }
    }
    in[2] = (long)mem;

    /* --- the block copy: every size round the boundaries of its ways, the
     * two addresses kept or walked, and with the four registers a function
     * that calls nothing keeps for its locals gone --- */
    static const int64_t sizes[] = {1,   2,   3,   4,   5,   7,   8,    9,    15,   16,   17,
                                    23,  24,  31,  32,  33,  47,  48,   63,   64,   65,   72,
                                    80,  95,  96,  97,  100, 127, 128,  129,  200,  256,  1000};
    in[0] = (long)(mem + 1000);
    in[1] = (long)(mem + 8000);
    for (int q = 0; q < (int)(sizeof(sizes) / sizeof(sizes[0])); q++) {
        int64_t size = sizes[q];
        for (int live = 0; live < 2; live++) {
            for (int few = 0; few < 2; few++) {
                memset(mem, 0xee, sizeof(mem));
                for (int64_t i = 0; i < size; i++) {
                    mem[1000 + i] = (unsigned char)(i * 7 + 1);
                }
                begin("block copy");
                /* the two addresses as the generator has them: taken from the
                 * registers an expression uses, the source the deeper one */
                n_scratch = few ? N_SCRATCH - N_LEAF_REGS : N_SCRATCH;
                int src = take_scratch(-1);
                int dst = take_scratch(src);
                e_mov_reg(src, 0);
                e_mov_reg(dst, 1);
                gen_block_copy(dst, src, size, live != 0);
                n_scratch = N_SCRATCH;
                resolve_jumps();
                int left = scratch_top; /* the two of the addresses, and nothing of the copy */
                RUN2(src, dst);
                give_scratch();
                give_scratch();
                expect(memcmp(mem + 8000, mem + 1000, (size_t)size) == 0, 1,
                       "size %ld, %s, %d registers for expressions", (long)size,
                       live ? "the addresses kept" : "the addresses walked",
                       few ? N_SCRATCH - N_LEAF_REGS : N_SCRATCH);
                expect(mem[8000 + size], 0xee, "size %ld: the byte after it", (long)size);
                expect(mem[8000 + size + 1], 0xee, "size %ld: the second byte after it",
                       (long)size);
                expect(mem[1000 + size], 0xee, "size %ld: the source past its end", (long)size);
                expect(left, 2, "size %ld: the copy gave back what it took", (long)size);
                if (live) {
                    expect(out[0], in[0], "size %ld: the source address kept", (long)size);
                    expect(out[1], in[1], "size %ld: the destination address kept", (long)size);
                }
            }
        }
    }

    printf("%d cases, %d failed\n", ncase, nfail);
    if (argc > 1 && write_words(argv[1])) {
        printf("could not write %s\n", argv[1]);
        return 3;
    }
    return nfail ? 1 : 0;
}
