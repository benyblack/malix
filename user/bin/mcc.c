/*
 * mcc — Malix Self-Hosting C-to-AArch64-ELF64 Compiler
 *
 * Compiles a clean C subset directly into standalone AArch64 ELF64 executables
 * linked at 0x00400000 with an embedded Malix syscall + printf runtime.
 * Usage: mcc <input.c> [-o <output>]
 */

#include "ulibc.h"

#define ELF_BASE_VA   0x00400000UL
#define ELF_HDR_SIZE  0x100UL  /* 64-byte Ehdr + 56-byte Phdr, aligned to 256 bytes */

#define MAX_SRC       65536
#define MAX_TOKENS    16384
#define MAX_CODE      16384    /* 16384 instructions = 64 KiB */
#define MAX_DATA      32768    /* rodata + globals */
#define MAX_FUNCS     128
#define MAX_GLOBALS   128
#define MAX_LOCALS    128
#define MAX_MACROS    128
#define MAX_PATCHES   4096
#define MAX_LOOP_BRK  64

/* --- ELF64 definitions --- */
struct elf64_ehdr {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct elf64_phdr {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
};

/* --- Lexer --- */
enum tok_kind {
    TK_EOF = 0,
    TK_NUM, TK_STR, TK_IDENT,
    TK_INT, TK_LONG, TK_CHAR, TK_VOID,
    TK_IF, TK_ELSE, TK_WHILE, TK_FOR, TK_RETURN, TK_BREAK, TK_CONTINUE, TK_SIZEOF,
    TK_LPAREN, TK_RPAREN, TK_LBRACE, TK_RBRACE, TK_LBRACK, TK_RBRACK,
    TK_SEMI, TK_COMMA, TK_QUEST, TK_COLON,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_PERCENT,
    TK_AMP, TK_PIPE, TK_CARET, TK_TILDE, TK_BANG,
    TK_ASSIGN, TK_PLUSEQ, TK_MINUSEQ, TK_STAREQ, TK_SLASHEQ,
    TK_INC, TK_DEC,
    TK_EQ, TK_NE, TK_LT, TK_LE, TK_GT, TK_GE,
    TK_ANDAND, TK_OROR, TK_SHL, TK_SHR,
};

struct token {
    enum tok_kind kind;
    int64_t       num;
    uint32_t      str_off;  /* offset in string pool */
    uint32_t      str_len;
    int           line;
};

struct macro {
    char    name[48];
    int64_t val;
};

/* --- Types --- */
struct ctype {
    int base;       /* 0=void, 1=char, 2=int/long */
    int ptr;        /* pointer indirection depth */
    int array_len;  /* >0 for arrays */
};

struct symbol {
    char         name[48];
    struct ctype ty;
    int64_t      offset; /* local: negative offset from x29; global: offset in data_buf */
    bool         is_global;
};

struct func_sym {
    char     name[48];
    uint32_t code_idx;   /* instruction index in code_buf */
    bool     defined;
    bool     is_builtin;
    int      nparams;
};

struct patch {
    uint32_t inst_idx;
    int      kind;       /* 0 = BL to func_idx, 1 = MOVZ/MOVK 64-bit data VA */
    uint32_t target;     /* func_idx or data_off */
};

/* --- Static compiler state (.bss = 0 bytes on disk) --- */
static char            src_buf[MAX_SRC];
static struct token    tokens[MAX_TOKENS];
static int             ntokens;
static int             tpos;
static char            str_pool[MAX_DATA];
static uint32_t        str_pool_len;

static struct macro    macros[MAX_MACROS];
static int             nmacros;

static uint32_t        code_buf[MAX_CODE];
static uint32_t        code_len;
static uint8_t         data_buf[MAX_DATA];
static uint32_t        data_len;

static struct func_sym funcs[MAX_FUNCS];
static int             nfuncs;
static struct symbol   globals[MAX_GLOBALS];
static int             nglobals;
static struct symbol   locals[MAX_LOCALS];
static int             nlocals;
static int64_t         local_stack_sz;

static struct patch    patches[MAX_PATCHES];
static int             npatches;

static uint32_t        loop_brk[MAX_LOOP_BRK];
static int             loop_brk_depth[MAX_LOOP_BRK];
static int             nloop_brk;
static uint32_t        loop_cont_target[16];
static int             loop_depth;

static int             cur_func_epilogue_patches[64];
static int             ncur_epilogue;

/* Runtime built-in instruction indices */
static uint32_t rt_syscall_idx;
static uint32_t rt_exit_idx;
static uint32_t rt_write_idx;
static uint32_t rt_read_idx;
static uint32_t rt_open_idx;
static uint32_t rt_close_idx;
static uint32_t rt_getpid_idx;
static uint32_t rt_putchar_idx;
static uint32_t rt_strlen_idx;
static uint32_t rt_puts_idx;
static uint32_t rt_print_int_idx;
static uint32_t rt_print_hex_idx;
static uint32_t rt_printf_idx;

static void fatal(int line, const char *msg) {
    dprintf(STDERR_FILENO, "mcc: error (line %d): %s\n", line, msg);
    exit(1);
}

static uint32_t pool_add(const char *s, size_t len) {
    if (str_pool_len + len + 1 >= MAX_DATA) {
        fatal(0, "string pool overflow");
    }
    uint32_t off = str_pool_len;
    memcpy(str_pool + off, s, len);
    str_pool[off + len] = '\0';
    str_pool_len += (uint32_t)len + 1U;
    return off;
}

static uint32_t data_alloc(size_t len, size_t align) {
    data_len = (uint32_t)((data_len + align - 1UL) & ~(align - 1UL));
    if (data_len + len >= MAX_DATA) {
        fatal(0, "data section overflow");
    }
    uint32_t off = data_len;
    memset(data_buf + off, 0, len);
    data_len += (uint32_t)len;
    return off;
}

/* --- AArch64 Emitter --- */
static void emit(uint32_t inst) {
    if (code_len >= MAX_CODE) {
        fatal(0, "code buffer overflow");
    }
    code_buf[code_len++] = inst;
}

static void emit_mov_reg(int rd, int rm) {
    emit(0xAA0003E0U | ((uint32_t)rm << 16) | (uint32_t)rd);
}

static void emit_movz(int rd, uint16_t imm16, int hw) {
    emit(0xD2800000U | ((uint32_t)hw << 21) | ((uint32_t)imm16 << 5) | (uint32_t)rd);
}

static void emit_movk(int rd, uint16_t imm16, int hw) {
    emit(0xF2800000U | ((uint32_t)hw << 21) | ((uint32_t)imm16 << 5) | (uint32_t)rd);
}

static void emit_load_imm64(int rd, uint64_t val) {
    emit_movz(rd, (uint16_t)(val & 0xFFFFU), 0);
    if ((val >> 16) & 0xFFFFU) emit_movk(rd, (uint16_t)((val >> 16) & 0xFFFFU), 1);
    if ((val >> 32) & 0xFFFFU) emit_movk(rd, (uint16_t)((val >> 32) & 0xFFFFU), 2);
    if ((val >> 48) & 0xFFFFU) emit_movk(rd, (uint16_t)((val >> 48) & 0xFFFFU), 3);
}

static void emit_load_data_addr(int rd, uint32_t data_off) {
    if (npatches >= MAX_PATCHES) fatal(0, "patch overflow");
    patches[npatches].inst_idx = code_len;
    patches[npatches].kind     = 1;
    patches[npatches].target   = data_off;
    npatches++;
    /* Reserve 2 instructions (MOVZ + MOVK) for 32-bit VA near 0x00400000 */
    emit_movz(rd, 0, 0);
    emit_movk(rd, 0, 1);
}

static void emit_add_imm(int rd, int rn, uint32_t imm12) {
    emit(0x91000000U | ((imm12 & 0xFFFU) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_sub_imm(int rd, int rn, uint32_t imm12) {
    emit(0xD1000000U | ((imm12 & 0xFFFU) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_add_reg(int rd, int rn, int rm) {
    emit(0x8B000000U | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_sub_reg(int rd, int rn, int rm) {
    emit(0xCB000000U | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_mul(int rd, int rn, int rm) {
    emit(0x9B007C00U | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_sdiv(int rd, int rn, int rm) {
    emit(0x9AC00C00U | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_msub(int rd, int rn, int rm, int ra) {
    emit(0x9B008000U | ((uint32_t)rm << 16) | ((uint32_t)ra << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_and(int rd, int rn, int rm) {
    emit(0x8A000000U | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_orr(int rd, int rn, int rm) {
    emit(0xAA000000U | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_eor(int rd, int rn, int rm) {
    emit(0xCA000000U | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_lslv(int rd, int rn, int rm) {
    emit(0x9AC02000U | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_asrv(int rd, int rn, int rm) {
    emit(0x9AC02800U | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void emit_cmp_reg(int rn, int rm) {
    emit(0xEB00001FU | ((uint32_t)rm << 16) | ((uint32_t)rn << 5));
}

static void emit_cmp_imm(int rn, uint32_t imm12) {
    emit(0xF100001FU | ((imm12 & 0xFFFU) << 10) | ((uint32_t)rn << 5));
}

static void emit_cset(int rd, uint32_t cond) {
    emit(0x9A9F07E0U | (((cond ^ 1U) & 0xFU) << 12) | (uint32_t)rd);
}

static void emit_ldr64(int rt, int rn) {
    emit(0xF9400000U | ((uint32_t)rn << 5) | (uint32_t)rt);
}

static void emit_str64(int rt, int rn) {
    emit(0xF9000000U | ((uint32_t)rn << 5) | (uint32_t)rt);
}

static void emit_ldrb(int rt, int rn) {
    emit(0x39400000U | ((uint32_t)rn << 5) | (uint32_t)rt);
}

static void emit_strb(int rt, int rn) {
    emit(0x39000000U | ((uint32_t)rn << 5) | (uint32_t)rt);
}

static void emit_push(int rt) {
    emit(0xF81F0FE0U | (uint32_t)rt); /* str xt, [sp, #-16]! */
}

static void emit_pop(int rt) {
    emit(0xF84107E0U | (uint32_t)rt); /* ldr xt, [sp], #16 */
}

static void emit_b(int32_t rel_insts) {
    emit(0x14000000U | ((uint32_t)rel_insts & 0x03FFFFFFU));
}

static void emit_bl(int32_t rel_insts) {
    emit(0x94000000U | ((uint32_t)rel_insts & 0x03FFFFFFU));
}

static void emit_cbz(int rt, int32_t rel_insts) {
    emit(0xB4000000U | (((uint32_t)rel_insts & 0x7FFFFU) << 5) | (uint32_t)rt);
}

static void emit_cbnz(int rt, int32_t rel_insts) {
    emit(0xB5000000U | (((uint32_t)rel_insts & 0x7FFFFU) << 5) | (uint32_t)rt);
}

static void emit_b_cond(uint32_t cond, int32_t rel_insts) {
    emit(0x54000000U | (((uint32_t)rel_insts & 0x7FFFFU) << 5) | (cond & 0xFU));
}

static void patch_b(uint32_t at, uint32_t target) {
    int32_t rel = (int32_t)target - (int32_t)at;
    code_buf[at] = 0x14000000U | ((uint32_t)rel & 0x03FFFFFFU);
}

static void patch_cbz(uint32_t at, int rt, uint32_t target) {
    int32_t rel = (int32_t)target - (int32_t)at;
    code_buf[at] = 0xB4000000U | (((uint32_t)rel & 0x7FFFFU) << 5) | (uint32_t)rt;
}

static void patch_cbnz(uint32_t at, int rt, uint32_t target) {
    int32_t rel = (int32_t)target - (int32_t)at;
    code_buf[at] = 0xB5000000U | (((uint32_t)rel & 0x7FFFFU) << 5) | (uint32_t)rt;
}

static void emit_call_func(int func_idx) {
    if (npatches >= MAX_PATCHES) fatal(0, "patch overflow");
    patches[npatches].inst_idx = code_len;
    patches[npatches].kind     = 0;
    patches[npatches].target   = (uint32_t)func_idx;
    npatches++;
    emit_bl(0);
}

static int find_or_add_func(const char *name) {
    for (int i = 0; i < nfuncs; i++) {
        if (strcmp(funcs[i].name, name) == 0) {
            return i;
        }
    }
    if (nfuncs >= MAX_FUNCS) fatal(0, "too many functions");
    int idx = nfuncs++;
    memset(&funcs[idx], 0, sizeof(funcs[idx]));
    strncpy(funcs[idx].name, name, sizeof(funcs[idx].name) - 1);
    return idx;
}

static void register_builtin(const char *name, uint32_t code_idx) {
    int idx = find_or_add_func(name);
    funcs[idx].code_idx   = code_idx;
    funcs[idx].defined    = true;
    funcs[idx].is_builtin = true;
}

/* --- Emit Built-In Malix Runtime Library --- */
static void emit_runtime(void) {
    /* 0. _start: bl main; mov x8, #SYS_EXIT; svc #0 */
    int main_idx = find_or_add_func("main");
    emit_call_func(main_idx);
    emit_movz(8, SYS_EXIT, 0);
    emit(0xD4000001U); /* svc #0 */
    emit_b(0);

    /* 1. syscall(num, a0, a1, a2) */
    rt_syscall_idx = code_len;
    emit_mov_reg(8, 0);
    emit_mov_reg(0, 1);
    emit_mov_reg(1, 2);
    emit_mov_reg(2, 3);
    emit(0xD4000001U);
    emit(0xD65F03C0U);
    register_builtin("syscall", rt_syscall_idx);

    /* 2. exit(code) */
    rt_exit_idx = code_len;
    emit_movz(8, SYS_EXIT, 0);
    emit(0xD4000001U);
    emit_b(0);
    register_builtin("exit", rt_exit_idx);

    /* 3. write(fd, buf, len) */
    rt_write_idx = code_len;
    emit_movz(8, SYS_WRITE, 0);
    emit(0xD4000001U);
    emit(0xD65F03C0U);
    register_builtin("write", rt_write_idx);

    /* 4. read(fd, buf, len) */
    rt_read_idx = code_len;
    emit_movz(8, SYS_READ, 0);
    emit(0xD4000001U);
    emit(0xD65F03C0U);
    register_builtin("read", rt_read_idx);

    /* 5. open(path, flags) */
    rt_open_idx = code_len;
    emit_movz(8, SYS_OPEN, 0);
    emit(0xD4000001U);
    emit(0xD65F03C0U);
    register_builtin("open", rt_open_idx);

    /* 6. close(fd) */
    rt_close_idx = code_len;
    emit_movz(8, SYS_CLOSE, 0);
    emit(0xD4000001U);
    emit(0xD65F03C0U);
    register_builtin("close", rt_close_idx);

    /* 7. getpid() */
    rt_getpid_idx = code_len;
    emit_movz(8, SYS_GETPID, 0);
    emit(0xD4000001U);
    emit(0xD65F03C0U);
    register_builtin("getpid", rt_getpid_idx);

    /* 8. putchar(c) */
    rt_putchar_idx = code_len;
    emit(0xA9BF7BFDU); /* stp x29, x30, [sp, #-16]! */
    emit_push(0);      /* store c on stack */
    emit_movz(0, 1, 0); /* fd = 1 */
    emit_add_imm(1, 31, 0); /* buf = sp */
    emit_movz(2, 1, 0); /* len = 1 */
    emit_movz(8, SYS_WRITE, 0);
    emit(0xD4000001U);
    emit_pop(0);
    emit(0xA8C17BFDU); /* ldp x29, x30, [sp], #16 */
    emit(0xD65F03C0U);
    register_builtin("putchar", rt_putchar_idx);

    /* 9. strlen(s) -> x0 */
    rt_strlen_idx = code_len;
    emit_mov_reg(1, 0);   /* x1 = p */
    uint32_t sl_loop = code_len;
    emit_ldrb(2, 1);      /* w2 = *p */
    uint32_t sl_done = code_len;
    emit_cbz(2, 0);
    emit_add_imm(1, 1, 1);
    emit_b((int32_t)sl_loop - (int32_t)code_len);
    patch_cbz(sl_done, 2, code_len);
    emit_sub_reg(0, 1, 0);
    emit(0xD65F03C0U);
    register_builtin("strlen", rt_strlen_idx);

    /* 10. puts(s) */
    rt_puts_idx = code_len;
    emit(0xA9BF7BFDU);
    emit_push(19);
    emit_mov_reg(19, 0); /* save s */
    emit_bl((int32_t)rt_strlen_idx - (int32_t)code_len);
    emit_mov_reg(2, 0);  /* len */
    emit_mov_reg(1, 19); /* buf */
    emit_movz(0, 1, 0);  /* fd = 1 */
    emit_movz(8, SYS_WRITE, 0);
    emit(0xD4000001U);
    emit_movz(0, '\n', 0);
    emit_bl((int32_t)rt_putchar_idx - (int32_t)code_len);
    emit_pop(19);
    emit(0xA8C17BFDU);
    emit(0xD65F03C0U);
    register_builtin("puts", rt_puts_idx);

    /* 11. print_int(n): prints signed decimal integer (no trailing newline) */
    rt_print_int_idx = code_len;
    emit(0xA9BF7BFDU);
    emit_push(19);
    emit_push(20);
    emit_push(21);
    emit_sub_imm(31, 31, 48); /* char buf[48] on stack */
    emit_mov_reg(19, 0);      /* x19 = n */
    /* If n < 0: print '-', negate x19 */
    emit_cmp_imm(19, 0);
    uint32_t pi_nonneg = code_len;
    emit_b_cond(0xAU, 0); /* b.ge */
    emit_movz(0, '-', 0);
    emit_bl((int32_t)rt_putchar_idx - (int32_t)code_len);
    emit(0xCB0003E0U | (19U << 16) | 19U); /* neg x19, x19 */
    code_buf[pi_nonneg] = 0x54000000U | (((uint32_t)(code_len - pi_nonneg) & 0x7FFFFU) << 5) | 0xAU;

    emit_movz(20, 0, 0);  /* x20 = digit count */
    emit_movz(21, 10, 0); /* x21 = 10 */
    uint32_t pi_div = code_len;
    emit_sdiv(1, 19, 21);        /* x1 = q */
    emit_msub(2, 1, 21, 19);     /* x2 = rem = n - q*10 */
    emit_add_imm(2, 2, '0');
    emit_add_imm(3, 31, 0);      /* x3 = sp */
    emit_add_reg(3, 3, 20);      /* &buf[count] */
    emit_strb(2, 3);
    emit_add_imm(20, 20, 1);
    emit_mov_reg(19, 1);
    emit_cbnz(19, (int32_t)pi_div - (int32_t)code_len);

    uint32_t pi_out = code_len;
    emit_sub_imm(20, 20, 1);
    emit_add_imm(3, 31, 0);
    emit_add_reg(3, 3, 20);
    emit_ldrb(0, 3);
    emit_bl((int32_t)rt_putchar_idx - (int32_t)code_len);
    emit_cbnz(20, (int32_t)pi_out - (int32_t)code_len);

    emit_add_imm(31, 31, 48);
    emit_pop(21);
    emit_pop(20);
    emit_pop(19);
    emit(0xA8C17BFDU);
    emit(0xD65F03C0U);
    register_builtin("print_int", rt_print_int_idx);

    /* 12. print_hex(n): prints unsigned hex */
    rt_print_hex_idx = code_len;
    emit(0xA9BF7BFDU);
    emit_push(19);
    emit_push(20);
    emit_push(21);
    emit_sub_imm(31, 31, 32);
    emit_mov_reg(19, 0);
    emit_movz(20, 0, 0);
    emit_movz(21, 15, 0);
    uint32_t ph_loop = code_len;
    emit_and(2, 19, 21); /* digit = n & 15 */
    emit_cmp_imm(2, 10);
    uint32_t ph_alpha = code_len;
    emit_b_cond(0xAU, 0); /* b.ge */
    emit_add_imm(2, 2, '0');
    uint32_t ph_store = code_len;
    emit_b(0);
    code_buf[ph_alpha] = 0x54000000U | (((uint32_t)(code_len - ph_alpha) & 0x7FFFFU) << 5) | 0xAU;
    emit_add_imm(2, 2, 'a' - 10);
    patch_b(ph_store, code_len);
    emit_add_imm(3, 31, 0);
    emit_add_reg(3, 3, 20);
    emit_strb(2, 3);
    emit_add_imm(20, 20, 1);
    emit_movz(4, 4, 0);
    emit(0x9AC02400U | (4U << 16) | (19U << 5) | 19U); /* lsrv x19, x19, x4 */
    emit_cbnz(19, (int32_t)ph_loop - (int32_t)code_len);

    uint32_t ph_out = code_len;
    emit_sub_imm(20, 20, 1);
    emit_add_imm(3, 31, 0);
    emit_add_reg(3, 3, 20);
    emit_ldrb(0, 3);
    emit_bl((int32_t)rt_putchar_idx - (int32_t)code_len);
    emit_cbnz(20, (int32_t)ph_out - (int32_t)code_len);

    emit_add_imm(31, 31, 32);
    emit_pop(21);
    emit_pop(20);
    emit_pop(19);
    emit(0xA8C17BFDU);
    emit(0xD65F03C0U);
    register_builtin("print_hex", rt_print_hex_idx);

    /* 13. printf(fmt, a1..a7): supports %d, %ld, %s, %c, %x, %% */
    rt_printf_idx = code_len;
    emit(0xA9BF7BFDU);
    emit_push(19);
    emit_push(20);
    emit_push(21);
    /* Save x1..x7 into 64-byte arg array on stack (offsets 0..48) */
    emit_sub_imm(31, 31, 64);
    for (int r = 1; r <= 7; r++) {
        emit(0xF9000000U | ((uint32_t)(r - 1) << 10) | (31U << 5) | (uint32_t)r);
    }
    emit_mov_reg(19, 0);  /* x19 = fmt */
    emit_movz(20, 0, 0);  /* x20 = arg_idx * 8 */

    uint32_t pf_loop = code_len;
    emit_ldrb(0, 19);
    uint32_t pf_done = code_len;
    emit_cbz(0, 0);
    emit_cmp_imm(0, '%');
    uint32_t pf_is_pct = code_len;
    emit_b_cond(0x0U, 0); /* b.eq */
    /* Literal char */
    emit_bl((int32_t)rt_putchar_idx - (int32_t)code_len);
    emit_add_imm(19, 19, 1);
    emit_b((int32_t)pf_loop - (int32_t)code_len);

    /* '%' specifier */
    code_buf[pf_is_pct] = 0x54000000U | (((uint32_t)(code_len - pf_is_pct) & 0x7FFFFU) << 5) | 0x0U;
    emit_add_imm(19, 19, 1);
    emit_ldrb(21, 19);
    uint32_t pf_done2 = code_len;
    emit_cbz(21, 0);
    /* Skip optional 'l' in %ld / %lx */
    emit_cmp_imm(21, 'l');
    uint32_t pf_not_l = code_len;
    emit_b_cond(0x1U, 0); /* b.ne */
    emit_add_imm(19, 19, 1);
    emit_ldrb(21, 19);
    code_buf[pf_not_l] = 0x54000000U | (((uint32_t)(code_len - pf_not_l) & 0x7FFFFU) << 5) | 0x1U;

    /* %% */
    emit_cmp_imm(21, '%');
    uint32_t pf_not_pct = code_len;
    emit_b_cond(0x1U, 0);
    emit_movz(0, '%', 0);
    emit_bl((int32_t)rt_putchar_idx - (int32_t)code_len);
    emit_add_imm(19, 19, 1);
    emit_b((int32_t)pf_loop - (int32_t)code_len);
    code_buf[pf_not_pct] = 0x54000000U | (((uint32_t)(code_len - pf_not_pct) & 0x7FFFFU) << 5) | 0x1U;

    /* Load next vararg into x0: x0 = *(sp + x20); x20 += 8 */
    emit_add_imm(1, 31, 0);
    emit_add_reg(1, 1, 20);
    emit_ldr64(0, 1);
    emit_add_imm(20, 20, 8);

    /* %d */
    emit_cmp_imm(21, 'd');
    uint32_t pf_not_d = code_len;
    emit_b_cond(0x1U, 0);
    emit_bl((int32_t)rt_print_int_idx - (int32_t)code_len);
    emit_add_imm(19, 19, 1);
    emit_b((int32_t)pf_loop - (int32_t)code_len);
    code_buf[pf_not_d] = 0x54000000U | (((uint32_t)(code_len - pf_not_d) & 0x7FFFFU) << 5) | 0x1U;

    /* %x */
    emit_cmp_imm(21, 'x');
    uint32_t pf_not_x = code_len;
    emit_b_cond(0x1U, 0);
    emit_bl((int32_t)rt_print_hex_idx - (int32_t)code_len);
    emit_add_imm(19, 19, 1);
    emit_b((int32_t)pf_loop - (int32_t)code_len);
    code_buf[pf_not_x] = 0x54000000U | (((uint32_t)(code_len - pf_not_x) & 0x7FFFFU) << 5) | 0x1U;

    /* %c */
    emit_cmp_imm(21, 'c');
    uint32_t pf_not_c = code_len;
    emit_b_cond(0x1U, 0);
    emit_bl((int32_t)rt_putchar_idx - (int32_t)code_len);
    emit_add_imm(19, 19, 1);
    emit_b((int32_t)pf_loop - (int32_t)code_len);
    code_buf[pf_not_c] = 0x54000000U | (((uint32_t)(code_len - pf_not_c) & 0x7FFFFU) << 5) | 0x1U;

    /* %s */
    emit_cmp_imm(21, 's');
    uint32_t pf_not_s = code_len;
    emit_b_cond(0x1U, 0);
    emit_push(0);
    emit_bl((int32_t)rt_strlen_idx - (int32_t)code_len);
    emit_mov_reg(2, 0);
    emit_pop(1);
    emit_movz(0, 1, 0);
    emit_movz(8, SYS_WRITE, 0);
    emit(0xD4000001U);
    emit_add_imm(19, 19, 1);
    emit_b((int32_t)pf_loop - (int32_t)code_len);
    code_buf[pf_not_s] = 0x54000000U | (((uint32_t)(code_len - pf_not_s) & 0x7FFFFU) << 5) | 0x1U;

    emit_add_imm(19, 19, 1);
    emit_b((int32_t)pf_loop - (int32_t)code_len);

    patch_cbz(pf_done, 0, code_len);
    patch_cbz(pf_done2, 21, code_len);
    emit_add_imm(31, 31, 64);
    emit_pop(21);
    emit_pop(20);
    emit_pop(19);
    emit(0xA8C17BFDU);
    emit(0xD65F03C0U);
    register_builtin("printf", rt_printf_idx);
}

/* --- Tokenizer --- */
static bool is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_alnum(char c) {
    return is_alpha(c) || (c >= '0' && c <= '9');
}

static char unescape(const char **pp) {
    char c = *(*pp)++;
    switch (c) {
    case 'n':  return '\n';
    case 't':  return '\t';
    case 'r':  return '\r';
    case '0':  return '\0';
    case '\\': return '\\';
    case '\'': return '\'';
    case '"':  return '"';
    default:   return c;
    }
}

static void add_tok(enum tok_kind kind, int line) {
    if (ntokens >= MAX_TOKENS - 1) fatal(line, "too many tokens");
    memset(&tokens[ntokens], 0, sizeof(tokens[ntokens]));
    tokens[ntokens].kind = kind;
    tokens[ntokens].line = line;
    ntokens++;
}

static void tokenize(const char *src) {
    ntokens = 0;
    nmacros = 0;
    int line = 1;
    const char *p = src;

    while (*p) {
        if (*p == '\n') { line++; p++; continue; }
        if (*p == ' ' || *p == '\t' || *p == '\r') { p++; continue; }
        if (*p == '/' && p[1] == '/') {
            while (*p && *p != '\n') p++;
            continue;
        }
        if (*p == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(*p == '*' && p[1] == '/')) {
                if (*p == '\n') line++;
                p++;
            }
            if (*p) p += 2;
            continue;
        }
        /* Minimal preprocessor: #define NAME INT and ignore #include */
        if (*p == '#') {
            p++;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, "define", 6) == 0 && (p[6] == ' ' || p[6] == '\t')) {
                p += 6;
                while (*p == ' ' || *p == '\t') p++;
                char name[48];
                int i = 0;
                while (is_alnum(*p) && i < 47) name[i++] = *p++;
                name[i] = '\0';
                while (*p == ' ' || *p == '\t') p++;
                int64_t val = 0;
                int sign = 1;
                if (*p == '-') { sign = -1; p++; }
                if (*p == '0' && (p[1] == 'x' || p[1] == 'X')) {
                    p += 2;
                    while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                        int d = (*p <= '9') ? (*p - '0') : ((*p <= 'F') ? (*p - 'A' + 10) : (*p - 'a' + 10));
                        val = (val << 4) | d;
                        p++;
                    }
                } else {
                    while (*p >= '0' && *p <= '9') {
                        val = val * 10 + (*p - '0');
                        p++;
                    }
                }
                if (name[0] && nmacros < MAX_MACROS) {
                    strcpy(macros[nmacros].name, name);
                    macros[nmacros].val = sign * val;
                    nmacros++;
                }
            }
            while (*p && *p != '\n') p++;
            continue;
        }

        /* String literal */
        if (*p == '"') {
            p++;
            char buf[512];
            int len = 0;
            while (*p && *p != '"') {
                char c = (*p == '\\') ? (p++, unescape(&p)) : *p++;
                if (len < 511) buf[len++] = c;
            }
            if (*p == '"') p++;
            add_tok(TK_STR, line);
            tokens[ntokens - 1].str_off = pool_add(buf, (size_t)len);
            tokens[ntokens - 1].str_len = (uint32_t)len;
            continue;
        }

        /* Char literal */
        if (*p == '\'') {
            p++;
            char c = (*p == '\\') ? (p++, unescape(&p)) : *p++;
            if (*p == '\'') p++;
            add_tok(TK_NUM, line);
            tokens[ntokens - 1].num = (int64_t)(unsigned char)c;
            continue;
        }

        /* Number */
        if (*p >= '0' && *p <= '9') {
            int64_t v = 0;
            if (*p == '0' && (p[1] == 'x' || p[1] == 'X')) {
                p += 2;
                while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                    int d = (*p <= '9') ? (*p - '0') : ((*p <= 'F') ? (*p - 'A' + 10) : (*p - 'a' + 10));
                    v = (v << 4) | d;
                    p++;
                }
            } else {
                while (*p >= '0' && *p <= '9') {
                    v = v * 10 + (*p - '0');
                    p++;
                }
            }
            while (*p == 'u' || *p == 'U' || *p == 'l' || *p == 'L') p++;
            add_tok(TK_NUM, line);
            tokens[ntokens - 1].num = v;
            continue;
        }

        /* Identifier / keyword / macro */
        if (is_alpha(*p)) {
            const char *s = p;
            while (is_alnum(*p)) p++;
            size_t len = (size_t)(p - s);
            char id[48];
            if (len > 47) len = 47;
            memcpy(id, s, len);
            id[len] = '\0';

            if      (strcmp(id, "int") == 0)      add_tok(TK_INT, line);
            else if (strcmp(id, "long") == 0)     add_tok(TK_LONG, line);
            else if (strcmp(id, "char") == 0)     add_tok(TK_CHAR, line);
            else if (strcmp(id, "void") == 0)     add_tok(TK_VOID, line);
            else if (strcmp(id, "if") == 0)       add_tok(TK_IF, line);
            else if (strcmp(id, "else") == 0)     add_tok(TK_ELSE, line);
            else if (strcmp(id, "while") == 0)    add_tok(TK_WHILE, line);
            else if (strcmp(id, "for") == 0)      add_tok(TK_FOR, line);
            else if (strcmp(id, "return") == 0)   add_tok(TK_RETURN, line);
            else if (strcmp(id, "break") == 0)    add_tok(TK_BREAK, line);
            else if (strcmp(id, "continue") == 0) add_tok(TK_CONTINUE, line);
            else if (strcmp(id, "sizeof") == 0)   add_tok(TK_SIZEOF, line);
            else {
                bool is_mac = false;
                for (int i = 0; i < nmacros; i++) {
                    if (strcmp(macros[i].name, id) == 0) {
                        add_tok(TK_NUM, line);
                        tokens[ntokens - 1].num = macros[i].val;
                        is_mac = true;
                        break;
                    }
                }
                if (!is_mac) {
                    add_tok(TK_IDENT, line);
                    tokens[ntokens - 1].str_off = pool_add(id, len);
                    tokens[ntokens - 1].str_len = (uint32_t)len;
                }
            }
            continue;
        }

        /* Two-char operators */
        if (p[0] == '=' && p[1] == '=') { add_tok(TK_EQ, line); p += 2; continue; }
        if (p[0] == '!' && p[1] == '=') { add_tok(TK_NE, line); p += 2; continue; }
        if (p[0] == '<' && p[1] == '=') { add_tok(TK_LE, line); p += 2; continue; }
        if (p[0] == '>' && p[1] == '=') { add_tok(TK_GE, line); p += 2; continue; }
        if (p[0] == '&' && p[1] == '&') { add_tok(TK_ANDAND, line); p += 2; continue; }
        if (p[0] == '|' && p[1] == '|') { add_tok(TK_OROR, line); p += 2; continue; }
        if (p[0] == '<' && p[1] == '<') { add_tok(TK_SHL, line); p += 2; continue; }
        if (p[0] == '>' && p[1] == '>') { add_tok(TK_SHR, line); p += 2; continue; }
        if (p[0] == '+' && p[1] == '+') { add_tok(TK_INC, line); p += 2; continue; }
        if (p[0] == '-' && p[1] == '-') { add_tok(TK_DEC, line); p += 2; continue; }
        if (p[0] == '+' && p[1] == '=') { add_tok(TK_PLUSEQ, line); p += 2; continue; }
        if (p[0] == '-' && p[1] == '=') { add_tok(TK_MINUSEQ, line); p += 2; continue; }
        if (p[0] == '*' && p[1] == '=') { add_tok(TK_STAREQ, line); p += 2; continue; }
        if (p[0] == '/' && p[1] == '=') { add_tok(TK_SLASHEQ, line); p += 2; continue; }

        /* Single-char punctuation */
        char c = *p++;
        switch (c) {
        case '(': add_tok(TK_LPAREN, line); break;
        case ')': add_tok(TK_RPAREN, line); break;
        case '{': add_tok(TK_LBRACE, line); break;
        case '}': add_tok(TK_RBRACE, line); break;
        case '[': add_tok(TK_LBRACK, line); break;
        case ']': add_tok(TK_RBRACK, line); break;
        case ';': add_tok(TK_SEMI, line); break;
        case ',': add_tok(TK_COMMA, line); break;
        case '?': add_tok(TK_QUEST, line); break;
        case ':': add_tok(TK_COLON, line); break;
        case '+': add_tok(TK_PLUS, line); break;
        case '-': add_tok(TK_MINUS, line); break;
        case '*': add_tok(TK_STAR, line); break;
        case '/': add_tok(TK_SLASH, line); break;
        case '%': add_tok(TK_PERCENT, line); break;
        case '&': add_tok(TK_AMP, line); break;
        case '|': add_tok(TK_PIPE, line); break;
        case '^': add_tok(TK_CARET, line); break;
        case '~': add_tok(TK_TILDE, line); break;
        case '!': add_tok(TK_BANG, line); break;
        case '=': add_tok(TK_ASSIGN, line); break;
        case '<': add_tok(TK_LT, line); break;
        case '>': add_tok(TK_GT, line); break;
        default: fatal(line, "unexpected character");
        }
    }
    add_tok(TK_EOF, line);
}

/* --- Parser & Codegen --- */
static struct token *peek(void) { return &tokens[tpos]; }
static struct token *peek2(void) { return &tokens[tpos + 1 < ntokens ? tpos + 1 : tpos]; }
static const char *tok_str(struct token *t) { return str_pool + t->str_off; }

static bool match(enum tok_kind k) {
    if (peek()->kind == k) { tpos++; return true; }
    return false;
}

static void expect(enum tok_kind k, const char *msg) {
    if (!match(k)) fatal(peek()->line, msg);
}

static bool is_type_start(enum tok_kind k) {
    return k == TK_INT || k == TK_LONG || k == TK_CHAR || k == TK_VOID;
}

static size_t elem_size(struct ctype ty) {
    if (ty.ptr > 0) return 8;
    if (ty.base == 1) return 1;
    return 8;
}

static size_t type_sizeof(struct ctype ty) {
    size_t es = elem_size(ty);
    return ty.array_len > 0 ? es * (size_t)ty.array_len : es;
}

static struct ctype parse_type(void) {
    struct ctype ty = { .base = 2, .ptr = 0, .array_len = 0 };
    if (match(TK_VOID))      ty.base = 0;
    else if (match(TK_CHAR)) ty.base = 1;
    else if (match(TK_INT))  ty.base = 2;
    else if (match(TK_LONG)) ty.base = 2;
    else fatal(peek()->line, "expected type name");

    while (match(TK_STAR)) {
        ty.ptr++;
    }
    return ty;
}

static struct symbol *find_var(const char *name) {
    for (int i = nlocals - 1; i >= 0; i--) {
        if (strcmp(locals[i].name, name) == 0) return &locals[i];
    }
    for (int i = nglobals - 1; i >= 0; i--) {
        if (strcmp(globals[i].name, name) == 0) return &globals[i];
    }
    return NULL;
}

static struct symbol *add_local(const char *name, struct ctype ty) {
    if (nlocals >= MAX_LOCALS) fatal(peek()->line, "too many locals");
    size_t sz = type_sizeof(ty);
    sz = (sz + 7UL) & ~7UL;
    local_stack_sz += (int64_t)sz;
    struct symbol *s = &locals[nlocals++];
    strncpy(s->name, name, sizeof(s->name) - 1);
    s->name[sizeof(s->name) - 1] = '\0';
    s->ty = ty;
    s->offset = -local_stack_sz;
    s->is_global = false;
    return s;
}

static void emit_var_addr(struct symbol *s) {
    if (s->is_global) {
        emit_load_data_addr(0, (uint32_t)s->offset);
    } else {
        /* x0 = x29 + offset (offset is negative) */
        uint64_t mag = (uint64_t)(-s->offset);
        emit_load_imm64(1, mag);
        emit_sub_reg(0, 29, 1);
    }
}

static void emit_load_typed(struct ctype ty) {
    if (ty.array_len > 0) {
        return; /* Arrays decay to their address */
    }
    if (ty.ptr == 0 && ty.base == 1) {
        emit_ldrb(0, 0);
    } else {
        emit_ldr64(0, 0);
    }
}

static void emit_store_typed(struct ctype ty, int val_reg, int addr_reg) {
    if (ty.ptr == 0 && ty.base == 1) {
        emit_strb(val_reg, addr_reg);
    } else {
        emit_str64(val_reg, addr_reg);
    }
}

static struct ctype parse_expr(void);
static struct ctype parse_assign(void);

/* Parse lvalue address into x0, returning its type */
static struct ctype parse_lvalue_addr(void) {
    if (match(TK_STAR)) {
        struct ctype ty = parse_assign(); /* actually unary, handle simple *p */
        if (ty.ptr > 0) ty.ptr--;
        ty.array_len = 0;
        return ty;
    }
    if (peek()->kind != TK_IDENT) {
        fatal(peek()->line, "expected assignable lvalue");
    }
    const char *name = tok_str(peek());
    tpos++;
    struct symbol *s = find_var(name);
    if (!s) fatal(peek()->line, "undefined variable");
    emit_var_addr(s);
    struct ctype ty = s->ty;

    while (match(TK_LBRACK)) {
        if (ty.array_len == 0) {
            /* Pointer indexing: load pointer value first */
            emit_ldr64(0, 0);
        }
        emit_push(0); /* save base ptr */
        parse_expr(); /* index in x0 */
        expect(TK_RBRACK, "expected ']'");

        struct ctype elem = ty;
        if (elem.array_len > 0) {
            elem.array_len = 0;
        } else if (elem.ptr > 0) {
            elem.ptr--;
        }
        size_t es = elem_size(elem);
        if (es != 1) {
            emit_load_imm64(1, es);
            emit_mul(0, 0, 1);
        }
        emit_pop(1);
        emit_add_reg(0, 1, 0);
        ty = elem;
    }
    return ty;
}

static bool lookahead_is_assign(void) {
    int save = tpos;
    if (tokens[save].kind == TK_STAR) {
        save++;
    }
    if (tokens[save].kind != TK_IDENT) return false;
    save++;
    while (tokens[save].kind == TK_LBRACK) {
        int depth = 1;
        save++;
        while (save < ntokens && depth > 0) {
            if (tokens[save].kind == TK_LBRACK) depth++;
            else if (tokens[save].kind == TK_RBRACK) depth--;
            save++;
        }
    }
    enum tok_kind k = tokens[save].kind;
    return k == TK_ASSIGN || k == TK_PLUSEQ || k == TK_MINUSEQ || k == TK_STAREQ || k == TK_SLASHEQ;
}

static struct ctype parse_primary(void) {
    struct ctype int_ty = { .base = 2, .ptr = 0, .array_len = 0 };

    if (peek()->kind == TK_NUM) {
        int64_t v = peek()->num;
        tpos++;
        emit_load_imm64(0, (uint64_t)v);
        return int_ty;
    }
    if (peek()->kind == TK_STR) {
        const char *s = tok_str(peek());
        uint32_t len = peek()->str_len;
        tpos++;
        uint32_t doff = data_alloc(len + 1U, 1);
        memcpy(data_buf + doff, s, len + 1U);
        emit_load_data_addr(0, doff);
        struct ctype str_ty = { .base = 1, .ptr = 1, .array_len = 0 };
        return str_ty;
    }
    if (match(TK_LPAREN)) {
        struct ctype ty = parse_expr();
        expect(TK_RPAREN, "expected ')'");
        return ty;
    }
    if (peek()->kind == TK_IDENT) {
        const char *name = tok_str(peek());
        int line = peek()->line;
        tpos++;

        /* Function call */
        if (match(TK_LPAREN)) {
            int nargs = 0;
            if (!match(TK_RPAREN)) {
                do {
                    parse_assign();
                    emit_push(0);
                    nargs++;
                    if (nargs > 8) fatal(line, "too many function arguments (max 8)");
                } while (match(TK_COMMA));
                expect(TK_RPAREN, "expected ')'");
            }
            for (int i = nargs - 1; i >= 0; i--) {
                emit_pop(i);
            }
            int fidx = find_or_add_func(name);
            emit_call_func(fidx);
            return int_ty;
        }

        /* Variable reference */
        struct symbol *s = find_var(name);
        if (!s) fatal(line, "undefined identifier");
        emit_var_addr(s);
        struct ctype ty = s->ty;

        /* Array / pointer indexing */
        if (peek()->kind == TK_LBRACK) {
            while (match(TK_LBRACK)) {
                if (ty.array_len == 0) {
                    emit_ldr64(0, 0);
                }
                emit_push(0);
                parse_expr();
                expect(TK_RBRACK, "expected ']'");

                struct ctype elem = ty;
                if (elem.array_len > 0) elem.array_len = 0;
                else if (elem.ptr > 0)  elem.ptr--;

                size_t es = elem_size(elem);
                if (es != 1) {
                    emit_load_imm64(1, es);
                    emit_mul(0, 0, 1);
                }
                emit_pop(1);
                emit_add_reg(0, 1, 0);
                ty = elem;
            }
            if (peek()->kind == TK_INC || peek()->kind == TK_DEC) {
                bool is_inc = (peek()->kind == TK_INC);
                tpos++;
                emit_push(0);
                emit_load_typed(ty);
                emit_push(0); /* old value */
                emit_load_imm64(1, (ty.ptr > 0) ? elem_size((struct ctype){ty.base, ty.ptr - 1, 0}) : 1);
                if (is_inc) emit_add_reg(0, 0, 1);
                else        emit_sub_reg(0, 0, 1);
                emit_pop(2); /* old value */
                emit_pop(1); /* addr */
                emit_store_typed(ty, 0, 1);
                emit_mov_reg(0, 2);
                return ty;
            }
            emit_load_typed(ty);
            return ty;
        }

        /* Postfix ++ / -- */
        if (peek()->kind == TK_INC || peek()->kind == TK_DEC) {
            bool is_inc = (peek()->kind == TK_INC);
            tpos++;
            emit_push(0);
            emit_load_typed(ty);
            emit_push(0);
            emit_load_imm64(1, (ty.ptr > 0) ? elem_size((struct ctype){ty.base, ty.ptr - 1, 0}) : 1);
            if (is_inc) emit_add_reg(0, 0, 1);
            else        emit_sub_reg(0, 0, 1);
            emit_pop(2);
            emit_pop(1);
            emit_store_typed(ty, 0, 1);
            emit_mov_reg(0, 2);
            return ty;
        }

        emit_load_typed(ty);
        if (ty.array_len > 0) {
            ty.array_len = 0;
            ty.ptr++;
        }
        return ty;
    }

    fatal(peek()->line, "expected expression");
    return int_ty;
}

static struct ctype parse_unary(void) {
    struct ctype int_ty = { .base = 2, .ptr = 0, .array_len = 0 };
    if (match(TK_PLUS)) {
        return parse_unary();
    }
    if (match(TK_MINUS)) {
        parse_unary();
        emit(0xCB0003E0U); /* neg x0, x0 */
        return int_ty;
    }
    if (match(TK_TILDE)) {
        parse_unary();
        emit(0xAA2003E0U); /* mvn x0, x0 */
        return int_ty;
    }
    if (match(TK_BANG)) {
        parse_unary();
        emit_cmp_imm(0, 0);
        emit_cset(0, 0); /* EQ */
        return int_ty;
    }
    if (match(TK_AMP)) {
        struct ctype ty = parse_lvalue_addr();
        ty.array_len = 0;
        ty.ptr++;
        return ty;
    }
    if (match(TK_STAR)) {
        struct ctype ty = parse_unary();
        if (ty.ptr > 0) ty.ptr--;
        ty.array_len = 0;
        emit_load_typed(ty);
        return ty;
    }
    if (peek()->kind == TK_INC || peek()->kind == TK_DEC) {
        bool is_inc = (peek()->kind == TK_INC);
        tpos++;
        struct ctype ty = parse_lvalue_addr();
        emit_push(0);
        emit_load_typed(ty);
        emit_load_imm64(1, (ty.ptr > 0) ? elem_size((struct ctype){ty.base, ty.ptr - 1, 0}) : 1);
        if (is_inc) emit_add_reg(0, 0, 1);
        else        emit_sub_reg(0, 0, 1);
        emit_pop(1);
        emit_store_typed(ty, 0, 1);
        return ty;
    }
    if (match(TK_SIZEOF)) {
        expect(TK_LPAREN, "expected '(' after sizeof");
        size_t sz = 8;
        if (is_type_start(peek()->kind)) {
            struct ctype ty = parse_type();
            sz = type_sizeof(ty);
        } else if (peek()->kind == TK_IDENT) {
            struct symbol *s = find_var(tok_str(peek()));
            if (!s) fatal(peek()->line, "undefined symbol in sizeof");
            tpos++;
            sz = type_sizeof(s->ty);
        } else {
            fatal(peek()->line, "invalid sizeof operand");
        }
        expect(TK_RPAREN, "expected ')' after sizeof");
        emit_load_imm64(0, sz);
        return int_ty;
    }
    return parse_primary();
}

static struct ctype parse_mul(void) {
    struct ctype ty = parse_unary();
    while (peek()->kind == TK_STAR || peek()->kind == TK_SLASH || peek()->kind == TK_PERCENT) {
        enum tok_kind op = peek()->kind;
        tpos++;
        emit_push(0);
        parse_unary();
        emit_mov_reg(1, 0); /* rhs */
        emit_pop(0);        /* lhs */
        if (op == TK_STAR) {
            emit_mul(0, 0, 1);
        } else if (op == TK_SLASH) {
            emit_sdiv(0, 0, 1);
        } else {
            emit_sdiv(2, 0, 1);
            emit_msub(0, 2, 1, 0);
        }
    }
    return ty;
}

static struct ctype parse_add(void) {
    struct ctype ty = parse_mul();
    while (peek()->kind == TK_PLUS || peek()->kind == TK_MINUS) {
        enum tok_kind op = peek()->kind;
        tpos++;
        emit_push(0);
        struct ctype rty = parse_mul();
        emit_mov_reg(1, 0); /* rhs */
        emit_pop(0);        /* lhs */
        if (ty.ptr > 0 && rty.ptr == 0) {
            size_t es = elem_size((struct ctype){ty.base, ty.ptr - 1, 0});
            if (es != 1) {
                emit_load_imm64(2, es);
                emit_mul(1, 1, 2);
            }
        }
        if (op == TK_PLUS) emit_add_reg(0, 0, 1);
        else               emit_sub_reg(0, 0, 1);
    }
    return ty;
}

static struct ctype parse_shift(void) {
    struct ctype ty = parse_add();
    while (peek()->kind == TK_SHL || peek()->kind == TK_SHR) {
        enum tok_kind op = peek()->kind;
        tpos++;
        emit_push(0);
        parse_add();
        emit_mov_reg(1, 0);
        emit_pop(0);
        if (op == TK_SHL) emit_lslv(0, 0, 1);
        else              emit_asrv(0, 0, 1);
    }
    return ty;
}

static struct ctype parse_rel(void) {
    struct ctype ty = parse_shift();
    struct ctype int_ty = { .base = 2, .ptr = 0, .array_len = 0 };
    while (peek()->kind == TK_LT || peek()->kind == TK_LE ||
           peek()->kind == TK_GT || peek()->kind == TK_GE) {
        enum tok_kind op = peek()->kind;
        tpos++;
        emit_push(0);
        parse_shift();
        emit_mov_reg(1, 0);
        emit_pop(0);
        emit_cmp_reg(0, 1);
        uint32_t cond = (op == TK_LT) ? 0xBU : (op == TK_LE) ? 0xDU : (op == TK_GT) ? 0xCU : 0xAU;
        emit_cset(0, cond);
        ty = int_ty;
    }
    return ty;
}

static struct ctype parse_eq(void) {
    struct ctype ty = parse_rel();
    struct ctype int_ty = { .base = 2, .ptr = 0, .array_len = 0 };
    while (peek()->kind == TK_EQ || peek()->kind == TK_NE) {
        enum tok_kind op = peek()->kind;
        tpos++;
        emit_push(0);
        parse_rel();
        emit_mov_reg(1, 0);
        emit_pop(0);
        emit_cmp_reg(0, 1);
        emit_cset(0, op == TK_EQ ? 0U : 1U);
        ty = int_ty;
    }
    return ty;
}

static struct ctype parse_bitand(void) {
    struct ctype ty = parse_eq();
    while (match(TK_AMP)) {
        emit_push(0);
        parse_eq();
        emit_mov_reg(1, 0);
        emit_pop(0);
        emit_and(0, 0, 1);
    }
    return ty;
}

static struct ctype parse_bitxor(void) {
    struct ctype ty = parse_bitand();
    while (match(TK_CARET)) {
        emit_push(0);
        parse_bitand();
        emit_mov_reg(1, 0);
        emit_pop(0);
        emit_eor(0, 0, 1);
    }
    return ty;
}

static struct ctype parse_bitor(void) {
    struct ctype ty = parse_bitxor();
    while (match(TK_PIPE)) {
        emit_push(0);
        parse_bitxor();
        emit_mov_reg(1, 0);
        emit_pop(0);
        emit_orr(0, 0, 1);
    }
    return ty;
}

static struct ctype parse_logand(void) {
    struct ctype ty = parse_bitor();
    struct ctype int_ty = { .base = 2, .ptr = 0, .array_len = 0 };
    while (match(TK_ANDAND)) {
        uint32_t j_false = code_len;
        emit_cbz(0, 0);
        parse_bitor();
        emit_cmp_imm(0, 0);
        emit_cset(0, 1U); /* NE */
        uint32_t j_end = code_len;
        emit_b(0);
        patch_cbz(j_false, 0, code_len);
        emit_movz(0, 0, 0);
        patch_b(j_end, code_len);
        ty = int_ty;
    }
    return ty;
}

static struct ctype parse_logor(void) {
    struct ctype ty = parse_logand();
    struct ctype int_ty = { .base = 2, .ptr = 0, .array_len = 0 };
    while (match(TK_OROR)) {
        uint32_t j_true = code_len;
        emit_cbnz(0, 0);
        parse_logand();
        emit_cmp_imm(0, 0);
        emit_cset(0, 1U);
        uint32_t j_end = code_len;
        emit_b(0);
        patch_cbnz(j_true, 0, code_len);
        emit_movz(0, 1, 0);
        patch_b(j_end, code_len);
        ty = int_ty;
    }
    return ty;
}

static struct ctype parse_ternary(void) {
    struct ctype ty = parse_logor();
    if (match(TK_QUEST)) {
        uint32_t j_else = code_len;
        emit_cbz(0, 0);
        ty = parse_expr();
        expect(TK_COLON, "expected ':' in ternary");
        uint32_t j_end = code_len;
        emit_b(0);
        patch_cbz(j_else, 0, code_len);
        parse_ternary();
        patch_b(j_end, code_len);
    }
    return ty;
}

static struct ctype parse_assign(void) {
    if (lookahead_is_assign()) {
        struct ctype ty = parse_lvalue_addr();
        emit_push(0); /* save addr */
        enum tok_kind op = peek()->kind;
        tpos++;
        parse_assign(); /* rhs in x0 */
        if (op == TK_ASSIGN) {
            emit_pop(1); /* addr */
            emit_store_typed(ty, 0, 1);
        } else {
            emit_mov_reg(2, 0); /* rhs */
            emit_pop(1);        /* addr */
            emit_push(1);
            emit_mov_reg(0, 1);
            emit_load_typed(ty); /* old lhs in x0 */
            if (op == TK_PLUSEQ)       emit_add_reg(0, 0, 2);
            else if (op == TK_MINUSEQ) emit_sub_reg(0, 0, 2);
            else if (op == TK_STAREQ)  emit_mul(0, 0, 2);
            else if (op == TK_SLASHEQ) emit_sdiv(0, 0, 2);
            emit_pop(1);
            emit_store_typed(ty, 0, 1);
        }
        return ty;
    }
    return parse_ternary();
}

static struct ctype parse_expr(void) {
    return parse_assign();
}

static void parse_stmt(void);

static void parse_block(void) {
    expect(TK_LBRACE, "expected '{'");
    int saved_locals = nlocals;
    while (!match(TK_RBRACE)) {
        if (peek()->kind == TK_EOF) fatal(peek()->line, "unexpected EOF in block");
        parse_stmt();
    }
    nlocals = saved_locals;
}

static void parse_local_decl(void) {
    struct ctype base = parse_type();
    do {
        struct ctype ty = base;
        if (ty.ptr == 0) {
            while (match(TK_STAR)) ty.ptr++;
        }
        if (peek()->kind != TK_IDENT) fatal(peek()->line, "expected variable name");
        const char *name = tok_str(peek());
        tpos++;
        if (match(TK_LBRACK)) {
            if (peek()->kind != TK_NUM) fatal(peek()->line, "expected constant array size");
            ty.array_len = (int)peek()->num;
            tpos++;
            expect(TK_RBRACK, "expected ']'");
        }
        struct symbol *s = add_local(name, ty);
        if (match(TK_ASSIGN)) {
            emit_var_addr(s);
            emit_push(0);
            parse_assign();
            emit_pop(1);
            emit_store_typed(ty, 0, 1);
        }
    } while (match(TK_COMMA));
    expect(TK_SEMI, "expected ';' after declaration");
}

static void parse_stmt(void) {
    if (peek()->kind == TK_LBRACE) {
        parse_block();
        return;
    }
    if (is_type_start(peek()->kind)) {
        parse_local_decl();
        return;
    }
    if (match(TK_IF)) {
        expect(TK_LPAREN, "expected '(' after if");
        parse_expr();
        expect(TK_RPAREN, "expected ')' after if condition");
        uint32_t j_else = code_len;
        emit_cbz(0, 0);
        parse_stmt();
        if (match(TK_ELSE)) {
            uint32_t j_end = code_len;
            emit_b(0);
            patch_cbz(j_else, 0, code_len);
            parse_stmt();
            patch_b(j_end, code_len);
        } else {
            patch_cbz(j_else, 0, code_len);
        }
        return;
    }
    if (match(TK_WHILE)) {
        uint32_t top = code_len;
        loop_depth++;
        loop_cont_target[loop_depth] = top;

        expect(TK_LPAREN, "expected '(' after while");
        parse_expr();
        expect(TK_RPAREN, "expected ')' after while condition");
        uint32_t j_exit = code_len;
        emit_cbz(0, 0);

        parse_stmt();
        emit_b((int32_t)top - (int32_t)code_len);

        uint32_t end_lbl = code_len;
        patch_cbz(j_exit, 0, end_lbl);
        for (int i = 0; i < nloop_brk; i++) {
            if (loop_brk_depth[i] == loop_depth) {
                patch_b(loop_brk[i], end_lbl);
                loop_brk_depth[i] = -1;
            }
        }
        loop_depth--;
        return;
    }
    if (match(TK_FOR)) {
        int saved_locals = nlocals;
        expect(TK_LPAREN, "expected '(' after for");
        if (is_type_start(peek()->kind)) {
            parse_local_decl();
        } else if (!match(TK_SEMI)) {
            parse_expr();
            expect(TK_SEMI, "expected ';'");
        }

        uint32_t cond_lbl = code_len;
        uint32_t j_exit = 0;
        bool has_cond = false;
        if (!match(TK_SEMI)) {
            parse_expr();
            expect(TK_SEMI, "expected ';'");
            j_exit = code_len;
            emit_cbz(0, 0);
            has_cond = true;
        }
        uint32_t j_body = code_len;
        emit_b(0);

        uint32_t step_lbl = code_len;
        if (!match(TK_RPAREN)) {
            parse_expr();
            expect(TK_RPAREN, "expected ')' after for step");
        }
        emit_b((int32_t)cond_lbl - (int32_t)code_len);

        patch_b(j_body, code_len);
        loop_depth++;
        loop_cont_target[loop_depth] = step_lbl;

        parse_stmt();
        emit_b((int32_t)step_lbl - (int32_t)code_len);

        uint32_t end_lbl = code_len;
        if (has_cond) patch_cbz(j_exit, 0, end_lbl);
        for (int i = 0; i < nloop_brk; i++) {
            if (loop_brk_depth[i] == loop_depth) {
                patch_b(loop_brk[i], end_lbl);
                loop_brk_depth[i] = -1;
            }
        }
        loop_depth--;
        nlocals = saved_locals;
        return;
    }
    if (match(TK_BREAK)) {
        if (loop_depth == 0) fatal(peek()->line, "break outside loop");
        expect(TK_SEMI, "expected ';'");
        if (nloop_brk < MAX_LOOP_BRK) {
            loop_brk[nloop_brk] = code_len;
            loop_brk_depth[nloop_brk] = loop_depth;
            nloop_brk++;
        }
        emit_b(0);
        return;
    }
    if (match(TK_CONTINUE)) {
        if (loop_depth == 0) fatal(peek()->line, "continue outside loop");
        expect(TK_SEMI, "expected ';'");
        emit_b((int32_t)loop_cont_target[loop_depth] - (int32_t)code_len);
        return;
    }
    if (match(TK_RETURN)) {
        if (!match(TK_SEMI)) {
            parse_expr();
            expect(TK_SEMI, "expected ';' after return");
        }
        if (ncur_epilogue < 64) {
            cur_func_epilogue_patches[ncur_epilogue++] = (int)code_len;
        }
        emit_b(0);
        return;
    }
    if (match(TK_SEMI)) {
        return;
    }
    parse_expr();
    expect(TK_SEMI, "expected ';' after expression");
}

static void parse_toplevel(void) {
    while (peek()->kind != TK_EOF) {
        struct ctype ty = parse_type();
        if (peek()->kind != TK_IDENT) fatal(peek()->line, "expected top-level identifier");
        char name[48];
        strncpy(name, tok_str(peek()), sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
        int line = peek()->line;
        tpos++;

        if (match(TK_LPAREN)) {
            /* Function prototype or definition */
            int fidx = find_or_add_func(name);
            nlocals = 0;
            local_stack_sz = 0;
            ncur_epilogue = 0;
            nloop_brk = 0;
            loop_depth = 0;

            struct symbol *params[8];
            int nparams = 0;
            if (!match(TK_RPAREN)) {
                if (peek()->kind == TK_VOID && peek2()->kind == TK_RPAREN) {
                    tpos += 2;
                } else {
                    do {
                        struct ctype pty = parse_type();
                        char pname[48];
                        if (peek()->kind == TK_IDENT) {
                            strncpy(pname, tok_str(peek()), sizeof(pname) - 1);
                            pname[sizeof(pname) - 1] = '\0';
                            tpos++;
                        } else {
                            strcpy(pname, "_arg");
                        }
                        if (nparams >= 8) fatal(line, "max 8 parameters");
                        params[nparams++] = add_local(pname, pty);
                    } while (match(TK_COMMA));
                    expect(TK_RPAREN, "expected ')' after params");
                }
            }

            if (match(TK_SEMI)) {
                /* Prototype only */
                continue;
            }

            funcs[fidx].code_idx = code_len;
            funcs[fidx].defined  = true;
            funcs[fidx].nparams  = nparams;

            /* Prologue: stp x29, x30, [sp, #-16]!; mov x29, sp; sub sp, sp, #frame */
            emit(0xA9BF7BFDU);
            emit_add_imm(29, 31, 0);
            uint32_t frame_sub_idx = code_len;
            emit_sub_imm(31, 31, 0); /* patched after body */
            emit(0xD503201FU);       /* reserve 2nd slot for >4095 frames if needed */

            /* Spill register args x0..x7 into parameter slots */
            for (int i = 0; i < nparams; i++) {
                uint64_t mag = (uint64_t)(-params[i]->offset);
                emit_load_imm64(9, mag);
                emit_sub_reg(9, 29, 9);
                emit_store_typed(params[i]->ty, i, 9);
            }

            parse_block();

            /* Patch stack frame allocation (16-byte aligned) */
            uint64_t frame = ((uint64_t)local_stack_sz + 15UL) & ~15UL;
            if (frame < 4096UL) {
                code_buf[frame_sub_idx] = 0xD1000000U | ((uint32_t)(frame & 0xFFFU) << 10) | (31U << 5) | 31U;
            } else {
                /* Move large frame size into x9 (MOVZ) and SUB SP, SP, x9 */
                code_buf[frame_sub_idx]     = 0xD2800000U | (((uint32_t)frame & 0xFFFFU) << 5) | 9U;
                code_buf[frame_sub_idx + 1] = 0xCB2963FFU; /* sub sp, sp, x9, uxtx */
            }

            /* Epilogue */
            uint32_t epilogue = code_len;
            for (int i = 0; i < ncur_epilogue; i++) {
                patch_b((uint32_t)cur_func_epilogue_patches[i], epilogue);
            }
            emit_add_imm(31, 29, 0); /* mov sp, x29 */
            emit(0xA8C17BFDU);       /* ldp x29, x30, [sp], #16 */
            emit(0xD65F03C0U);       /* ret */
            continue;
        }

        /* Global variable or array */
        if (match(TK_LBRACK)) {
            if (peek()->kind != TK_NUM) fatal(line, "expected constant array size");
            ty.array_len = (int)peek()->num;
            tpos++;
            expect(TK_RBRACK, "expected ']'");
        }
        if (nglobals >= MAX_GLOBALS) fatal(line, "too many globals");
        size_t sz = type_sizeof(ty);
        uint32_t doff = data_alloc(sz, 8);
        struct symbol *g = &globals[nglobals++];
        strcpy(g->name, name);
        g->ty = ty;
        g->offset = (int64_t)doff;
        g->is_global = true;

        if (match(TK_ASSIGN)) {
            int64_t sign = 1;
            if (match(TK_MINUS)) sign = -1;
            if (peek()->kind != TK_NUM) fatal(line, "global initializer must be integer constant");
            int64_t val = sign * peek()->num;
            tpos++;
            if (ty.ptr == 0 && ty.base == 1) {
                data_buf[doff] = (uint8_t)val;
            } else {
                memcpy(data_buf + doff, &val, 8);
            }
        }
        expect(TK_SEMI, "expected ';' after global declaration");
    }
}

static int write_elf(const char *out_path) {
    uint32_t code_bytes = code_len * 4U;
    uint32_t data_off   = (uint32_t)((ELF_HDR_SIZE + code_bytes + 15U) & ~15U);
    uint64_t data_va    = ELF_BASE_VA + data_off;
    uint32_t total_sz   = data_off + data_len;

    /* Apply patches */
    for (int i = 0; i < npatches; i++) {
        if (patches[i].kind == 0) {
            int fidx = (int)patches[i].target;
            if (!funcs[fidx].defined) {
                dprintf(STDERR_FILENO, "mcc: undefined function '%s'\n", funcs[fidx].name);
                return -1;
            }
            int32_t rel = (int32_t)funcs[fidx].code_idx - (int32_t)patches[i].inst_idx;
            code_buf[patches[i].inst_idx] = 0x94000000U | ((uint32_t)rel & 0x03FFFFFFU);
        } else {
            uint64_t va = data_va + patches[i].target;
            uint32_t idx = patches[i].inst_idx;
            int rd = (int)(code_buf[idx] & 0x1FU);
            code_buf[idx]     = 0xD2800000U | (((uint32_t)(va & 0xFFFFU)) << 5) | (uint32_t)rd;
            code_buf[idx + 1] = 0xF2A00000U | (((uint32_t)((va >> 16) & 0xFFFFU)) << 5) | (uint32_t)rd;
        }
    }

    uint8_t hdr[ELF_HDR_SIZE];
    memset(hdr, 0, sizeof(hdr));
    struct elf64_ehdr *eh = (struct elf64_ehdr *)hdr;
    eh->e_ident[0] = 0x7FU;
    eh->e_ident[1] = 'E';
    eh->e_ident[2] = 'L';
    eh->e_ident[3] = 'F';
    eh->e_ident[4] = 2; /* ELFCLASS64 */
    eh->e_ident[5] = 1; /* ELFDATA2LSB */
    eh->e_ident[6] = 1; /* EV_CURRENT */
    eh->e_type      = 2;   /* ET_EXEC */
    eh->e_machine   = 183; /* EM_AARCH64 */
    eh->e_version   = 1;
    eh->e_entry     = ELF_BASE_VA + ELF_HDR_SIZE;
    eh->e_phoff     = sizeof(struct elf64_ehdr);
    eh->e_ehsize    = sizeof(struct elf64_ehdr);
    eh->e_phentsize = sizeof(struct elf64_phdr);
    eh->e_phnum     = 1;

    struct elf64_phdr *ph = (struct elf64_phdr *)(hdr + sizeof(struct elf64_ehdr));
    ph->p_type   = 1; /* PT_LOAD */
    ph->p_flags  = 7; /* PF_R | PF_W | PF_X */
    ph->p_offset = 0;
    ph->p_vaddr  = ELF_BASE_VA;
    ph->p_paddr  = ELF_BASE_VA;
    ph->p_filesz = total_sz;
    ph->p_memsz  = total_sz;
    ph->p_align  = 4096;

    int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "mcc: cannot create '%s'\n", out_path);
        return -1;
    }

    if (write(fd, hdr, ELF_HDR_SIZE) != (ssize_t)ELF_HDR_SIZE ||
        write(fd, code_buf, code_bytes) != (ssize_t)code_bytes) {
        close(fd);
        return -1;
    }
    uint32_t pad = data_off - (ELF_HDR_SIZE + code_bytes);
    if (pad > 0) {
        uint8_t zeros[16];
        memset(zeros, 0, sizeof(zeros));
        write(fd, zeros, pad);
    }
    if (data_len > 0 && write(fd, data_buf, data_len) != (ssize_t)data_len) {
        close(fd);
        return -1;
    }
    close(fd);
    return 0;
}

int main(int argc, char **argv) {
    const char *in_path  = NULL;
    const char *out_path = "a.out";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (argv[i][0] != '-') {
            in_path = argv[i];
        }
    }
    if (!in_path) {
        dprintf(STDERR_FILENO, "usage: mcc <input.c> [-o <output>]\n");
        return 1;
    }

    int fd = open(in_path, O_RDONLY);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "mcc: cannot open '%s'\n", in_path);
        return 1;
    }
    ssize_t total = 0;
    ssize_t n;
    while (total < MAX_SRC - 1 && (n = read(fd, src_buf + total, (size_t)(MAX_SRC - 1 - total))) > 0) {
        total += n;
    }
    close(fd);
    src_buf[total] = '\0';

    tokenize(src_buf);
    emit_runtime();
    tpos = 0;
    parse_toplevel();

    if (write_elf(out_path) != 0) {
        return 1;
    }
    printf("[mcc] compiled %s -> %s (%u insts, %u data bytes)\n",
           in_path, out_path, code_len, data_len);
    return 0;
}
