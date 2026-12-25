/*
 * mcc - the Malix self-hosting C compiler for AArch64
 *
 * A single-file, freestanding C compiler producing standard ELF64
 * relocatable objects and static ELF64 executables for the Malix
 * userland ABI (AAPCS64, LP64, -mgeneral-regs-only, image base
 * 0x00400000, entry _start in .text.start).
 *
 * Pipeline: preprocess -> lex -> parse (typed AST) -> codegen (AArch64
 * machine words + fixups) -> ELF relocatable object writer -> integrated
 * linker (objects + gcc-built runtime -> static executable).
 *
 * The compiler compiles itself: it is written in the subset of C that it
 * implements (no float, bit-fields, VLAs or anonymous members; and its own
 * source keeps away from variadic definitions, so the compiler shipped
 * before it can still build it).
 *
 * Usage:
 *   mcc [-c] [-o out] [-Idir] [-Dname[=val]] <input.c | input.o>...
 *
 * CLI kept compatible with the previous mcc: "mcc <input.c> -o <prog>".
 */

#include "ulibc.h"

/* ================= ELF constants ================= */

#define ELFCLASS64      2
#define ELFDATA2LSB     1
#define EV_CURRENT      1
/* What an executable of Malix's has in the byte of its header for the OS's
 * ABI: by it the kernel knows a program speaks Malix and not Linux */
#define ELFOSABI_MALIX  255
#define ET_REL          1
#define ET_EXEC         2
#define EM_AARCH64      183

#define SHT_NULL        0
#define SHT_PROGBITS    1
#define SHT_SYMTAB      2
#define SHT_STRTAB      3
#define SHT_RELA        4
#define SHT_NOBITS      8
#define SHT_REL         9

#define SHF_WRITE       1
#define SHF_ALLOC       2
#define SHF_EXECINSTR   4

#define STB_LOCAL       0
#define STB_GLOBAL      1
#define STB_WEAK        2

#define STT_NOTYPE      0
#define STT_OBJECT      1
#define STT_FUNC        2
#define STT_SECTION     3
#define STT_FILE        4
#define STT_COMMON      5
#define STT_TLS         6
#define STT_GNU_IFUNC   10

#define SHN_UNDEF       0
#define SHN_ABS         0xFFF1
#define SHN_COMMON      0xFFF2
#define SHN_LORESERVE   0xFF00

#define PT_LOAD         1
#define PF_X            1
#define PF_W            2
#define PF_R            4

/* Relocation types (AArch64) */
#define R_AARCH64_NONE              0
#define R_AARCH64_PREL64            260
#define R_AARCH64_PREL16            262
#define R_AARCH64_ABS64             257
#define R_AARCH64_ABS32             258
#define R_AARCH64_ABS16             259
#define R_AARCH64_PREL32            261
#define R_AARCH64_LD_PREL_LO19      273
#define R_AARCH64_ADR_PREL_LO21     274
#define R_AARCH64_ADR_PREL_PG_HI21   275
#define R_AARCH64_ADD_ABS_LO12_NC   277
#define R_AARCH64_LDST8_ABS_LO12_NC 278
#define R_AARCH64_TSTBR14           279
#define R_AARCH64_CONDBR19          280
#define R_AARCH64_JUMP26            282
#define R_AARCH64_CALL26            283
#define R_AARCH64_LDST16_ABS_LO12_NC 284
#define R_AARCH64_LDST32_ABS_LO12_NC 285
#define R_AARCH64_LDST64_ABS_LO12_NC 286
#define R_AARCH64_LDST128_ABS_LO12_NC 299
#define R_AARCH64_GLOB_DAT          1025

#define IMAGE_BASE      0x00400000UL

/* ================= small utilities ================= */

__attribute__((noreturn)) static void error(char *file, int line, char *msg) {
    dprintf(STDERR_FILENO, "mcc: %s:%d: %s\n", file, line, msg);
    exit(1);
}

__attribute__((noreturn)) static void error_nof(char *msg) {
    dprintf(STDERR_FILENO, "mcc: %s\n", msg);
    exit(1);
}

/* rotating int->string buffers (deterministic; no heap churn in errors) */
static char numbuf_pool[4][32];
static int  numbuf_idx;

static char *i2s(long v) {
    char *buf = numbuf_pool[numbuf_idx & 3];
    numbuf_idx++;
    unsigned long uv;
    int neg = 0;
    if (v < 0) {
        neg = 1;
        uv = (unsigned long)(-(v + 1)) + 1UL;
    } else {
        uv = (unsigned long)v;
    }
    char tmp[24];
    int n = 0;
    if (uv == 0) {
        tmp[n++] = '0';
    }
    while (uv > 0) {
        tmp[n++] = (char)('0' + (int)(uv % 10UL));
        uv /= 10UL;
    }
    int pos = 0;
    if (neg) {
        buf[pos++] = '-';
    }
    while (n > 0) {
        buf[pos++] = tmp[--n];
    }
    buf[pos] = '\0';
    return buf;
}

/* a 64-bit value as 16 hex digits, lower case: addresses in messages and in
 * the kernel's symbol map */
static char *x2s(uint64_t v) {
    static char pool[4][17];
    static int idx;
    char *buf = pool[idx & 3];
    idx++;
    for (int i = 15; i >= 0; i--) {
        buf[i] = (char)("0123456789abcdef"[v & 0xF]);
        v >>= 4;
    }
    buf[16] = '\0';
    return buf;
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) {
        error_nof("mcc: out of memory");
    }
    return p;
}

static void *xcalloc(size_t n, size_t m) {
    void *p = calloc(n ? n : 1, m ? m : 1);
    if (!p) {
        error_nof("mcc: out of memory");
    }
    return p;
}

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        error_nof("mcc: out of memory");
    }
    return q;
}

static char *xstrdup(char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)xmalloc(n);
    memcpy(p, s, n);
    return p;
}

static char *xstrndup(char *s, size_t n) {
    char *p = (char *)xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static bool str_starts(char *s, char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

char *strcat(char *dst, const char *src); /* not declared by ulibc.h */

static char *strcat2(const char *a, const char *b) {
    size_t na = strlen(a);
    size_t nb = strlen(b);
    char *p = (char *)xmalloc(na + nb + 1);
    memcpy(p, a, na);
    memcpy(p + na, b, nb);
    p[na + nb] = '\0';
    return p;
}

/* ================= byte buffers (output streams) ================= */

struct ByteBuf {
    uint8_t *data;
    size_t   len;
    size_t   cap;
};

static void bb_init(struct ByteBuf *bb) {
    bb->data = NULL;
    bb->len = 0;
    bb->cap = 0;
}

static void bb_reserve(struct ByteBuf *bb, size_t extra) {
    if (bb->len + extra <= bb->cap) {
        return;
    }
    size_t ncap = bb->cap ? bb->cap : 64;
    while (ncap < bb->len + extra) {
        ncap *= 2;
    }
    bb->data = (uint8_t *)xrealloc(bb->data, ncap);
    bb->cap = ncap;
}

static void bb_put8(struct ByteBuf *bb, uint8_t b) {
    bb_reserve(bb, 1);
    bb->data[bb->len++] = b;
}

static void bb_put(struct ByteBuf *bb, const void *src, size_t n) {
    bb_reserve(bb, n);
    memcpy(bb->data + bb->len, src, n);
    bb->len += n;
}

static void bb_put16(struct ByteBuf *bb, uint16_t v) {
    bb_put8(bb, (uint8_t)(v & 0xFF));
    bb_put8(bb, (uint8_t)((v >> 8) & 0xFF));
}

static void bb_put32(struct ByteBuf *bb, uint32_t v) {
    bb_put16(bb, (uint16_t)(v & 0xFFFF));
    bb_put16(bb, (uint16_t)((v >> 16) & 0xFFFF));
}

static void bb_put64(struct ByteBuf *bb, uint64_t v) {
    bb_put32(bb, (uint32_t)(v & 0xFFFFFFFFUL));
    bb_put32(bb, (uint32_t)((v >> 32) & 0xFFFFFFFFUL));
}

static uint64_t bb_read_le(const uint8_t *p, int n) {
    uint64_t v = 0;
    int i;
    for (i = n - 1; i >= 0; i--) {
        v = (v << 8) | (uint64_t)p[i];
    }
    return v;
}

static void bb_write_le(uint8_t *p, int n, uint64_t v) {
    int i;
    for (i = 0; i < n; i++) {
        p[i] = (uint8_t)(v & 0xFF);
        v >>= 8;
    }
}

/* ================= file reading ================= */

static size_t last_read_len;

static char *read_file(char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    size_t cap = 8192;
    size_t len = 0;
    char *buf = (char *)xmalloc(cap);
    for (;;) {
        if (len + 4096 > cap) {
            cap *= 2;
            buf = (char *)xrealloc(buf, cap);
        }
        ssize_t n = read(fd, buf + len, cap - len - 1);
        if (n < 0) {
            close(fd);
            free(buf);
            return NULL;
        }
        if (n == 0) {
            break;
        }
        len += (size_t)n;
    }
    close(fd);
    buf[len] = '\0';
    last_read_len = len;
    return buf;
}

/* An output is made in the mode it is written in, and put back in it when
 * the file was there already: open gives a mode to a new file alone, and
 * one made before would keep the bits it had, through every rewrite */
static int open_output(const char *path, uint32_t mode) {
    int fd = open_mode(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd >= 0 && chmod(path, mode) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* dirname: returns a malloc'd copy */
static char *path_dir(char *path) {
    char *last = NULL;
    char *p;
    for (p = path; *p; p++) {
        if (*p == '/') {
            last = p;
        }
    }
    if (!last) {
        return xstrdup(".");
    }
    if (last == path) {
        return xstrdup("/");
    }
    return xstrndup(path, (size_t)(last - path));
}

/* ================= tokenizer ================= */

#define TK_IDENT   0
#define TK_PUNCT   1
#define TK_NUM     2
#define TK_STR     3
#define TK_EOF     4

struct Token;
struct Hideset;
typedef struct Token Token;
typedef struct Hideset Hideset;

struct Token {
    int    kind;
    int64_t val;      /* TK_NUM */
    bool   suf_u;     /* integer literal had u/U suffix */
    bool   suf_l;     /* integer literal had l/L suffix */
    char  *str;       /* TK_STR data / identifier text (NUL-terminated) */
    int    cnt;       /* TK_STR byte count */
    char  *loc;       /* raw spelling */
    int    slen;      /* raw spelling length */
    bool   at_bol;
    bool   has_space;
    char  *file;
    int    line;
    struct Hideset *hs;
    struct Token *next;
};

struct Hideset {
    char *name;
    struct Hideset *next;
};

static struct Hideset *hideset_union(struct Hideset *a, struct Hideset *b) {
    struct Hideset head;
    struct Hideset *tail = &head;
    head.next = NULL;
    while (a) {
        struct Hideset *n = (struct Hideset *)xmalloc(sizeof(struct Hideset));
        n->name = a->name;
        n->next = NULL;
        tail->next = n;
        tail = n;
        a = a->next;
    }
    while (b) {
        bool found = false;
        struct Hideset *h;
        for (h = head.next; h; h = h->next) {
            if (strcmp(h->name, b->name) == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            struct Hideset *n = (struct Hideset *)xmalloc(sizeof(struct Hideset));
            n->name = b->name;
            n->next = NULL;
            tail->next = n;
            tail = n;
        }
        b = b->next;
    }
    return head.next;
}

static struct Hideset *hideset_contains(struct Hideset *hs, char *name) {
    struct Hideset *h;
    for (h = hs; h; h = h->next) {
        if (strcmp(h->name, name) == 0) {
            return h;
        }
    }
    return NULL;
}

static struct Hideset *hideset_prepend(struct Hideset *hs, char *name) {
    struct Hideset *n = (struct Hideset *)xmalloc(sizeof(struct Hideset));
    n->name = name;
    n->next = hs;
    return n;
}

static Token *new_token(int kind, char *start, char *end) {
    Token *t = (Token *)xcalloc(1, sizeof(Token));
    t->kind = kind;
    t->loc = start;
    t->slen = (int)(end - start);
    return t;
}

static bool equal_tok(Token *tok, char *s) {
    /* matches keywords (TK_IDENT) and punctuators (TK_PUNCT) alike */
    return (tok->kind == TK_PUNCT || tok->kind == TK_IDENT) &&
           strlen(s) == (size_t)tok->slen &&
           strncmp(tok->loc, s, (size_t)tok->slen) == 0;
}

static bool equal_ident(Token *tok, char *s) {
    return tok->kind == TK_IDENT && strcmp(tok->str, s) == 0;
}

static bool is_ident0(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$';
}

static bool is_ident1(char c) {
    return is_ident0(c) || (c >= '0' && c <= '9');
}

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

static int from_hex(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* punctuators, longest first */
static const char *const puncts[] = {
    "<<=", ">>=", "...",
    "->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "##",
    "+", "-", "*", "/", "%", "&", "|", "^", "~", "!", "<", ">", "=",
    "?", ":", ";", ",", ".", "(", ")", "[", "]", "{", "}", "#",
    NULL
};

static int read_escape(char **pp, char *file, int line) {
    char *p = *pp;
    switch (*p) {
    case 'a': (*pp)++; return 7;
    case 'b': (*pp)++; return 8;
    case 't': (*pp)++; return 9;
    case 'n': (*pp)++; return 10;
    case 'v': (*pp)++; return 11;
    case 'f': (*pp)++; return 12;
    case 'r': (*pp)++; return 13;
    case 'e': (*pp)++; return 27;
    case '0':
        (*pp)++;
        return 0;
    case 'x': {
        (*pp)++;
        int v = 0;
        if (from_hex(**pp) < 0) {
            error(file, line, "invalid hex escape");
        }
        while (from_hex(**pp) >= 0) {
            v = v * 16 + from_hex(**pp);
            (*pp)++;
        }
        return v & 0xFF;
    }
    default: {
        if (*p >= '0' && *p <= '7') {
            int v = 0;
            int ndig = 0;
            while (*p >= '0' && *p <= '7' && ndig < 3) {
                v = v * 8 + (*p - '0');
                p++;
                ndig++;
            }
            *pp = p;
            return v & 0xFF;
        }
        /* anything else: the character itself */
        int v = (unsigned char)*p;
        (*pp)++;
        return v;
    }
    }
}

/* Convert \-escapes in a string literal body [start,end). Returns malloc'd
 * byte array with explicit count. */
static uint8_t *string_body(char *start, char *end, int *out_cnt,
                            char *file, int line) {
    uint8_t *buf = (uint8_t *)xmalloc((size_t)(end - start) + 1);
    int n = 0;
    char *p = start;
    while (p < end) {
        if (*p == '\\' && p + 1 < end && p[1] == '\n') {
            p += 2; /* a spliced line continues the literal */
            continue;
        }
        if (*p == '\\') {
            p++;
            buf[n++] = (uint8_t)read_escape(&p, file, line);
        } else {
            buf[n++] = (uint8_t)*p;
            p++;
        }
    }
    buf[n] = 0;
    *out_cnt = n;
    return buf;
}

/* while a .S file or an __asm__ string is read: "@" (of a section's type)
 * and "\" (of a macro's parameters) are characters of the assembly */
static bool lex_asm;

static Token *tokenize_file(char *path, char *src) {
    Token head;
    Token *cur = &head;
    head.next = NULL;
    char *p = src;
    int line = 1;
    bool at_bol = true;
    bool has_space = false;

    while (*p) {
        if (*p == '\n') {
            p++;
            line++;
            at_bol = true;
            has_space = false;
            continue;
        }
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\f' || *p == '\v') {
            p++;
            has_space = true;
            continue;
        }
        /* line continuation */
        if (*p == '\\' && p[1] == '\n') {
            p += 2;
            line++;
            continue;
        }
        /* comments */
        if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n') {
                p++;
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            char *q = p + 2;
            for (;;) {
                if (q[0] == '\0') {
                    error(path, line, "unterminated block comment");
                }
                if (q[0] == '*' && q[1] == '/') {
                    break;
                }
                if (q[0] == '\n') {
                    line++;
                }
                q++;
            }
            p = q + 2;
            has_space = true;
            continue;
        }

        Token *t = NULL;

        /* numeric literal */
        if (is_digit(*p) || (*p == '.' && is_digit(p[1]))) {
            char *start = p;
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
                p += 2;
                if (from_hex(*p) < 0) {
                    error(path, line, "bad hex literal");
                }
                while (from_hex(*p) >= 0) {
                    p++;
                }
            } else {
                while (is_digit(*p)) {
                    p++;
                }
                if (*p == '.') {
                    error(path, line, "floating-point literals are not supported");
                }
                if (*p == 'e' || *p == 'E') {
                    error(path, line, "floating-point literals are not supported");
                }
            }
            t = new_token(TK_NUM, start, p);
            for (;;) {
                if (*p == 'u' || *p == 'U') {
                    t->suf_u = true;
                    p++;
                    continue;
                }
                if (*p == 'l' || *p == 'L') {
                    t->suf_l = true;
                    p++;
                    continue;
                }
                break;
            }
            uint64_t v;
            char *sp = t->loc;
            if (sp[0] == '0' && (sp[1] == 'x' || sp[1] == 'X')) {
                v = 0;
                char *q = sp + 2;
                while (from_hex(*q) >= 0) {
                    v = v * 16UL + (uint64_t)from_hex(*q);
                    q++;
                }
            } else if (sp[0] == '0' && t->slen > 1) {
                v = 0;
                char *q = sp + 1;
                while (*q >= '0' && *q <= '7') {
                    v = v * 8UL + (uint64_t)(*q - '0');
                    q++;
                }
            } else {
                v = 0;
                char *q = sp;
                while (is_digit(*q)) {
                    v = v * 10UL + (uint64_t)(*q - '0');
                    q++;
                }
            }
            (void)0;
            t->val = (int64_t)v;
        } else if (*p == '\'') {
            /* char literal */
            char *start = p;
            p++;
            int v;
            if (*p == '\'') {
                error(path, line, "empty char literal");
            }
            if (*p == '\n' || *p == '\0') {
                error(path, line, "unterminated char literal");
            }
            if (*p == '\\') {
                p++;
                v = read_escape(&p, path, line);
            } else {
                v = (unsigned char)*p;
                p++;
            }
            if (*p != '\'') {
                error(path, line, "multi-character char literal not supported");
            }
            p++;
            t = new_token(TK_NUM, start, p);
            t->val = (int64_t)v;
        } else if (*p == '"') {
            char *start = p;
            p++;
            for (;;) {
                if (*p == '\0' || *p == '\n') {
                    error(path, line, "unterminated string literal");
                }
                if (*p == '\\') {
                    p += 2;
                    continue;
                }
                if (*p == '"') {
                    break;
                }
                p++;
            }
            p++;
            int cnt = 0;
            uint8_t *body = string_body(start + 1, p - 1, &cnt, path, line);
            t = new_token(TK_STR, start, p);
            t->str = (char *)body;
            t->cnt = cnt;
        } else if (is_ident0(*p)) {
            char *start = p;
            while (is_ident1(*p)) {
                p++;
            }
            t = new_token(TK_IDENT, start, p);
            t->str = xstrndup(start, (size_t)(p - start));
        } else if (lex_asm && (*p == '@' || *p == '\\')) {
            t = new_token(TK_PUNCT, p, p + 1);
            p++;
        } else {
            const char *const *pp;
            for (pp = puncts; *pp; pp++) {
                size_t n = strlen(*pp);
                if (strncmp(p, *pp, n) == 0) {
                    t = new_token(TK_PUNCT, p, p + (int)n);
                    p += (int)n;
                    break;
                }
            }
            if (!t) {
                error(path, line, "invalid character in source");
            }
        }

        t->at_bol = at_bol;
        t->has_space = has_space;
        t->file = path;
        t->line = line;
        at_bol = false;
        has_space = false;
        cur->next = t;
        cur = t;
    }

    Token *eof = new_token(TK_EOF, p, p);
    eof->at_bol = true;
    eof->file = path;
    eof->line = line;
    cur->next = eof;
    cur = eof;
    return head.next;
}

static Token *tokenize(char *path) {
    char *src = read_file(path);
    if (!src) {
        error_nof(strcat2("cannot open '", strcat2(path, "'")));
    }
    return tokenize_file(path, src);
}

/* ================= preprocessor ================= */

struct MacroParam {
    char *name;
    struct MacroParam *next;
};

struct Macro;

typedef struct MacroParam MacroParam;
typedef struct Macro Macro;

struct Macro {
    char *name;
    bool is_func;
    bool is_variadic;
    bool is_any_args;         /* function-like, ignores argument count */
    struct MacroParam *params;
    Token *body;              /* replacement list (may be NULL = empty) */
    struct Macro *bucket_next;
};

#define MACRO_BUCKETS 256
static struct Macro *macro_tab[MACRO_BUCKETS];

static unsigned str_hash(char *s) {
    unsigned h = 2166136261U;
    while (*s) {
        h ^= (unsigned char)*s;
        h *= 16777619U;
        s++;
    }
    return h;
}

static struct Macro *find_macro(char *name) {
    struct Macro *m = macro_tab[str_hash(name) % MACRO_BUCKETS];
    while (m) {
        if (strcmp(m->name, name) == 0) {
            return m;
        }
        m = m->bucket_next;
    }
    return NULL;
}

static void add_macro(struct Macro *m) {
    unsigned b = str_hash(m->name) % MACRO_BUCKETS;
    m->bucket_next = macro_tab[b];
    macro_tab[b] = m;
}

static void undef_macro(char *name) {
    struct Macro **pp = &macro_tab[str_hash(name) % MACRO_BUCKETS];
    while (*pp) {
        if (strcmp((*pp)->name, name) == 0) {
            *pp = (*pp)->bucket_next;
            return;
        }
        pp = &(*pp)->bucket_next;
    }
}

/* -D definitions are made again for every translation unit (compile_unit
 * clears the macro table) */
static char *cmdline_defs[128];
static int    n_cmdline_defs;

static void add_cmdline_macro(char *def);

static void record_cmdline_macro(char *def) {
    add_cmdline_macro(def);
    if (n_cmdline_defs < 128) {
        cmdline_defs[n_cmdline_defs++] = xstrdup(def);
    }
}

static Token *copy_token(Token *t) {
    Token *n = (Token *)xcalloc(1, sizeof(Token));
    *n = *t;
    n->next = NULL;
    return n;
}

/* Deep copy of a token list (links through NULL, drops EOF) */
static Token *copy_token_list(Token *tok) {
    Token head;
    Token *cur = &head;
    head.next = NULL;
    while (tok && tok->kind != TK_EOF) {
        cur->next = copy_token(tok);
        cur = cur->next;
        tok = tok->next;
    }
    cur->next = NULL;
    return head.next;
}

/* include path handling */
static char *inc_dirs[128];          /* -I plus defaults */
static int    n_inc_dirs;
static char  *once_files[512];
static int    n_once_files;

static char *dirname_of(Token *t) {
    return path_dir(t->file);
}

static char *search_include_paths(Token *inc_tok, char *name, bool quoted) {
    if (quoted) {
        char *dir = dirname_of(inc_tok);
        char *cand = strcat2(strcat2(dir, "/"), name);
        char *src = read_file(cand);
        if (src) {
            return cand;
        }
    }
    int i;
    for (i = 0; i < n_inc_dirs; i++) {
        char *cand = strcat2(strcat2(inc_dirs[i], "/"), name);
        char *src = read_file(cand);
        if (src) {
            return cand;
        }
    }
    return NULL;
}

static void add_inc_dir(char *dir) {
    if (n_inc_dirs < 128) {
        inc_dirs[n_inc_dirs++] = dir;
    }
}

static bool pragma_once_seen(char *path) {
    int i;
    for (i = 0; i < n_once_files; i++) {
        if (strcmp(once_files[i], path) == 0) {
            return true;
        }
    }
    return false;
}

static void mark_pragma_once(char *path) {
    if (!pragma_once_seen(path) && n_once_files < 512) {
        once_files[n_once_files++] = path;
    }
}

/* advance to the first token of the next line (or EOF) */
static Token *end_of_line(Token *tok) {
    while (!tok->at_bol && tok->kind != TK_EOF) {
        tok = tok->next;
    }
    return tok;
}

/* --- # stringize --- */

static Token *stringize(Token *hash, Token *arg) {
    int cap = 64;
    char *buf = (char *)xmalloc((size_t)cap);
    int n = 0;
    for (Token *t = arg; t && t->kind != TK_EOF; t = t->next) {
        if (t != arg && (t->has_space || t->at_bol)) {
            if (n + 1 >= cap) {
                cap *= 2;
                buf = (char *)xrealloc(buf, (size_t)cap);
            }
            buf[n++] = ' ';
        }
        int slen = t->slen;
        if (t->kind == TK_STR) {
            slen += 2;
        }
        if (n + 2 * slen + 2 >= cap) {
            while (n + 2 * slen + 2 >= cap) {
                cap *= 2;
            }
            buf = (char *)xrealloc(buf, (size_t)cap);
        }
        if (t->kind == TK_STR) {
            buf[n++] = '"';
            int i;
            for (i = 0; i < t->cnt; i++) {
                char c = t->str[i];
                if (c == '"' || c == '\\') {
                    buf[n++] = '\\';
                }
                buf[n++] = c;
            }
            buf[n++] = '"';
        } else {
            memcpy(buf + n, t->loc, (size_t)t->slen);
            n += t->slen;
        }
    }
    buf[n] = '\0';
    Token *out = copy_token(hash);
    out->kind = TK_STR;
    out->str = buf;
    out->cnt = n;
    out->loc = buf;
    out->slen = n;
    out->next = NULL;
    return out;
}

/* --- ## paste: retokenize the concatenated spellings --- */

static Token *paste_tokens(Token *a, Token *b) {
    char *text = strcat2(xstrndup(a->loc, (size_t)a->slen),
                         xstrndup(b->loc, (size_t)b->slen));
    Token *list = tokenize_file("<paste>", text);
    if (list->kind == TK_EOF) {
        error(a->file, a->line, "pasting forms an invalid token");
    }
    /* keep only tokens of the first line */
    Token *res = NULL;
    Token *last = NULL;
    for (Token *t = list; t && t->kind != TK_EOF; t = t->next) {
        Token *cp = copy_token(t);
        cp->file = a->file;
        cp->line = a->line;
        cp->at_bol = a->at_bol;
        cp->has_space = a->has_space;
        if (last) {
            last->next = cp;
        } else {
            res = cp;
        }
        last = cp;
    }
    if (last) {
        last->next = NULL;
    }
    return res;
}

/* --- macro argument reading --- */

typedef struct MacroArg MacroArg;
struct MacroArg {
    char *name;
    Token *tok;   /* raw tokens */
    Token *expanded;
    Token *sep;   /* the ',' that ended this argument, NULL for the last one */
    struct MacroArg *next;
};

/* read balanced (...) args starting at the '(' (tok). Returns args list,
 * sets *rest to the token after ')'. */
static MacroArg *read_macro_args(Token *tok, struct Macro *m, Token **rest) {
    MacroArg arghead;
    MacroArg *cur = &arghead;
    arghead.next = NULL;
    Token *t = tok->next; /* first token inside parens */
    int level = 1;
    Token rawhead;
    Token *rcur = &rawhead;
    rawhead.next = NULL;
    int nargs = 0;
    bool done = false;

    while (!done) {
        if (t->kind == TK_EOF) {
            error(t->file, t->line, "unterminated macro argument list");
        }
        if (t->kind == TK_PUNCT && equal_tok(t, "(")) {
            level++;
        } else if (t->kind == TK_PUNCT && equal_tok(t, ")")) {
            level--;
            if (level == 0) {
                done = true;
                /* flush current arg */
                MacroArg *a = (MacroArg *)xcalloc(1, sizeof(MacroArg));
                a->name = NULL;
                a->tok = rawhead.next;
                a->expanded = NULL;
                cur->next = a;
                cur = a;
                nargs++;
                break;
            }
        } else if (level == 1 && t->kind == TK_PUNCT && equal_tok(t, ",")) {
            MacroArg *a = (MacroArg *)xcalloc(1, sizeof(MacroArg));
            a->name = NULL;
            a->tok = rawhead.next;
            a->expanded = NULL;
            a->sep = t;
            cur->next = a;
            cur = a;
            nargs++;
            rcur = &rawhead;
            rawhead.next = NULL;
            t = t->next;
            continue;
        }
        Token *cp = copy_token(t);
        rcur->next = cp;
        rcur = cp;
        t = t->next;
    }

    if (m->is_any_args) {
        /* e.g. __attribute__: accept and discard any arguments */
        *rest = t; /* the ')' token; caller resumes after it */
        return NULL;
    }

    /* name the args */
    int i = 0;
    MacroArg *a = arghead.next;
    /* single empty arg for zero-arg invocation F() */
    if (nargs == 1 && a->tok == NULL && !m->is_variadic) {
        nargs = 0;
        arghead.next = NULL;
        a = NULL;
    }
    for (struct MacroParam *p = m->params; p; p = p->next) {
        if (!a) {
            error(tok->file, tok->line, "too few macro arguments");
        }
        a->name = p->name;
        a = a->next;
        i++;
    }
    if (m->is_variadic) {
        /* the remaining arguments are one __VA_ARGS__, commas included */
        if (!a) {
            /* no argument at all: an empty __VA_ARGS__ */
            MacroArg *va = (MacroArg *)xcalloc(1, sizeof(MacroArg));
            va->name = "__VA_ARGS__";
            /* append at tail: find predecessor */
            MacroArg *pred = arghead.next;
            if (!pred) {
                arghead.next = va;
            } else {
                while (pred->next) {
                    pred = pred->next;
                }
                pred->next = va;
            }
        } else {
            a->name = "__VA_ARGS__";
            Token *last = a->tok;
            while (last && last->next) {
                last = last->next;
            }
            for (MacroArg *n = a->next; n; n = n->next) {
                Token *comma = copy_token(a->sep); /* the ',' before n */
                if (!last) {
                    a->tok = comma;
                } else {
                    last->next = comma;
                }
                last = comma;
                Token *cp = copy_token_list(n->tok);
                last->next = cp;
                while (last->next) {
                    last = last->next;
                }
                a = n;
            }
            a->next = NULL;
        }
        a = NULL;
    }
    if (a) {
        error(tok->file, tok->line, "too many macro arguments");
    }
    *rest = t; /* the ')' token; caller resumes after it */
    return arghead.next;
}

static MacroArg *find_arg(MacroArg *args, char *name) {
    for (MacroArg *a = args; a; a = a->next) {
        if (a->name && strcmp(a->name, name) == 0) {
            return a;
        }
    }
    return NULL;
}

/* fully expand a token list (no directives expected) */
static Token *expand_list(Token *tok);

typedef struct MacroSubstCtx MacroSubstCtx;
struct MacroSubstCtx {
    Token *out_head;
    Token *out_tail;
};

static void subst_append(struct MacroSubstCtx *ctx, Token *t) {
    if (ctx->out_tail) {
        ctx->out_tail->next = t;
    } else {
        ctx->out_head = t;
    }
    ctx->out_tail = t;
}

/* substitute params into a macro body; handles # and ## */
/* append argument a's fully expanded tokens to the output, placed at b */
static void subst_arg(struct MacroSubstCtx *ctx, MacroArg *a, Token *b) {
    if (!a->expanded) {
        a->expanded = expand_list(a->tok);
    }
    bool first = true;
    for (Token *t = a->expanded; t; t = t->next) {
        Token *cp = copy_token(t);
        cp->file = b->file;
        cp->line = b->line;
        cp->at_bol = false;
        /* the first token takes the parameter's place; the spacing between
         * the others is what the argument spelled, as '#' stringizes it */
        if (first) {
            cp->has_space = b->has_space;
            first = false;
        }
        subst_append(ctx, cp);
    }
}

static Token *subst_body(Token *body, MacroArg *args, Token *invok) {
    (void)invok;
    struct MacroSubstCtx ctx;
    ctx.out_head = NULL;
    ctx.out_tail = NULL;

    for (Token *b = body; b && b->kind != TK_EOF; b = b->next) {
        /* GNU ", ## __VA_ARGS__": the comma disappears with empty args */
        if (b->kind == TK_PUNCT && equal_tok(b, ",") && b->next &&
            b->next->kind == TK_PUNCT && equal_tok(b->next, "##") &&
            b->next->next && b->next->next->kind == TK_IDENT &&
            strcmp(b->next->next->str, "__VA_ARGS__") == 0) {
            MacroArg *a = find_arg(args, (char *)"__VA_ARGS__");
            if (a) {
                if (a->tok) {
                    subst_append(&ctx, copy_token(b));
                    subst_arg(&ctx, a, b);
                }
                b = b->next->next;
                continue;
            }
        }
        /* # param -> stringize */
        if (b->kind == TK_PUNCT && equal_tok(b, "#") && b->next &&
            b->next->kind == TK_IDENT) {
            MacroArg *a = find_arg(args, b->next->str);
            if (a) {
                subst_append(&ctx, stringize(b, a->tok));
                b = b->next;
                continue;
            }
        }
        /* X ## Y ## Z ... (operands may be parameters) */
        if (b->next && b->next->kind == TK_PUNCT && equal_tok(b->next, "##")) {
            /* the left operand: of a parameter only its last token is
             * pasted, the ones before it precede the result unchanged */
            Token *left = NULL;
            if (b->kind == TK_IDENT) {
                MacroArg *a = find_arg(args, b->str);
                if (a && a->tok) {
                    left = copy_token(a->tok);
                    for (Token *t = a->tok; t; t = t->next) {
                        if (!t->next || t->next->kind == TK_EOF) {
                            left = copy_token(t);
                            break;
                        }
                        subst_append(&ctx, copy_token(t));
                    }
                }
            }
            if (!left) {
                left = copy_token(b);
            }
            /* Only the end of the chain is a result: each paste joins the
             * last token so far with the first of the next operand, which
             * may itself bring more tokens after it. */
            Token *last = left;
            while (b->next && b->next->kind == TK_PUNCT && equal_tok(b->next, "##")) {
                Token *op = b->next->next;
                if (!op) {
                    error(b->file, b->line, "'##' at end of macro body");
                }
                Token *right = NULL;
                Token *right_rest = NULL;
                if (op->kind == TK_IDENT) {
                    MacroArg *a = find_arg(args, op->str);
                    if (a && a->tok) {
                        right = copy_token(a->tok);
                        right_rest = copy_token_list(a->tok->next);
                    }
                }
                if (!right) {
                    right = copy_token(op);
                }
                Token *joined = paste_tokens(last, right);
                for (Token *t = joined; t; t = t->next) {
                    if (t->next || right_rest) {
                        subst_append(&ctx, copy_token(t));
                    }
                    last = t;
                }
                for (Token *t = right_rest; t; t = t->next) {
                    if (t->next) {
                        subst_append(&ctx, copy_token(t));
                    }
                    last = t;
                }
                b = op;
            }
            subst_append(&ctx, copy_token(last));
            continue;
        }
        /* param substitution */
        if (b->kind == TK_IDENT) {
            MacroArg *a = find_arg(args, b->str);
            if (a) {
                subst_arg(&ctx, a, b);
                continue;
            }
        }
        Token *cp = copy_token(b);
        subst_append(&ctx, cp);
    }
    if (ctx.out_tail) {
        ctx.out_tail->next = NULL;
    }
    return ctx.out_head;
}

/* --- macro expansion engine --- */

/* expand all macros in a token list; returns new list */
/* __LINE__ and __FILE__ where they stand: the replacement token, or NULL */
static Token *expand_builtin(Token *tok) {
    Token *cp;
    if (strcmp(tok->str, "__LINE__") == 0) {
        cp = copy_token(tok);
        cp->kind = TK_NUM;
        cp->val = tok->line;
        return cp;
    }
    if (strcmp(tok->str, "__FILE__") == 0) {
        cp = copy_token(tok);
        cp->kind = TK_STR;
        cp->str = tok->file;
        cp->cnt = (int)strlen(tok->file);
        cp->loc = tok->file;
        cp->slen = (int)strlen(tok->file);
        return cp;
    }
    return NULL;
}

static Token *expand_list_once(Token *tok, bool *expanded) {
    Token head;
    Token *cur = &head;
    head.next = NULL;

    while (tok && tok->kind != TK_EOF) {
        if (tok->kind == TK_IDENT) {
            Token *builtin = expand_builtin(tok);
            if (builtin) {
                cur->next = builtin;
                cur = builtin;
                tok = tok->next;
                continue;
            }
            struct Macro *m = find_macro(tok->str);
            if (m && !hideset_contains(tok->hs, m->name)) {
                Token *repl = NULL;
                *expanded = true;
                if (!m->is_func) {
                    repl = copy_token_list(m->body);
                    struct Hideset *hs = hideset_prepend(tok->hs, m->name);
                    for (Token *t = repl; t; t = t->next) {
                        t->hs = hs;
                    }
                    /* splice: scan the replacement, then continue after */
                    Token *rest = tok->next;
                    if (repl) {
                        Token *end = repl;
                        while (end->next) {
                            end = end->next;
                        }
                        end->next = rest;
                        cur->next = repl;
                        cur = end;
                    }
                    tok = rest;
                    continue;
                }
                /* function-like: needs '(' next (space allowed between) */
                if (tok->next && tok->next->kind == TK_PUNCT &&
                    equal_tok(tok->next, "(")) {
                    Token *after;
                    MacroArg *args = read_macro_args(tok->next, m, &after);
                    Token *body = subst_body(m->body, args, tok);
                    /* Prosser hideset: union(HS(tok) & HS(rparen), {name}) */
                    struct Hideset *hs = hideset_union(tok->hs, after->hs);
                    hs = hideset_prepend(hs, m->name);
                    for (Token *t = body; t; t = t->next) {
                        t->hs = hs;
                        t->file = tok->file;
                        t->line = tok->line;
                    }
                    if (body) {
                        Token *end = body;
                        while (end->next) {
                            end = end->next;
                        }
                        end->next = after->next;
                        cur->next = body;
                        cur = end;
                    }
                    tok = after->next;
                    continue;
                }
                /* not invoked: emit as-is */
            }
        }
        Token *cp = copy_token(tok);
        cur->next = cp;
        cur = cp;
        tok = tok->next;
    }
    cur->next = NULL;
    return head.next;
}

/* Fully expand a token list: what an expansion produces is scanned again,
 * and a name already expanded on the way (its hideset) is left alone, so
 * "#define ping pong / #define pong ping" ends in the identifier ping. */
static Token *expand_list(Token *tok) {
    for (;;) {
        bool expanded = false;
        Token *out = expand_list_once(tok, &expanded);
        if (!expanded) {
            return out;
        }
        tok = out;
    }
}

/* --- #if constant expression evaluator --- */

struct EvalTok {
    Token *tok;
};

static int64_t eval_cond_expr(Token **tok);

static Token *eval_err_tok; /* directive token, for error reporting */

static int64_t eval_primary(Token **tok) {
    Token *t = *tok;
    if (!t) {
        error(eval_err_tok->file, eval_err_tok->line,
              "expected an expression in #if");
    }
    if (t->kind == TK_PUNCT && equal_tok(t, "(")) {
        *tok = t->next;
        int64_t v = eval_cond_expr(tok);
        if (!(*tok) || !equal_tok(*tok, ")")) {
            error(t->file, t->line, "expected ')' in #if expression");
        }
        *tok = (*tok)->next;
        return v;
    }
    if (t->kind == TK_NUM) {
        *tok = t->next;
        return t->val;
    }
    if (t->kind == TK_STR) {
        error(t->file, t->line, "string in #if expression");
    }
    /* undefined identifiers evaluate to 0 */
    *tok = t->next;
    return 0;
}

static int64_t eval_unary(Token **tok) {
    Token *t = *tok;
    if (t->kind == TK_PUNCT) {
        if (equal_tok(t, "-")) {
            *tok = t->next;
            return -eval_unary(tok);
        }
        if (equal_tok(t, "+")) {
            *tok = t->next;
            return eval_unary(tok);
        }
        if (equal_tok(t, "!")) {
            *tok = t->next;
            return eval_unary(tok) == 0 ? 1 : 0;
        }
        if (equal_tok(t, "~")) {
            *tok = t->next;
            return ~eval_unary(tok);
        }
    }
    return eval_primary(tok);
}

static int64_t eval_mul(Token **tok) {
    int64_t v = eval_unary(tok);
    for (;;) {
        Token *t = *tok;
        if (!t || t->kind != TK_PUNCT) {
            return v;
        }
        if (equal_tok(t, "*")) {
            *tok = t->next;
            v = v * eval_unary(tok);
        } else if (equal_tok(t, "/")) {
            *tok = t->next;
            int64_t r = eval_unary(tok);
            v = r == 0 ? 0 : v / r;
        } else if (equal_tok(t, "%")) {
            *tok = t->next;
            int64_t r = eval_unary(tok);
            v = r == 0 ? 0 : v % r;
        } else {
            return v;
        }
    }
}

static int64_t eval_add(Token **tok) {
    int64_t v = eval_mul(tok);
    for (;;) {
        Token *t = *tok;
        if (!t || t->kind != TK_PUNCT) {
            return v;
        }
        if (equal_tok(t, "+")) {
            *tok = t->next;
            v = v + eval_mul(tok);
        } else if (equal_tok(t, "-")) {
            *tok = t->next;
            v = v - eval_mul(tok);
        } else {
            return v;
        }
    }
}

static int64_t eval_shift(Token **tok) {
    int64_t v = eval_add(tok);
    for (;;) {
        Token *t = *tok;
        if (!t || t->kind != TK_PUNCT) {
            return v;
        }
        if (equal_tok(t, "<<")) {
            *tok = t->next;
            v = v << eval_add(tok);
        } else if (equal_tok(t, ">>")) {
            *tok = t->next;
            v = v >> eval_add(tok);
        } else {
            return v;
        }
    }
}

static int64_t eval_rel(Token **tok) {
    int64_t v = eval_shift(tok);
    for (;;) {
        Token *t = *tok;
        if (!t || t->kind != TK_PUNCT) {
            return v;
        }
        if (equal_tok(t, "<")) {
            *tok = t->next;
            v = v < eval_shift(tok) ? 1 : 0;
        } else if (equal_tok(t, "<=")) {
            *tok = t->next;
            v = v <= eval_shift(tok) ? 1 : 0;
        } else if (equal_tok(t, ">")) {
            *tok = t->next;
            v = v > eval_shift(tok) ? 1 : 0;
        } else if (equal_tok(t, ">=")) {
            *tok = t->next;
            v = v >= eval_shift(tok) ? 1 : 0;
        } else {
            return v;
        }
    }
}

static int64_t eval_eq(Token **tok) {
    int64_t v = eval_rel(tok);
    for (;;) {
        Token *t = *tok;
        if (!t || t->kind != TK_PUNCT) {
            return v;
        }
        if (equal_tok(t, "==")) {
            *tok = t->next;
            v = v == eval_rel(tok) ? 1 : 0;
        } else if (equal_tok(t, "!=")) {
            *tok = t->next;
            v = v != eval_rel(tok) ? 1 : 0;
        } else {
            return v;
        }
    }
}

static int64_t eval_bitand(Token **tok) {
    int64_t v = eval_eq(tok);
    for (;;) {
        Token *t = *tok;
        if (t && t->kind == TK_PUNCT && equal_tok(t, "&") &&
            !(t->next && equal_tok(t->next, "&"))) {
            *tok = t->next;
            v = v & eval_eq(tok);
        } else {
            return v;
        }
    }
}

static int64_t eval_bitxor(Token **tok) {
    int64_t v = eval_bitand(tok);
    for (;;) {
        Token *t = *tok;
        if (t && t->kind == TK_PUNCT && equal_tok(t, "^")) {
            *tok = t->next;
            v = v ^ eval_bitand(tok);
        } else {
            return v;
        }
    }
}

static int64_t eval_bitor(Token **tok) {
    int64_t v = eval_bitxor(tok);
    for (;;) {
        Token *t = *tok;
        if (t && t->kind == TK_PUNCT && equal_tok(t, "|") &&
            !(t->next && equal_tok(t->next, "|"))) {
            *tok = t->next;
            v = v | eval_bitxor(tok);
        } else {
            return v;
        }
    }
}

static int64_t eval_logand(Token **tok) {
    int64_t v = eval_bitor(tok);
    for (;;) {
        Token *t = *tok;
        if (t && t->kind == TK_PUNCT && equal_tok(t, "&&")) {
            *tok = t->next;
            int64_t r = eval_bitor(tok);
            v = (v != 0 && r != 0) ? 1 : 0;
        } else {
            return v;
        }
    }
}

static int64_t eval_logor(Token **tok) {
    int64_t v = eval_logand(tok);
    for (;;) {
        Token *t = *tok;
        if (t && t->kind == TK_PUNCT && equal_tok(t, "||")) {
            *tok = t->next;
            int64_t r = eval_logand(tok);
            v = (v != 0 || r != 0) ? 1 : 0;
        } else {
            return v;
        }
    }
}

static int64_t eval_cond_expr(Token **tok) {
    int64_t v = eval_logor(tok);
    Token *t = *tok;
    if (t && t->kind == TK_PUNCT && equal_tok(t, "?")) {
        *tok = t->next;
        int64_t a = eval_cond_expr(tok);
        if (!(*tok) || !equal_tok(*tok, ":")) {
            error(t->file, t->line, "expected ':' in #if expression");
        }
        *tok = (*tok)->next;
        int64_t b = eval_cond_expr(tok);
        return v != 0 ? a : b;
    }
    return v;
}

static bool eval_const_line(Token *start, Token *end) {
    eval_err_tok = start;
    Token head;
    Token *cur = &head;
    head.next = NULL;
    Token *t = start;
    while (t != end) {
        if (t->kind == TK_IDENT && strcmp(t->str, "defined") == 0) {
            Token *nt = t->next;
            bool parens = nt != NULL && nt->kind == TK_PUNCT && equal_tok(nt, "(");
            Token *name = parens ? nt->next : nt;
            if (!name || name->kind != TK_IDENT) {
                error(t->file, t->line, "bad 'defined' usage");
            }
            Token *after = name->next;
            if (parens && !(after && equal_tok(after, ")"))) {
                error(name->file, name->line, "expected ')' after defined(name)");
            }
            Token *cp = copy_token(t);
            cp->kind = TK_NUM;
            cp->val = find_macro(name->str) ? 1 : 0;
            cur->next = cp;
            cur = cp;
            t = parens ? after->next : after;
            continue;
        }
        Token *cp = copy_token(t);
        cur->next = cp;
        cur = cp;
        t = t->next;
    }
    cur->next = NULL;
    Token *expanded = expand_list(head.next);
    Token *it = expanded;
    int64_t v = eval_cond_expr(&it);
    if (it && it->kind != TK_EOF) {
        error(it->file, it->line, "trailing tokens in #if expression");
    }
    return v != 0;
}

/* --- directives --- */

struct Cond {
    bool is_true;    /* current branch is live */
    bool seen_true;  /* some branch was taken already */
    bool in_else;
};

#define MAX_COND_DEPTH 128
#define MAX_INCLUDE_DEPTH 64

static int incl_depth;

static char *collect_include_name(Token *tok, bool *quoted, Token **rest) {
    Token *t = tok->next;
    char *name = NULL;
    if (t && t->kind == TK_STR) {
        name = xstrndup(t->str, (size_t)t->cnt);
        *quoted = true;
        *rest = t->next;
        return name;
    }
    if (t && t->kind == TK_PUNCT && equal_tok(t, "<")) {
        int cap = 64;
        char *buf = (char *)xmalloc((size_t)cap);
        int n = 0;
        t = t->next;
        for (;;) {
            if (!t || t->kind == TK_EOF || t->at_bol) {
                error(tok->file, tok->line, "expected '>' in #include");
            }
            if (t->kind == TK_PUNCT && equal_tok(t, ">")) {
                break;
            }
            int slen = t->slen;
            if (n + slen + 1 >= cap) {
                while (n + slen + 1 >= cap) {
                    cap *= 2;
                }
                buf = (char *)xrealloc(buf, (size_t)cap);
            }
            memcpy(buf + n, t->loc, (size_t)slen);
            n += slen;
            t = t->next;
        }
        buf[n] = '\0';
        name = buf;
        *quoted = false;
        *rest = t->next;
        return name;
    }
    error(tok->file, tok->line, "expected a filename after #include");
    return NULL;
}

static void do_include(Token *tok, Token **ptok) {
    bool quoted = false;
    Token *after;
    char *name = collect_include_name(tok, &quoted, &after);
    char *path = search_include_paths(tok, name, quoted);
    if (!path) {
        error(tok->file, tok->line,
              strcat2("could not find include file '", strcat2(name, "'")));
    }
    *ptok = after; /* skip the directive line (name already consumed) */
    if (pragma_once_seen(path)) {
        return;
    }
    if (incl_depth >= MAX_INCLUDE_DEPTH) {
        error(tok->file, tok->line, "#include nested too deeply");
    }
    char *src = read_file(path);
    if (!src) {
        error(tok->file, tok->line, strcat2("cannot read '", strcat2(path, "'")));
    }
    Token *body = tokenize_file(path, src);
    /* splice the file's tokens in place of the directive line; the caller's
     * loop continues into them directly */
    Token *end = body;
    if (end->kind == TK_EOF) {
        return;
    }
    while (end->next && end->next->kind != TK_EOF) {
        end = end->next;
    }
    end->next = *ptok;
    *ptok = body;
}

static Token *preprocess(Token *tok) {
    Token head;
    Token *cur = &head;
    head.next = NULL;
    struct Cond conds[MAX_COND_DEPTH];
    int ncond = 0;

    while (tok->kind != TK_EOF) {
        /* directives */
        if (tok->at_bol && tok->kind == TK_PUNCT && equal_tok(tok, "#")) {
            Token *d = tok->next;
            bool active = (ncond == 0) || conds[ncond - 1].is_true;
            if (d->kind != TK_IDENT) {
                if (active) {
                    error(d->file, d->line, "invalid directive");
                }
                tok = end_of_line(d);
                continue;
            }
            if (equal_ident(d, "ifdef") || equal_ident(d, "ifndef")) {
                Token *name = d->next;
                if (!name || name->kind != TK_IDENT) {
                    error(d->file, d->line, "macro name expected");
                }
                bool has = find_macro(name->str) != NULL;
                bool val = equal_ident(d, "ifdef") ? has : !has;
                if (ncond >= MAX_COND_DEPTH) {
                    error(d->file, d->line, "too many nested conditionals");
                }
                conds[ncond].is_true = active && val;
                conds[ncond].seen_true = val;
                conds[ncond].in_else = false;
                ncond++;
                tok = end_of_line(d);
                continue;
            }
            if (equal_ident(d, "if")) {
                bool val = false;
                if (active) {
                    val = eval_const_line(d->next, end_of_line(d->next));
                }
                if (ncond >= MAX_COND_DEPTH) {
                    error(d->file, d->line, "too many nested conditionals");
                }
                conds[ncond].is_true = active && val;
                conds[ncond].seen_true = val;
                conds[ncond].in_else = false;
                ncond++;
                tok = end_of_line(d);
                continue;
            }
            if (equal_ident(d, "elif")) {
                if (ncond == 0) {
                    error(d->file, d->line, "#elif without #if");
                }
                struct Cond *c = &conds[ncond - 1];
                if (c->in_else) {
                    error(d->file, d->line, "#elif after #else");
                }
                bool parent_active = (ncond == 1) || conds[ncond - 2].is_true;
                bool val = false;
                if (!c->seen_true && parent_active) {
                    val = eval_const_line(d->next, end_of_line(d->next));
                }
                c->is_true = !c->seen_true && parent_active && val;
                c->seen_true = c->seen_true || val;
                tok = end_of_line(d);
                continue;
            }
            if (equal_ident(d, "else")) {
                if (ncond == 0) {
                    error(d->file, d->line, "#else without #if");
                }
                struct Cond *c = &conds[ncond - 1];
                if (c->in_else) {
                    error(d->file, d->line, "duplicate #else");
                }
                c->in_else = true;
                bool parent_active = (ncond == 1) || conds[ncond - 2].is_true;
                c->is_true = !c->seen_true && parent_active;
                c->seen_true = true;
                tok = end_of_line(d);
                continue;
            }
            if (equal_ident(d, "endif")) {
                if (ncond == 0) {
                    error(d->file, d->line, "#endif without #if");
                }
                ncond--;
                tok = end_of_line(d);
                continue;
            }
            if (!active) {
                tok = end_of_line(d);
                continue;
            }
            if (equal_ident(d, "include")) {
                incl_depth++;
                do_include(d, &tok);
                incl_depth--;
                continue;
            }
            if (equal_ident(d, "define")) {
                Token *name = d->next;
                if (!name || name->kind != TK_IDENT) {
                    error(d->file, d->line, "macro name missing");
                }
                struct Macro *m = (struct Macro *)xcalloc(1, sizeof(struct Macro));
                m->name = name->str;
                Token *body_start;
                if (name->next && name->next->kind == TK_PUNCT &&
                    equal_tok(name->next, "(") && !name->next->has_space) {
                    /* function-like */
                    m->is_func = true;
                    Token *t = name->next->next;
                    if (equal_tok(t, ")")) {
                        body_start = t->next;
                    } else {
                        struct MacroParam *ptail = NULL;
                        for (;;) {
                            if (t->kind == TK_EOF) {
                                error(name->file, name->line,
                                      "unterminated macro parameter list");
                            }
                            if (equal_tok(t, "...")) {
                                m->is_variadic = true;
                                t = t->next;
                                if (!equal_tok(t, ")")) {
                                    error(name->file, name->line,
                                          "expected ')' after '...'");
                                }
                                body_start = t->next;
                                break;
                            }
                            if (t->kind != TK_IDENT) {
                                error(t->file, t->line,
                                      "macro parameter name expected");
                            }
                            struct MacroParam *p =
                                (struct MacroParam *)xcalloc(1, sizeof(struct MacroParam));
                            p->name = t->str;
                            /* keep declaration order: arguments are matched to
                             * parameters by walking this list */
                            if (ptail) {
                                ptail->next = p;
                            } else {
                                m->params = p;
                            }
                            ptail = p;
                            t = t->next;
                            if (equal_tok(t, "...")) {
                                m->is_variadic = true;
                                t = t->next;
                            }
                            if (!equal_tok(t, ",") && !equal_tok(t, ")")) {
                                error(t->file, t->line,
                                      "expected ',' or ')' in macro parameter list");
                            }
                            if (equal_tok(t, ")")) {
                                body_start = t->next;
                                break;
                            }
                            t = t->next;
                        }
                    }
                } else {
                    body_start = name->next;
                }
                /* body: rest of the line */
                Token bodyhead;
                Token *bcur = &bodyhead;
                bodyhead.next = NULL;
                for (Token *t = body_start; !t->at_bol && t->kind != TK_EOF;
                     t = t->next) {
                    Token *cp = copy_token(t);
                    bcur->next = cp;
                    bcur = cp;
                }
                bcur->next = NULL;
                m->body = bodyhead.next;
                undef_macro(m->name); /* allow redefinition */
                add_macro(m);
                tok = end_of_line(d);
                continue;
            }
            if (equal_ident(d, "undef")) {
                Token *name = d->next;
                if (!name || name->kind != TK_IDENT) {
                    error(d->file, d->line, "macro name missing");
                }
                undef_macro(name->str);
                tok = end_of_line(d);
                continue;
            }
            if (equal_ident(d, "error")) {
                int cap = 128;
                char *buf = (char *)xmalloc((size_t)cap);
                int n = 0;
                for (Token *t = d->next; !t->at_bol && t->kind != TK_EOF;
                     t = t->next) {
                    int slen = t->slen;
                    if (n + slen + 2 >= cap) {
                        while (n + slen + 2 >= cap) {
                            cap *= 2;
                        }
                        buf = (char *)xrealloc(buf, (size_t)cap);
                    }
                    if (n > 0) {
                        buf[n++] = ' ';
                    }
                    memcpy(buf + n, t->loc, (size_t)slen);
                    n += slen;
                }
                buf[n] = '\0';
                error(d->file, d->line, strcat2("#error ", buf));
            }
            if (equal_ident(d, "warning")) {
                tok = end_of_line(d);
                continue;
            }
            if (equal_ident(d, "pragma")) {
                Token *t = d->next;
                if (t && t->kind == TK_IDENT && strcmp(t->str, "once") == 0) {
                    mark_pragma_once(t->file);
                }
                tok = end_of_line(d);
                continue;
            }
            if (equal_ident(d, "line")) {
                tok = end_of_line(d);
                continue;
            }
            error(d->file, d->line,
                  strcat2("unknown directive '#", strcat2(d->str, "'")));
        }

        bool active = (ncond == 0) || conds[ncond - 1].is_true;
        if (!active) {
            tok = tok->next;
            continue;
        }

        /* macro expansion: rescan from the same position after splicing */
        if (tok->kind == TK_IDENT) {
            Token *builtin = expand_builtin(tok);
            if (builtin) {
                builtin->at_bol = tok->at_bol;
                builtin->has_space = tok->has_space;
                cur->next = builtin;
                cur = builtin;
                tok = tok->next;
                continue;
            }
            struct Macro *m = find_macro(tok->str);
            if (m && !hideset_contains(tok->hs, m->name)) {
                if (!m->is_func) {
                    Token *repl = copy_token_list(m->body);
                    struct Hideset *hs = hideset_prepend(tok->hs, m->name);
                    for (Token *t = repl; t; t = t->next) {
                        t->hs = hs;
                        t->at_bol = false;
                    }
                    Token *rest = tok->next;
                    if (repl) {
                        Token *end = repl;
                        while (end->next) {
                            end = end->next;
                        }
                        end->next = rest;
                        /* continue scanning at the replacement's head */
                        Token *first = repl;
                        first->at_bol = tok->at_bol;
                        first->has_space = tok->has_space;
                        first->file = tok->file;
                        first->line = tok->line;
                        tok = first;
                    } else {
                        tok = rest;
                    }
                    continue;
                }
                if (tok->next && tok->next->kind == TK_PUNCT &&
                    equal_tok(tok->next, "(")) {
                    Token *after;
                    MacroArg *args = read_macro_args(tok->next, m, &after);
                    Token *body = subst_body(m->body, args, tok);
                    struct Hideset *hs = hideset_union(tok->hs, after->hs);
                    hs = hideset_prepend(hs, m->name);
                    for (Token *t = body; t; t = t->next) {
                        t->hs = hs;
                    }
                    Token *rest = after->next;
                    if (body) {
                        Token *end = body;
                        while (end->next) {
                            end = end->next;
                        }
                        end->next = rest;
                        body->at_bol = tok->at_bol;
                        body->has_space = tok->has_space;
                        body->file = tok->file;
                        body->line = tok->line;
                        tok = body;
                    } else {
                        tok = rest;
                        tok->at_bol = tok->at_bol;
                    }
                    continue;
                }
            }
        }

        Token *cp = copy_token(tok);
        cur->next = cp;
        cur = cp;
        tok = tok->next;
    }

    if (ncond != 0) {
        error(tok->file, tok->line, "unterminated conditional directive");
    }
    Token *eofc = copy_token(tok); /* keep the stream EOF-terminated */
    eofc->at_bol = true;
    cur->next = eofc;
    cur = eofc;
    cur->next = NULL;
    return head.next;
}

static void seed_builtin_macros(void) {
    /* __attribute__((...)) is not erased here: the parser reads it, because
     * packed and aligned decide where the members of a structure lie */
    const char *const empty_obj[] = {
        "__restrict", "__restrict__", "__inline", "__inline__",
        "__extension__", "__signed__", "__volatile__", NULL
    };
    for (int i = 0; empty_obj[i]; i++) {
        struct Macro *m = (struct Macro *)xcalloc(1, sizeof(struct Macro));
        m->name = xstrdup((char *)empty_obj[i]);
        m->body = NULL;
        add_macro(m);
    }
    struct Macro *stdc = (struct Macro *)xcalloc(1, sizeof(struct Macro));
    stdc->name = xstrdup((char *)"__STDC__");
    Token *tb = (Token *)xcalloc(1, sizeof(Token));
    tb->kind = TK_NUM;
    tb->val = 1;
    stdc->body = tb;
    add_macro(stdc);
}

/* ================= types ================= */

enum TypeKind {
    TY_VOID,
    TY_BOOL,
    TY_CHAR,
    TY_SHORT,
    TY_INT,
    TY_LONG,
    TY_PTR,
    TY_ARRAY,
    TY_FUNC,
    TY_STRUCT,
    TY_UNION,
    TY_ENUM,
};

typedef struct Type Type;
typedef struct Member Member;

struct Type {
    enum TypeKind kind;
    int  size;         /* sizeof value */
    int  align;
    bool is_unsigned;
    Type *base;        /* pointer/array element type */
    int  array_len;    /* -1 = incomplete array */
    Member *members;   /* struct/union */
    bool is_complete;  /* struct/union/enum definition seen */
    char *tag;         /* struct/union/enum tag name */
    /* function type */
    Type *ret;
    Type **params;
    int  nparams;
    bool is_varargs;
    bool has_proto;
    bool is_volatile;  /* the type as declared volatile: the built-in types
                          are shared, so a volatile one is a copy */
};

struct Member {
    Type *ty;
    char *name;
    int   idx;
    int   offset;
    int   align;      /* __attribute__ on the member: 1 (packed) or aligned(N);
                       * 0: the member type's own alignment */
    Member *next;
};

static Type ty_void_val    = { TY_VOID,  0, 1, false, NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };
static Type ty_bool_val    = { TY_BOOL,  1, 1, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };
static Type ty_char_val    = { TY_CHAR,  1, 1, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };
static Type ty_schar_val   = { TY_CHAR,  1, 1, false, NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };
static Type ty_uchar_val   = { TY_CHAR,  1, 1, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };
static Type ty_short_val   = { TY_SHORT, 2, 2, false, NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };
static Type ty_ushort_val  = { TY_SHORT, 2, 2, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };
static Type ty_int_val     = { TY_INT,   4, 4, false, NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };
static Type ty_uint_val    = { TY_INT,   4, 4, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };
static Type ty_long_val    = { TY_LONG,  8, 8, false, NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };
static Type ty_ulong_val   = { TY_LONG,  8, 8, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false, false };

#define ty_void    (&ty_void_val)
#define ty_bool    (&ty_bool_val)
#define ty_char    (&ty_char_val)    /* plain char is unsigned on AArch64 */
#define ty_schar   (&ty_schar_val)
#define ty_uchar   (&ty_uchar_val)
#define ty_short   (&ty_short_val)
#define ty_ushort  (&ty_ushort_val)
#define ty_int     (&ty_int_val)
#define ty_uint    (&ty_uint_val)
#define ty_long    (&ty_long_val)
#define ty_ulong   (&ty_ulong_val)

static Type *new_type(enum TypeKind kind, int size, int align) {
    Type *t = (Type *)xcalloc(1, sizeof(Type));
    t->kind = kind;
    t->size = size;
    t->align = align;
    t->array_len = -1;
    return t;
}

static Type *pointer_to(Type *base) {
    Type *t = new_type(TY_PTR, 8, 8);
    t->base = base;
    t->is_unsigned = true;
    return t;
}

/* the same type, apart: for one that carries a qualifier */
static Type *copy_type(Type *ty) {
    Type *t = (Type *)xcalloc(1, sizeof(Type));
    *t = *ty;
    return t;
}

static Type *array_of(Type *base, int len) {
    Type *t = new_type(TY_ARRAY, base->size * (len < 0 ? 0 : len), base->align);
    t->base = base;
    t->array_len = len;
    return t;
}

static Type *func_type(Type *ret) {
    Type *t = new_type(TY_FUNC, 8, 8);
    t->ret = ret;
    return t;
}

static Type *enum_type(void) {
    Type *t = new_type(TY_ENUM, 4, 4);
    t->is_unsigned = false;
    return t;
}

static bool is_integer(Type *ty) {
    return ty->kind == TY_BOOL || ty->kind == TY_CHAR || ty->kind == TY_SHORT ||
           ty->kind == TY_INT || ty->kind == TY_LONG || ty->kind == TY_ENUM;
}

static bool is_ptr_like(Type *ty) {
    return ty->kind == TY_PTR || (ty->kind == TY_ARRAY);
}

static bool is_scalar(Type *ty) {
    return is_integer(ty) || is_ptr_like(ty);
}

static bool is_compatible(Type *a, Type *b) {
    if (a == b) {
        return true;
    }
    if (a->kind != b->kind) {
        return false;
    }
    switch (a->kind) {
    case TY_VOID:
        return true;
    case TY_CHAR:
    case TY_SHORT:
    case TY_INT:
    case TY_LONG:
    case TY_BOOL:
        return a->is_unsigned == b->is_unsigned && a->size == b->size;
    case TY_PTR:
        return is_compatible(a->base, b->base);
    case TY_ARRAY:
        return is_compatible(a->base, b->base);
    case TY_FUNC: {
        if (!is_compatible(a->ret, b->ret)) {
            return false;
        }
        if (a->nparams != b->nparams) {
            return false;
        }
        for (int i = 0; i < a->nparams; i++) {
            if (!is_compatible(a->params[i], b->params[i])) {
                return false;
            }
        }
        return true;
    }
    case TY_STRUCT:
    case TY_UNION:
    case TY_ENUM:
        return a == b;
    }
    return false;
}

static bool is_struct_type(Type *ty) {
    return ty->kind == TY_STRUCT || ty->kind == TY_UNION;
}

/* Whether a value of type FROM may stand where one of type TO is looked
 * for, as in an assignment: a struct or a union as the same struct or
 * union, and as nothing else, and nothing else as one.  Scalars pass among
 * themselves as they did. */
static bool value_fits_type(Type *to, Type *from) {
    if (is_struct_type(to) || is_struct_type(from)) {
        return is_compatible(to, from);
    }
    return true;
}

/* integer promotion + usual arithmetic conversions */
static Type *common_type(Type *a, Type *b) {
    if (a->kind == TY_ENUM) {
        a = ty_int;
    }
    if (b->kind == TY_ENUM) {
        b = ty_int;
    }
    if (!is_integer(a) || !is_integer(b)) {
        /* at least one side must be a pointer; result is the pointer type */
        if (is_ptr_like(a)) {
            return a;
        }
        if (is_ptr_like(b)) {
            return b;
        }
        return ty_long;
    }
    Type *p = a->size >= 4 ? a : ty_int;   /* integer promotion */
    Type *q = b->size >= 4 ? b : ty_int;
    if (p->size == q->size) {
        if (p->is_unsigned == q->is_unsigned) {
            return p;
        }
        return p->is_unsigned ? p : q;
    }
    return p->size > q->size ? p : q;
}

static Member *find_member(Type *ty, char *name) {
    for (Member *m = ty->members; m; m = m->next) {
        if (m->name && strcmp(m->name, name) == 0) {
            return m;
        }
    }
    return NULL;
}

static char *type_name(Type *ty) {
    switch (ty->kind) {
    case TY_VOID:   return (char *)"void";
    case TY_BOOL:   return (char *)"_Bool";
    case TY_CHAR:   return ty->is_unsigned ? (char *)"char" : (char *)"signed char";
    case TY_SHORT:  return ty->is_unsigned ? (char *)"unsigned short" : (char *)"short";
    case TY_INT:    return ty->is_unsigned ? (char *)"unsigned int" : (char *)"int";
    case TY_LONG:   return ty->is_unsigned ? (char *)"unsigned long" : (char *)"long";
    case TY_PTR:    return strcat2((char *)"pointer to ", type_name(ty->base));
    case TY_ARRAY:  return strcat2((char *)"array of ", type_name(ty->base));
    case TY_FUNC:   return (char *)"function";
    case TY_STRUCT: return strcat2((char *)"struct ", ty->tag ? ty->tag : (char *)"<anon>");
    case TY_UNION:  return strcat2((char *)"union ", ty->tag ? ty->tag : (char *)"<anon>");
    case TY_ENUM:   return strcat2((char *)"enum ", ty->tag ? ty->tag : (char *)"<anon>");
    }
    return (char *)"?";
}

/* The words of a value of type FROM standing where one of type TO is looked
 * for, with WHAT is looked for: "incompatible types when assigning to type
 * 'struct A' from type 'struct B'", as gcc says it */
static char *types_given(const char *what, Type *to, Type *from) {
    return strcat2(strcat2(strcat2(what, strcat2("to type '", type_name(to))),
                           "' from type '"),
                   strcat2(type_name(from), "'"));
}

/* ================= AST + symbols ================= */

enum NodeKind {
    ND_ADD, ND_SUB, ND_MUL, ND_DIV, ND_MOD,
    ND_AND, ND_OR, ND_XOR, ND_SHL, ND_SHR,
    ND_EQ, ND_NE, ND_LT, ND_LE,
    ND_ANDAND, ND_OROR, ND_NOT, ND_NEG, ND_BNOT,
    ND_ASSIGN, ND_COND, ND_COMMA,
    ND_MEMBER, ND_ADDR, ND_DEREF,
    ND_VAR, ND_NUM, ND_CAST,
    ND_CALL, ND_CALLPTR,
    ND_RETURN, ND_IF, ND_FOR, ND_DO, ND_SWITCH,
    ND_CASE, ND_GOTO, ND_LABEL, ND_BREAK, ND_CONTINUE, ND_BLOCK,
    ND_A_ADD, ND_A_SUB, ND_A_MUL, ND_A_DIV, ND_A_MOD,
    ND_A_AND, ND_A_OR, ND_A_XOR, ND_A_SHL, ND_A_SHR,
    ND_POST_INCDEC, ND_EXPR_STMT,
    ND_VA_START, ND_VA_ARG, ND_VA_END, ND_VA_COPY,
    ND_COMPOUND,
    ND_ASM, ND_ASMOP,
    ND_NOP
};

typedef struct Node Node;
typedef struct Obj Obj;
typedef struct Reloc Reloc;
struct Fixup;
typedef struct Initializer Initializer;
typedef struct InitDesg InitDesg;

struct Node {
    enum NodeKind kind;
    Type *ty;
    Node *lhs, *rhs;
    Node *cond, *then_s, *els, *init, *inc, *body;
    Member *member;
    Obj *var;
    int64_t val;
    Token *tok;
    Node *args;        /* call arguments (linked via next) */
    Node *next;        /* statement list link */
    char *label;       /* goto/label name */
    Node *case_next;   /* switch case chain */
    int64_t case_val;
    Node *default_case;
    Obj *ret_buf;      /* call: local the callee fills a returned struct into;
                          a struct argument: the local copy passed for it */
    char *asm_text;    /* ND_ASM: the assembly, its strings joined */
};

/* sections */
enum GSection { SEC_DATA = 0, SEC_BSS, SEC_RODATA, SEC_TEXT };

struct Obj {
    char *name;
    Type *ty;
    bool is_local;
    int  offset;          /* local: its place in the frame, [x29 + offset] */
    bool addr_taken;      /* local: its address is somewhere, so it is in memory
                             for good */
    bool is_volatile;     /* local: every access to the memory it names */
    long nuses;           /* local: how often the function comes to it, a use
                             in a loop counting for the loops around it */
    int  reg;             /* local: the callee-saved register it lives in, -1
                             for the frame */
    bool is_function;
    bool is_definition;
    bool is_static;
    bool is_string_lit;
    bool is_extern_proto; /* declared but never defined */
    bool referenced;      /* symbol actually used by generated code */
    enum GSection sec;
    int  align;
    char *init_data;      /* byte image for SEC_DATA/SEC_RODATA */
    int   init_size;
    Reloc *init_relocs;
    Obj  *next;           /* all-objects list, declaration order */
    Node *fn_body;        /* function body (ND_BLOCK) */
    Obj  *pargs[32];      /* parameter variables, in declaration order */
    int   npargs;
    /* codegen output (functions only) */
    uint32_t *emit_code;
    int   emit_code_len;
    struct Fixup *emit_fixups;
    int   emit_fixups_len;
    long  text_off;       /* byte offset within .text (assigned by writer) */
    long  sym_offset;     /* byte offset within its section (data vars) */
    int   sym_idx;        /* output symbol index (assigned by writer) */
    int   frame_size;     /* aligned frame size (functions; set at parse) */
    Obj  *ret_slot;       /* local holding x8, where a returned struct goes */
    int   va_area_off;    /* variadic functions: frame offset of the 64-byte
                           * area holding x0..x7 for va_arg (0: none) */
    Obj  *locals;         /* the function's local variables in the order they
                             were declared, the parameters first */
    bool no_reg_vars;     /* an __asm__ of the function clobbers a register
                             that a local could live in */
    bool can_inline;     /* small enough: a call of this function is made in
                            the caller as it is read */
    long inline_cost;    /* what the body costs where it is made */
    bool inline_shape;   /* of what is made inline: scalars in and out, no
                            __asm__ and no va_list */
    bool make_once;      /* one call is left to it, and it is made there */
    long ncalls;         /* the calls of it left in the file, once it was
                            read whole */
    long nrefs;          /* the places its name is in, those calls too */
    bool is_ret_marker;  /* the local a function made inline is returned
                            through: of no frame, the same one where the body
                            is made again */
    bool was_inlined;    /* a call of this function was made in a caller */
    bool inlined_away;   /* a static function no call is left to, nor any
                            address: nothing of it is written */
};

struct Reloc {
    int   offset;         /* byte offset within init_data */
    Obj  *target;         /* referenced global (or function) */
    int64_t addend;
    int   rtype;          /* R_AARCH64_ABS64 or R_AARCH64_PREL32 */
    Reloc *next;
};

struct Initializer {
    Type *ty;
    Token *tok;
    bool is_flexible;
    Node *expr;
    Initializer **children;
};

struct InitDesg {
    InitDesg *next;
    Member *member;
    int idx;
};

/* scopes */
struct VarScope {
    char *name;
    Obj *var;
    Type *type_def;    /* typedef */
    Type *enum_ty;
    int64_t enum_val;
    Type *tag;         /* struct/union/enum tags */
    struct VarScope *bucket_next;
};

typedef struct VarScope VarScope;

struct Scope {
    struct Scope *next;
    VarScope *tab[64];
};

typedef struct Scope Scope;

#define SYM_BUCKETS 64

static unsigned sym_hash(char *s) {
    unsigned h = 5381U;
    while (*s) {
        h = h * 33U + (unsigned char)*s;
        s++;
    }
    return h;
}

/* the token just consumed by declarator() */
static Token *last_ident_tok;

/* parser state */
static Token *tok;              /* current token */
static Obj *locals;             /* current function locals (reversed) */
static Obj *all_globals;        /* every Obj, declaration order (tail kept) */
static Obj *globals_tail;
static Scope *scope_chain;
static Obj *cur_fn;
static Node *cur_switch;
static int str_lit_count;
static int anon_count;
static int label_count;
static int fn_count;

struct GotoRef {
    char *name;
    Node *node;        /* ND_GOTO */
    struct GotoRef *next;
};

struct LabelDef {
    char *name;
    Node *node;        /* ND_LABEL */
    struct LabelDef *next;
};

static struct GotoRef *gotos;
static struct LabelDef *labels;
static int cur_fn_uid;

static int align_to(int n, int a) {
    return (n + a - 1) / a * a;
}

static void error_tok(Token *t, char *msg) {
    error(t->file, t->line, msg);
}

static Node *new_node(enum NodeKind kind, Token *t) {
    Node *n = (Node *)xcalloc(1, sizeof(Node));
    n->kind = kind;
    n->tok = t;
    return n;
}

static Node *new_binary(enum NodeKind kind, Node *lhs, Node *rhs, Token *t) {
    Node *n = new_node(kind, t);
    n->lhs = lhs;
    n->rhs = rhs;
    return n;
}

static Node *new_unary(enum NodeKind kind, Node *expr, Token *t) {
    return new_binary(kind, expr, NULL, t);
}

static Node *new_num(int64_t v, Token *t) {
    Node *n = new_node(ND_NUM, t);
    n->val = v;
    n->ty = ty_int;
    return n;
}

static Node *new_cast(Node *expr, Type *ty) {
    /* A struct or a union cast to another type would be read as something
     * it is not.  Every place a scalar is looked for comes through here: a
     * condition, an operand of an arithmetic operation, a scalar parameter,
     * a return, an assignment.  Cast to void it is let go of, as C lets it. */
    if (is_struct_type(expr->ty) && ty->kind != TY_VOID &&
        !is_compatible(expr->ty, ty)) {
        error_tok(expr->tok, strcat2(strcat2(type_name(expr->ty), " given where "),
                                     strcat2(type_name(ty), " is required")));
    }
    if (expr->ty == ty) {
        return expr;
    }
    /* Between integer types of the same size and signedness (rank int or
     * above) the value does not change.  Pointer casts do change nothing
     * in the value either, but the node must carry the new type: it decides
     * the element size of later pointer arithmetic. */
    if (is_integer(ty) && is_integer(expr->ty) && ty->size == expr->ty->size &&
        ty->size >= 4 && ty->is_unsigned == expr->ty->is_unsigned) {
        return expr;
    }
    Node *n = new_node(ND_CAST, expr->tok);
    n->lhs = expr;
    n->ty = ty;
    return n;
}

static char *new_unique_name(char *prefix) {
    anon_count++;
    return strcat2(prefix, i2s((long)anon_count));
}

static void enter_scope(void) {
    Scope *sc = (Scope *)xcalloc(1, sizeof(Scope));
    sc->next = scope_chain;
    scope_chain = sc;
}

static void leave_scope(void) {
    scope_chain = scope_chain->next;
}

/* find the newest entry with `field` set for `name`, walking all scopes
 * and every same-name entry (tags and typedefs live in separate namespaces
 * that may share a name, e.g. "typedef struct Token Token") */
static VarScope *find_scoped(char *name, int field) {
    for (Scope *sc = scope_chain; sc; sc = sc->next) {
        unsigned b = sym_hash(name) % SYM_BUCKETS;
        VarScope *vs = sc->tab[b];
        while (vs) {
            if (strcmp(vs->name, name) == 0) {
                if (field == 0 && vs->var) {
                    return vs;
                }
                if (field == 1 && vs->type_def) {
                    return vs;
                }
                if (field == 2 && vs->tag) {
                    return vs;
                }
                if (field == 3 && vs->enum_ty) {
                    return vs;
                }
            }
            vs = vs->bucket_next;
        }
    }
    return NULL;
}

static VarScope *find_var(char *name) {
    VarScope *vs = find_scoped(name, 0);
    if (!vs) {
        /* fall back to any entry so typedef-only names still resolve */
        for (Scope *sc = scope_chain; sc; sc = sc->next) {
            unsigned b = sym_hash(name) % SYM_BUCKETS;
            VarScope *vs2 = sc->tab[b];
            while (vs2) {
                if (strcmp(vs2->name, name) == 0) {
                    return vs2;
                }
                vs2 = vs2->bucket_next;
            }
        }
    }
    return vs;
}

static Type *find_typedef(char *name) {
    VarScope *vs = find_scoped(name, 1);
    if (vs) {
        return vs->type_def;
    }
    return NULL;
}

static Type *find_tag(char *name) {
    VarScope *vs = find_scoped(name, 2);
    if (vs) {
        return vs->tag;
    }
    return NULL;
}

static void push_scope(char *name) {
    Scope *sc = scope_chain;
    unsigned b = sym_hash(name) % SYM_BUCKETS;
    /* duplicate in the same scope shadows silently except identical var */
    VarScope *vs = (VarScope *)xcalloc(1, sizeof(VarScope));
    vs->name = name;
    vs->bucket_next = sc->tab[b];
    sc->tab[b] = vs;
}

/* get the just-pushed VarScope of a name in the current scope */
static VarScope *top_scope_var(char *name) {
    Scope *sc = scope_chain;
    unsigned b = sym_hash(name) % SYM_BUCKETS;
    return sc->tab[b];
}

static void set_var(Obj *var) {
    VarScope *vs = top_scope_var(var->name);
    vs->var = var;
}

static void set_tag(Type *ty) {
    if (!ty->tag) {
        return;
    }
    VarScope *vs = top_scope_var(ty->tag);
    vs->tag = ty;
}

/* ---- object creation ---- */

static Obj *new_var(char *name, Type *ty, bool is_local) {
    Obj *v = (Obj *)xcalloc(1, sizeof(Obj));
    v->name = name;
    v->ty = ty;
    v->is_local = is_local;
    v->align = ty->align;
    v->sym_idx = -1;
    v->reg = -1;
    if (!is_local) {
        if (globals_tail) {
            globals_tail->next = v;
        } else {
            all_globals = v;
        }
        globals_tail = v;
    }
    return v;
}

static int locals_total;

/* A local's place in the frame, [x29 + offset], after the ones laid out
 * before it; the offsets start above the saved fp/lr */
static void place_in_frame(Obj *v) {
    Type *ty = v->ty;
    locals_total = align_to(locals_total, ty->align ? ty->align : 1);
    v->offset = locals_total;
    locals_total += ty->size;
    if ((ty->kind == TY_STRUCT || ty->kind == TY_UNION) && ty->size < 8) {
        /* a struct parameter is filled in through a pointer kept in its slot */
        locals_total += 8 - ty->size;
    }
}

static Obj *create_lvar(char *name, Type *ty) {
    Obj *v = new_var(name, ty, true);
    v->is_volatile = ty->is_volatile;
    place_in_frame(v);
    v->next = locals;
    locals = v;
    push_scope(name);
    set_var(v);
    return v;
}

static Obj *create_gvar(char *name, Type *ty) {
    Obj *v = new_var(name, ty, false);
    v->is_definition = true;
    v->sec = SEC_BSS;
    push_scope(name);
    set_var(v);
    return v;
}

static Obj *create_func(char *name, Type *ty) {
    Obj *v = new_var(name, ty, false);
    v->is_function = true;
    v->is_definition = false;
    v->sec = SEC_TEXT;
    push_scope(name);
    VarScope *vs = top_scope_var(name);
    vs->var = v;
    return v;
}

static Obj *find_string_lit(char *data, int cnt) {
    /* dedupe string literals for determinism (first occurrence wins) */
    for (Obj *g = all_globals; g; g = g->next) {
        if (g->is_string_lit && g->init_size == cnt + 1 &&
            memcmp(g->init_data, data, (size_t)cnt) == 0) {
            return g;
        }
    }
    return NULL;
}

/* ================= type parsing (declarators) ================= */

static bool is_typename(Token *t);

static Type *struct_decl(Token **rest, Token *t, bool is_union);
static Type *enum_spec(Token **rest, Token *t);
static Type *func_params(Token **rest, Type *ty, Token *t);
static Type *declarator(Token **rest, Type *ty);
static Type *declarator_core(Token **rest, Type *ty, Token **name_out);
static Type *type_suffix(Token **rest, Type *ty);
static Type *pointers(Token **rest, Type *ty);
static Type *abstract_declarator(Token **rest, Type *ty);

/* set while the parameter list of a function definition is parsed, so that
 * the parameters become its local variables */
static bool registering_params;
static Node *stmt(Token **rest, Token *t);
static Node *compound_stmt(Token **rest, Token *start);
static Node *expr(Token **rest, Token *t);
static Node *assign(Token **rest, Token *t);
static Node *conditional(Token **rest, Token *t);
static Node *logor(Token **rest, Token *t);
static Node *logand(Token **rest, Token *t);
static Node *bitor_(Token **rest, Token *t);
static Node *bitxor(Token **rest, Token *t);
static Node *bitand_(Token **rest, Token *t);
static Node *equality(Token **rest, Token *t);
static Node *relational(Token **rest, Token *t);
static Node *shift(Token **rest, Token *t);
static Node *add(Token **rest, Token *t);
static Node *cast_expr(Token **rest, Token *t);
static Node *new_add(Node *lhs, Node *rhs, Token *t);
static Node *new_sub(Node *lhs, Node *rhs, Token *t);
static Node *new_cast(Node *expr, Type *ty);
static Node *deref(Node *n);
static Node *to_assign(Node *lhs, Node *rhs, Token *t, int akind);
static Node *primary(Token **rest, Token *t);
static Node *unary(Token **rest, Token *t);
static Node *mul(Token **rest, Token *t);
static Node *postfix(Token **rest, Token *t);
static Node *funcall(Token **rest, Token *t, Node *fn);
static Node *struct_arg_copy(Node *arg);
static Initializer *initializer(Token **rest, Token *t, Type *ty, InitDesg *desg);
static Node *constant_expr(Token **rest, Token *t);
static int64_t const_eval(Node *node);

/* ---- __attribute__((...)) ---- */

struct Attrs {
    bool packed;
    bool noreturn;
    int  align;      /* aligned(N), 16 for a bare "aligned"; 0 = none */
};

/* what the attributes among the specifiers of the declaration being parsed
 * apply to: the function or variable the declarator names */
static struct Attrs decl_attrs;

static bool is_attribute(Token *t);
static void parse_attributes(Token **rest, Token *t, struct Attrs *a);

static bool is_keyword(Token *t, char *s) {
    return t->kind == TK_IDENT && strcmp(t->str, s) == 0;
}

static bool is_typename(Token *t) {
    static const char *const kw[] = {
        "void", "_Bool", "char", "short", "int", "long", "struct", "union",
        "enum", "typedef", "static", "extern", "inline", "const", "volatile",
        "restrict", "register", "auto", "signed", "unsigned", "_Noreturn",
        NULL
    };
    for (int i = 0; kw[i]; i++) {
        if (is_keyword(t, (char *)kw[i])) {
            return true;
        }
    }
    return t->kind == TK_IDENT && find_typedef(t->str) != NULL;
}

/* basetype: consumes specifier/qualifier keywords, returns the type */
static Type *basetype(Token **rest, Token *t) {
    int nsigned = 0;
    int nunsigned = 0;
    int nchar = 0;
    int nshort = 0;
    int nint = 0;
    int nlong = 0;
    int nvoid = 0;
    int nbool = 0;
    bool vol = false;
    Type *user = NULL;

    while (is_typename(t) || is_attribute(t)) {
        if (is_attribute(t)) {
            parse_attributes(&t, t, &decl_attrs);
            continue;
        }
        if (is_keyword(t, "void")) { nvoid++; t = t->next; continue; }
        if (is_keyword(t, "_Bool")) { nbool++; t = t->next; continue; }
        if (is_keyword(t, "char")) { nchar++; t = t->next; continue; }
        if (is_keyword(t, "short")) { nshort++; t = t->next; continue; }
        if (is_keyword(t, "int")) { nint++; t = t->next; continue; }
        if (is_keyword(t, "long")) { nlong++; t = t->next; continue; }
        if (is_keyword(t, "signed")) { nsigned++; t = t->next; continue; }
        if (is_keyword(t, "unsigned")) { nunsigned++; t = t->next; continue; }
        if (is_keyword(t, "typedef") || is_keyword(t, "static") ||
            is_keyword(t, "extern") || is_keyword(t, "inline") ||
            is_keyword(t, "const") || is_keyword(t, "volatile") ||
            is_keyword(t, "restrict") || is_keyword(t, "register") ||
            is_keyword(t, "auto") || is_keyword(t, "_Noreturn")) {
            vol = vol || is_keyword(t, "volatile");
            t = t->next;
            continue;
        }
        if (is_keyword(t, "struct") || is_keyword(t, "union")) {
            if (user) {
                error_tok(t, "unexpected type specifier");
            }
            user = struct_decl(&t, t, is_keyword(t, "union"));
            continue;
        }
        if (is_keyword(t, "enum")) {
            if (user) {
                error_tok(t, "unexpected type specifier");
            }
            user = enum_spec(&t, t);
            continue;
        }
        /* typedef name */
        Type *td = find_typedef(t->str);
        if (!td) {
            break;
        }
        if (user || nvoid || nbool || nchar || nshort || nint || nlong ||
            nsigned || nunsigned) {
            break;
        }
        user = td;
        t = t->next;
    }

    *rest = t;

    Type *ty;
    if (user) {
        ty = user;
    } else if (nvoid) {
        ty = ty_void;
    } else if (nbool) {
        ty = ty_bool;
    } else if (nchar) {
        ty = nunsigned ? ty_uchar : nsigned ? ty_schar : ty_char;
    } else if (nshort) {
        ty = nunsigned ? ty_ushort : ty_short;
    } else if (nlong) {
        ty = nunsigned ? ty_ulong : ty_long;
    } else if (nunsigned) {
        ty = ty_uint;
    } else {
        ty = ty_int;
    }
    /* volatile says of a variable that every access is to its memory: it is
     * kept on the type, as the one thing that reads it is the choice of a
     * register for a local */
    if (vol && is_integer(ty)) {
        ty = copy_type(ty);
        ty->is_volatile = true;
    }
    return ty;
}

/* ---- small token cursor helpers ---- */

static bool consume_tok_is(Token *t, char *s) {
    return equal_tok(t, s);
}

static void expect_tok(Token **rest, char *s) {
    if (!equal_tok(*rest, s)) {
        error((*rest)->file, (*rest)->line,
              strcat2(strcat2("expected '", strcat2(s, "'")),
                      strcat2(" near '", strcat2(xstrndup((*rest)->loc,
                                                            (size_t)(*rest)->slen),
                                 "'"))));
    }
    *rest = (*rest)->next;
}

/* ---- __attribute__ ---- */

static bool is_attribute(Token *t) {
    return t->kind == TK_IDENT && equal_tok(t->next, "(") &&
           (equal_ident(t, "__attribute__") || equal_ident(t, "__attribute"));
}

/* skip a balanced "(...)" that t points at */
static Token *skip_parens(Token *t) {
    int depth = 0;
    for (; t->kind != TK_EOF; t = t->next) {
        if (equal_tok(t, "(")) {
            depth++;
        } else if (equal_tok(t, ")")) {
            depth--;
            if (depth == 0) {
                return t->next;
            }
        }
    }
    error_tok(t, "unbalanced '('");
    return NULL;
}

/* Zero or more __attribute__((...)) clauses.  packed, aligned([N]) and
 * noreturn mean what GCC gives them.  A few that change no code are
 * accepted, and any other is an error rather than dropped: a wire-format
 * structure that is silently not packed is a bug that only shows at run
 * time. */
static void parse_attributes(Token **rest, Token *t, struct Attrs *a) {
    while (is_attribute(t)) {
        t = t->next->next->next; /* past __attribute__ ( ( */
        for (;;) {
            if (t->kind != TK_IDENT) {
                error_tok(t, "expected an attribute name");
            }
            char *name = t->str;
            Token *name_tok = t;
            t = t->next;
            if (strcmp(name, "packed") == 0) {
                a->packed = true;
            } else if (strcmp(name, "noreturn") == 0) {
                a->noreturn = true;
            } else if (strcmp(name, "aligned") == 0) {
                /* without an argument: the largest alignment, 16 here */
                int n = 16;
                if (equal_tok(t, "(")) {
                    Token *t2 = t->next;
                    Node *e = constant_expr(&t2, t2);
                    int64_t v = const_eval(e);
                    expect_tok(&t2, ")");
                    t = t2;
                    if (v <= 0 || (v & (v - 1)) != 0) {
                        error_tok(name_tok, "alignment must be a power of two");
                    }
                    n = (int)v;
                }
                if (n > a->align) {
                    a->align = n;
                }
            } else if (strcmp(name, "unused") == 0 || strcmp(name, "used") == 0 ||
                       strcmp(name, "warn_unused_result") == 0 ||
                       strcmp(name, "always_inline") == 0 ||
                       strcmp(name, "fallthrough") == 0 ||
                       strcmp(name, "deprecated") == 0 ||
                       strcmp(name, "format") == 0) {
                /* no effect on the code mcc generates */
            } else {
                error_tok(name_tok,
                          strcat2("attribute '", strcat2(name, "' is not supported")));
            }
            if (equal_tok(t, "(")) {
                t = skip_parens(t);
            }
            if (!consume_tok_is(t, ",")) {
                break;
            }
            t = t->next;
        }
        expect_tok(&t, ")");
        expect_tok(&t, ")");
    }
    *rest = t;
}

/* ---- struct/union/enum declarations ---- */

/* Members one after another with no gaps when the structure is packed
 * (a member's own alignment attribute still counts), the structure's
 * alignment never below its members' and raised by aligned(N); the size a
 * multiple of the alignment. */
static void finish_struct_layout(Type *ty, Member *mem, bool is_union,
                                 struct Attrs *a) {
    ty->members = mem;
    bool packed = a ? a->packed : false;
    int extra = a ? a->align : 0;
    if (is_union) {
        int mx = 0;
        int mxalign = 1;
        for (Member *m = mem; m; m = m->next) {
            m->offset = 0;
            if (m->ty->size > mx) {
                mx = m->ty->size;
            }
            int al = m->align > 0 ? m->align : (packed ? 1 : m->ty->align);
            if (al > mxalign) {
                mxalign = al;
            }
        }
        ty->align = mxalign > extra ? mxalign : extra;
        ty->size = align_to(mx, ty->align);
    } else {
        int offset = 0;
        int maxalign = 1;
        for (Member *m = mem; m; m = m->next) {
            int al = m->align > 0 ? m->align : (packed ? 1 : m->ty->align);
            offset = align_to(offset, al);
            m->offset = offset;
            offset += m->ty->size;
            if (al > maxalign) {
                maxalign = al;
            }
        }
        ty->align = maxalign > extra ? maxalign : extra;
        ty->size = align_to(offset, ty->align);
    }
    ty->is_complete = true;
}

static Member *struct_members(Token **rest, Token *t) {
    Member head;
    Member *cur = &head;
    head.next = NULL;
    int idx = 0;

    while (!consume_tok_is(t, "}")) {
        if (t->kind == TK_EOF) {
            error_tok(t, "unterminated struct body");
        }
        if (!is_typename(t)) {
            error_tok(t, "expected a type in struct body");
        }
        Type *base = basetype(&t, t);
        if (consume_tok_is(t, ";")) {
            /* "struct X { struct Y; }" anonymous member: not supported */
            error_tok(t, "anonymous struct members are not supported");
        }
        for (;;) {
            Token *name_tok = NULL;
            Type *ty = declarator(&t, base);
            if (!last_ident_tok) {
                error_tok(t, "struct member name expected");
            }
            name_tok = last_ident_tok;
            struct Attrs mattrs;
            memset(&mattrs, 0, sizeof(mattrs));
            parse_attributes(&t, t, &mattrs);
            if (consume_tok_is(t, ":")) {
                error_tok(t, "bit-fields are not supported");
            }
            if (ty->kind == TY_FUNC) {
                error_tok(name_tok, "function members are not supported");
            }
            if ((ty->kind == TY_STRUCT || ty->kind == TY_UNION ||
                 ty->kind == TY_ENUM) && !ty->is_complete) {
                error_tok(name_tok,
                          strcat2("member has incomplete type '", strcat2(type_name(ty), "'")));
            }
            Member *m = (Member *)xcalloc(1, sizeof(Member));
            m->ty = ty;
            m->name = name_tok->str;
            m->idx = idx++;
            /* aligned(N) on a member can only raise its alignment */
            if (mattrs.packed) {
                m->align = 1;
            } else if (mattrs.align > m->ty->align) {
                m->align = mattrs.align;
            }
            cur->next = m;
            cur = m;
            if (consume_tok_is(t, ",")) {
                t = t->next;
                continue;
            }
            break;
        }
        expect_tok(&t, ";");
    }
    *rest = t->next;
    return head.next;
}

/* t points at struct/union keyword */
static Type *struct_decl(Token **rest, Token *t, bool is_union) {
    Token *after_kw = t->next;
    /* attributes at the keyword or after the body belong to the type */
    struct Attrs attrs;
    memset(&attrs, 0, sizeof(attrs));
    if (is_attribute(after_kw)) {
        parse_attributes(&after_kw, after_kw, &attrs);
    }

    if (consume_tok_is(after_kw, "{")) {
        /* anonymous struct/union definition */
        Type *ty = new_type(is_union ? TY_UNION : TY_STRUCT, 0, 1);
        Member *mem = struct_members(&t, after_kw->next);
        parse_attributes(&t, t, &attrs);
        finish_struct_layout(ty, mem, is_union, &attrs);
        *rest = t;
        return ty;
    }

    if (after_kw->kind == TK_IDENT) {
        Token *name_tok = after_kw;
        if (consume_tok_is(name_tok->next, "{")) {
            /* named definition: struct name { ... } */
            Type *ty = NULL;
            Scope *sc = scope_chain;
            unsigned b = sym_hash(name_tok->str) % SYM_BUCKETS;
            for (VarScope *vs = sc->tab[b]; vs; vs = vs->bucket_next) {
                if (vs->tag && strcmp(vs->name, name_tok->str) == 0) {
                    ty = vs->tag;
                    break;
                }
            }
            if (!ty) {
                ty = new_type(is_union ? TY_UNION : TY_STRUCT, 0, 1);
                ty->tag = name_tok->str;
                push_scope(name_tok->str);
                set_tag(ty);
            }
            Member *mem = struct_members(&t, name_tok->next->next);
            parse_attributes(&t, t, &attrs);
            finish_struct_layout(ty, mem, is_union, &attrs);
            *rest = t;
            return ty;
        }
        /* reference (possibly a forward declaration) */
        Type *ty = find_tag(name_tok->str);
        if (!ty) {
            ty = new_type(is_union ? TY_UNION : TY_STRUCT, 0, 1);
            ty->tag = name_tok->str;
            ty->is_complete = false;
            push_scope(name_tok->str);
            set_tag(ty);
        }
        *rest = name_tok->next;
        return ty;
    }

    error_tok(after_kw, "expected a struct tag or '{'");
    return ty_void;
}

/* parse one enumerator body; ty receives the enumerator constants */
static Token *enum_body(Token *t, Type *ty) {
    int64_t val = 0;
    for (;;) {
        if (t->kind == TK_EOF) {
            error_tok(t, "unterminated enum body");
        }
        if (consume_tok_is(t, "}")) {
            break;
        }
        if (t->kind != TK_IDENT) {
            error_tok(t, "expected an enumerator name");
        }
        Token *ename = t;
        t = t->next;
        if (consume_tok_is(t, "=")) {
            t = t->next;
            Node *e = constant_expr(&t, t);
            val = const_eval(e);
        }
        push_scope(ename->str);
        VarScope *vs = top_scope_var(ename->str);
        vs->enum_ty = ty;
        vs->enum_val = val;
        val++;
        if (consume_tok_is(t, ",")) {
            t = t->next;
            continue;
        }
        break;
    }
    expect_tok(&t, "}");
    ty->is_complete = true;
    return t;
}

/* t points at "enum" */
static Type *enum_spec(Token **rest, Token *t) {
    Token *after_kw = t->next;

    if (consume_tok_is(after_kw, "{")) {
        /* anonymous enum */
        Type *ty = enum_type();
        *rest = enum_body(after_kw->next, ty);
        return ty;
    }

    if (after_kw->kind == TK_IDENT) {
        if (consume_tok_is(after_kw->next, "{")) {
            /* named definition: enum Kind { ... } */
            Type *ty = find_tag(after_kw->str);
            if (!ty) {
                ty = enum_type();
                ty->tag = after_kw->str;
                push_scope(after_kw->str);
                set_tag(ty);
            }
            *rest = enum_body(after_kw->next->next, ty);
            return ty;
        }
        /* reference */
        Type *ty = find_tag(after_kw->str);
        if (!ty) {
            ty = enum_type();
            ty->tag = after_kw->str;
            ty->is_complete = false;
            push_scope(after_kw->str);
            set_tag(ty);
        }
        *rest = after_kw->next;
        return ty;
    }

    error_tok(after_kw, "expected an enum tag or '{'");
    return ty_void;
}

/* ---- declarators (cursor-passing) ---- */

static Type *pointers(Token **rest, Type *ty) {
    while (equal_tok(*rest, "*")) {
        *rest = (*rest)->next;
        bool vol = false;
        while (is_keyword(*rest, "const") || is_keyword(*rest, "volatile") ||
               is_keyword(*rest, "restrict") || is_keyword(*rest, "__restrict") ||
               is_keyword(*rest, "__restrict__")) {
            vol = vol || is_keyword(*rest, "volatile");
            *rest = (*rest)->next;
        }
        ty = pointer_to(ty);
        ty->is_volatile = vol;
    }
    return ty;
}

static Type *type_suffix(Token **rest, Type *ty) {
    if (equal_tok(*rest, "(")) {
        Type *f = func_type(ty);
        return func_params(rest, f, (*rest)->next);
    }
    if (equal_tok(*rest, "[")) {
        Token *t = (*rest)->next;
        Node *len = NULL;
        bool have_len = false;
        if (!equal_tok(t, "]")) {
            len = constant_expr(&t, t);
            have_len = true;
        }
        expect_tok(&t, "]");
        Type *elem = type_suffix(&t, ty); /* multi-dimensional [N][M] */
        if (have_len) {
            int64_t n = const_eval(len);
            if (n < 0) {
                error((*rest)->file, (*rest)->line, "negative array size");
            }
            *rest = t;
            return array_of(elem, (int)n);
        }
        *rest = t;
        return array_of(elem, -1);
    }
    return ty;
}

/* '(' at the centre of a declarator opens a "(*name)" group unless it is a
 * parameter list: "(void)", "(int)" or "(...)" */
static bool is_declarator_group(Token *lp) {
    return !equal_tok(lp->next, "...") && !is_typename(lp->next);
}

static Token *find_matching_paren(Token *lp) {
    int depth = 0;
    for (Token *t = lp; t && t->kind != TK_EOF; t = t->next) {
        if (equal_tok(t, "(")) {
            depth++;
        } else if (equal_tok(t, ")")) {
            depth--;
            if (depth == 0) {
                return t;
            }
        }
    }
    return NULL;
}

/* ---- declarators ----
 *
 *     declarator = "*"* ( "(" declarator ")" | ident ) type-suffix
 *
 * The suffix after a "(*name)(...)" group belongs to the inner declarator
 * and the stars in front of the parentheses apply to its result, so
 * "T (*name)(args)" is a pointer to a function.  Without the identifier the
 * declarator is abstract (casts, sizeof).
 */
static Type *declarator_core(Token **rest, Type *ty, Token **name_out) {
    Token *stars = *rest;
    ty = pointers(rest, ty);

    if (equal_tok(*rest, "(") && is_declarator_group(*rest)) {
        Token *lp = *rest;
        Token *inner = lp->next;
        Token *rp = find_matching_paren(lp);
        if (!rp) {
            error(lp->file, lp->line, "unbalanced '(' in declarator");
        }
        /* the type the suffix applies to, and the stars to re-apply after it */
        Type *base = ty;
        int nstars = 0;
        for (Token *t = stars; t != lp; t = t->next) {
            if (equal_tok(t, "*")) {
                base = base->base;
                nstars++;
            }
        }
        Token *after = rp->next;
        bool saved_reg = registering_params;
        registering_params = false; /* these parameters belong to a pointer target */
        Type *res = type_suffix(&after, base);
        registering_params = saved_reg;
        if (inner != rp) {
            Token *t = inner;
            res = declarator_core(&t, res, name_out);
        } else {
            *name_out = NULL;
        }
        for (int i = 0; i < nstars; i++) {
            res = pointer_to(res);
        }
        *rest = after;
        return res;
    }

    if ((*rest)->kind == TK_IDENT) {
        *name_out = *rest;
        *rest = (*rest)->next;
    } else {
        *name_out = NULL;
    }
    return type_suffix(rest, ty);
}

static Type *declarator(Token **rest, Type *ty) {
    return declarator_core(rest, ty, &last_ident_tok);
}

/* A parameter's own declarator: nothing inside it declares a local (the
 * parameters of a function-typed parameter "int g(int)" belong to g). */
static Type *declarator_param(Token **rest, Type *ty, Token **name_out) {
    bool saved = registering_params;
    registering_params = false;
    Type *p = declarator_core(rest, ty, name_out);
    registering_params = saved;
    return p;
}

static Type *abstract_declarator(Token **rest, Type *ty) {
    Token *name;
    return declarator_core(rest, ty, &name);
}

/* ---- function parameter lists ---- */

static Type *func_params(Token **rest, Type *ty, Token *t) {
    if (equal_tok(t, ")")) {
        /* unprototyped () */
        *rest = t->next;
        return ty;
    }
    if (equal_tok(t, "void") && equal_tok(t->next, ")")) {
        *rest = t->next->next;
        ty->has_proto = true;
        return ty;
    }

    Type **params = NULL;
    int nparams = 0;
    int cap = 0;
    bool varargs = false;
    bool has_proto = false;
    Obj *pargs[32];
    int npargs = 0;

    for (;;) {
        if (equal_tok(t, "...")) {
            varargs = true;
            t = t->next;
            expect_tok(&t, ")");
            break;
        }
        if (!is_typename(t)) {
            error_tok(t, "expected a parameter type");
        }
        Type *base = basetype(&t, t);
        Token *name_tok = NULL;
        Type *p = declarator_param(&t, base, &name_tok);
        has_proto = true;
        if (p->kind == TY_VOID) {
            error_tok(t, "parameter cannot be void");
        }
        if (nparams >= cap) {
            cap = cap ? cap * 2 : 8;
            params = (Type **)xrealloc(params, sizeof(Type *) * (size_t)cap);
        }
        /* array and function parameters decay to pointers */
        Type *decayd = p->kind == TY_ARRAY ? pointer_to(p->base)
                      : p->kind == TY_FUNC ? pointer_to(p) : p;
        params[nparams++] = decayd;

        if (registering_params) {
            if (npargs >= 32) {
                error_tok(t, "more than 32 parameters are not supported");
            }
            char *pname = name_tok ? name_tok->str
                                   : new_unique_name((char *)"__param");
            Obj *v = create_lvar(pname, decayd);
            pargs[npargs++] = v;
        }
        if (equal_tok(t, ",")) {
            t = t->next;
            continue;
        }
        expect_tok(&t, ")");
        break;
    }

    ty->params = params;
    ty->nparams = nparams;
    ty->is_varargs = varargs;
    ty->has_proto = has_proto;
    if (registering_params && cur_fn) {
        for (int i = 0; i < npargs && i < 32; i++) {
            cur_fn->pargs[i] = pargs[i];
        }
        cur_fn->npargs = npargs;
    }
    *rest = t;
    return ty;
}

/* ================= initializers ================= */

static Initializer *new_initializer(Type *ty, bool is_flexible) {
    Initializer *init = (Initializer *)xcalloc(1, sizeof(Initializer));
    init->ty = ty;
    init->is_flexible = is_flexible;

    if (ty->kind == TY_ARRAY) {
        if (is_flexible && ty->array_len < 0) {
            return init;
        }
        int n = ty->array_len < 0 ? 0 : ty->array_len;
        init->children = (Initializer **)xcalloc((size_t)(n ? n : 1),
                                                 sizeof(Initializer *));
        for (int i = 0; i < n; i++) {
            init->children[i] = new_initializer(ty->base, false);
        }
        return init;
    }
    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
        int n = 0;
        for (Member *m = ty->members; m; m = m->next) {
            n++;
        }
        init->children = (Initializer **)xcalloc((size_t)(n ? n : 1),
                                                 sizeof(Initializer *));
        int i = 0;
        for (Member *m = ty->members; m; m = m->next) {
            init->children[i++] = new_initializer(m->ty, false);
        }
        return init;
    }
    return init;
}

/* skip one initializer element (an assignment-expression or a braced group) */
static Token *skip_excess_element(Token *t) {
    if (equal_tok(t, "{")) {
        t = t->next;
        while (!equal_tok(t, "}")) {
            if (t->kind == TK_EOF) {
                error_tok(t, "unterminated initializer");
            }
            t = skip_excess_element(t);
            if (equal_tok(t, ",")) {
                t = t->next;
            }
        }
        return t->next;
    }
    Token *t2 = t;
    assign(&t2, t);
    return t2;
}

/* count braced array elements (supports [n] designations) */
static int count_init_elements(Token *t) {
    int i = 0;
    for (;;) {
        if (t->kind == TK_EOF) {
            error_tok(t, "unterminated initializer");
        }
        if (equal_tok(t, "}")) {
            return i;
        }
        if (equal_tok(t, "[")) {
            Token *t2 = t->next;
            Node *e = constant_expr(&t2, t2);
            int64_t n = const_eval(e);
            expect_tok(&t2, "]");
            expect_tok(&t2, "=");
            if (n < 0) {
                error_tok(t, "negative array designator");
            }
            i = (int)n + 1;
            t = t2;
            continue;
        }
        t = skip_excess_element(t);
        i++;
        if (equal_tok(t, ",")) {
            t = t->next;
            continue;
        }
        if (!equal_tok(t, "}")) {
            error_tok(t, "expected ',' or '}' in initializer");
        }
    }
}

static void initializer2(Token **rest, Token *t, Initializer *init,
                         InitDesg *desg);
static void init_element(Token **rest, Token *t, Initializer *init,
                         InitDesg *desg);
static bool init_has_expr(Initializer *init);
static int union_init_member(Type *ty, Initializer *init);

static Initializer *initializer(Token **rest, Token *t, Type *ty,
                                InitDesg *desg) {
    bool flex = ty->kind == TY_ARRAY && ty->array_len < 0;
    Initializer *init = new_initializer(ty, flex);
    initializer2(rest, t, init, desg);
    return init;
}

static Member *member_at_index(Type *ty, int idx) {
    int i = 0;
    for (Member *m = ty->members; m; m = m->next) {
        if (i == idx) {
            return m;
        }
        i++;
    }
    return NULL;
}

static void array_initializer1(Token **rest, Token *t, Initializer *init,
                               InitDesg *desg) {
    Token *t2 = t->next; /* first token inside '{' */

    if (init->is_flexible) {
        int n = count_init_elements(t2);
        Type *ty = array_of(init->ty->base, n);
        init->ty = ty;
        init->is_flexible = false;
        init->children = (Initializer **)xcalloc((size_t)(n ? n : 1),
                                                 sizeof(Initializer *));
        for (int i = 0; i < n; i++) {
            init->children[i] = new_initializer(ty->base, false);
        }
    }

    int i = 0;
    for (;;) {
        if (t2->kind == TK_EOF) {
            error_tok(t2, "unterminated array initializer");
        }
        if (equal_tok(t2, "}")) {
            break;
        }
        if (equal_tok(t2, "[")) {
            Token *t3 = t2->next;
            Node *e = constant_expr(&t3, t3);
            int64_t n = const_eval(e);
            expect_tok(&t3, "]");
            expect_tok(&t3, "=");
            if (init->ty->array_len >= 0 && n >= init->ty->array_len) {
                error_tok(t2, "array designator index out of range");
            }
            InitDesg desg2;
            desg2.next = desg;
            desg2.member = NULL;
            desg2.idx = (int)n;
            initializer2(&t3, t3, init->children[n], &desg2);
            t2 = t3;
        } else {
            if (init->ty->array_len >= 0 && i >= init->ty->array_len) {
                t2 = skip_excess_element(t2);
            } else {
                InitDesg desg2;
                desg2.next = desg;
                desg2.member = NULL;
                desg2.idx = i;
                init_element(&t2, t2, init->children[i], &desg2);
            }
            i++;
        }
        if (equal_tok(t2, ",")) {
            t2 = t2->next;
            continue;
        }
        break;
    }
    expect_tok(&t2, "}");
    *rest = t2;
}

static void struct_initializer1(Token **rest, Token *t, Initializer *init,
                                Type *ty, InitDesg *desg) {
    Token *t2 = t->next; /* inside '{' */
    int nmem = 0;
    for (Member *m = ty->members; m; m = m->next) {
        nmem++;
    }
    int i = 0;
    for (;;) {
        if (t2->kind == TK_EOF) {
            error_tok(t2, "unterminated struct initializer");
        }
        if (equal_tok(t2, "}")) {
            break;
        }
        if (equal_tok(t2, ".")) {
            Token *t3 = t2->next;
            if (t3->kind != TK_IDENT) {
                error_tok(t3, "expected a member name");
            }
            Member *m = find_member(ty, t3->str);
            if (!m) {
                error_tok(t3, strcat2("no member '", strcat2(t3->str, "'")));
            }
            i = m->idx;
            t2 = t3->next;
            expect_tok(&t2, "=");
        }
        if (i < nmem) {
            InitDesg desg2;
            desg2.next = desg;
            desg2.member = member_at_index(ty, i);
            desg2.idx = 0;
            init_element(&t2, t2, init->children[i], &desg2);
        } else {
            t2 = skip_excess_element(t2);
        }
        i++;
        if (equal_tok(t2, ",")) {
            t2 = t2->next;
            continue;
        }
        break;
    }
    expect_tok(&t2, "}");
    *rest = t2;
}

/* An aggregate whose braces were omitted takes its items from the
 * enclosing list until it is full or the list ends (C11 6.7.9p11). */
static void initializer_elided(Token **rest, Token *t, Initializer *init,
                               InitDesg *desg) {
    Type *ty = init->ty;
    if (ty->kind == TY_ARRAY) {
        for (int i = 0; i < ty->array_len && !equal_tok(t, "}"); i++) {
            InitDesg desg2;
            desg2.next = desg;
            desg2.member = NULL;
            desg2.idx = i;
            init_element(&t, t, init->children[i], &desg2);
            if (i + 1 >= ty->array_len || !equal_tok(t, ",")) {
                break;
            }
            t = t->next;
        }
        *rest = t;
        return;
    }
    /* a struct takes one item per member, a union one for its first member */
    InitDesg desg2;
    desg2.next = desg;
    desg2.idx = 0;
    desg2.member = ty->members;
    init_element(&t, t, init->children[0], &desg2);
    Member *m = ty->members ? ty->members->next : NULL;
    for (int i = 1; ty->kind == TY_STRUCT && m && !equal_tok(t, "}");
         i++, m = m->next) {
        if (!equal_tok(t, ",")) {
            break;
        }
        t = t->next;
        desg2.member = m;
        init_element(&t, t, init->children[i], &desg2);
    }
    *rest = t;
}

/* one item of an initializer list for an object of type init->ty */
static void init_element(Token **rest, Token *t, Initializer *init,
                         InitDesg *desg) {
    Type *ty = init->ty;
    if (equal_tok(t, "{") || !(ty->kind == TY_STRUCT || ty->kind == TY_UNION ||
                              (ty->kind == TY_ARRAY && t->kind != TK_STR))) {
        initializer2(rest, t, init, desg);
        return;
    }
    /* No braces: either one expression of the aggregate's own type (a whole
     * copy) or the leading items of the enclosing list. */
    if (ty->kind != TY_ARRAY) {
        Token *t2 = t;
        Node *e = assign(&t2, t);
        if (e->ty->kind == ty->kind && is_compatible(e->ty, ty)) {
            init->expr = e;
            *rest = t2;
            return;
        }
    }
    initializer_elided(rest, t, init, desg);
}

/* The expression an initializer ends in must be of the type initialized: a
 * struct or a union of another type, or one where a scalar is, would be
 * read alike */
static void check_init_type(Initializer *init, Type *ty) {
    if (init->expr && !value_fits_type(ty, init->expr->ty)) {
        error_tok(init->expr->tok,
                  types_given("incompatible types when initializing ", ty, init->expr->ty));
    }
}

static void initializer2(Token **rest, Token *t, Initializer *init,
                         InitDesg *desg) {
    Type *ty = init->ty;

    if (ty->kind == TY_ARRAY) {
        if (t->kind == TK_STR) {
            if (ty->base->kind == TY_CHAR && ty->base->size == 1) {
                int need = t->cnt + 1;
                /* an array exactly as long as the string drops the terminator */
                if (ty->array_len >= 0 && ty->array_len < t->cnt) {
                    error_tok(t, "string initializer too long for array");
                }
                int n = ty->array_len >= 0 ? ty->array_len : need;
                init->children = (Initializer **)xcalloc((size_t)(n ? n : 1),
                                                         sizeof(Initializer *));
                for (int i = 0; i < n; i++) {
                    init->children[i] = new_initializer(ty->base, false);
                    int64_t byte = i < t->cnt ? (int64_t)(uint8_t)t->str[i] : 0;
                    init->children[i]->expr = new_num(byte, t);
                    init->children[i]->expr->ty = ty->base;
                }
                init->ty = array_of(ty->base, n);
                *rest = t->next;
                return;
            }
            error_tok(t, "cannot initialize a non-char array from a string");
        }
        if (equal_tok(t, "{")) {
            array_initializer1(rest, t, init, desg);
            return;
        }
        /* scalar array element init without braces, e.g. designated tail */
        {
            InitDesg desg2;
            desg2.next = desg;
            desg2.member = NULL;
            desg2.idx = 0;
            init->expr = assign(rest, t);
            (void)desg2;
            return;
        }
    }

    if (is_struct_type(ty)) {
        if (equal_tok(t, "{")) {
            struct_initializer1(rest, t, init, ty, desg);
            return;
        }
        /* struct copy from an expression: recorded as expr, codegen copies */
        init->expr = assign(rest, t);
        check_init_type(init, ty);
        return;
    }

    /* scalar */
    if (equal_tok(t, "{")) {
        Token *t2 = t->next;
        if (!equal_tok(t2, "}")) {
            init->expr = assign(&t2, t2);
            check_init_type(init, ty);
            if (equal_tok(t2, ",")) {
                t2 = t2->next;
            }
        }
        expect_tok(&t2, "}");
        *rest = t2;
        return;
    }
    init->expr = assign(rest, t);
    check_init_type(init, ty);
}

/* ================= initializer -> IR ================= */

static Node *member_expr(Node *base, Member *mem, Token *t);
static Node *new_add(Node *lhs, Node *rhs, Token *t);
static Node *deref(Node *n);

static Node *new_var_node(Obj *var, Token *t) {
    Node *n = new_node(ND_VAR, t);
    n->var = var;
    n->ty = var->ty;
    return n;
}

/* build the lvalue denoted by a designator chain rooted at `var` */
static Node *init_desg_expr(InitDesg *desg, Obj *var, Token *t) {
    if (desg == NULL) {
        return new_var_node(var, t);
    }
    Node *lhs = init_desg_expr(desg->next, var, t);
    if (desg->member) {
        return member_expr(lhs, desg->member, t);
    }
    Node *idx = new_num((int64_t)desg->idx, t);
    Node *ptr = new_add(lhs, idx, t);
    return deref(ptr);
}

/* emit the assignment(s) for one initializer element */
static Node *create_lvar_init_node(Initializer *init, Type *ty,
                                   InitDesg *desg, Obj *var, Token *t) {
    if (ty->kind == TY_ARRAY) {
        Node head_node;
        Node *cur = &head_node;
        head_node.next = NULL;
        int n = ty->array_len < 0 ? 0 : ty->array_len;
        if (init->children) {
            for (int i = 0; i < n; i++) {
                InitDesg desg2;
                desg2.next = desg;
                desg2.member = NULL;
                desg2.idx = i;
                Node *one = create_lvar_init_node(init->children[i], ty->base,
                                                  &desg2, var, t);
                if (one) {
                    cur->next = one;
                    while (cur->next) {
                        cur = cur->next;
                    }
                }
            }
        }
        return head_node.next;
    }
    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
        Node *rhs = init->expr;
        Node *dnode = init_desg_expr(desg, var, t);
        if (rhs) {
            /* whole-struct assignment from an expression */
            Node *n = new_binary(ND_ASSIGN, dnode, rhs, t);
            n->ty = dnode->ty;
            return n;
        }
        Node head_node;
        Node *cur = &head_node;
        head_node.next = NULL;
        int i = 0;
        for (Member *m = ty->members; m; m = m->next, i++) {
            if (ty->kind == TY_UNION && i != union_init_member(ty, init)) {
                continue; /* one member of a union is initialized */
            }
            InitDesg desg2;
            desg2.next = desg;
            desg2.member = m;
            desg2.idx = 0;
            Node *one = create_lvar_init_node(init->children[i], m->ty,
                                              &desg2, var, t);
            if (one) {
                cur->next = one;
                while (cur->next) {
                    cur = cur->next;
                }
            }
        }
        return head_node.next;
    }

    /* scalar */
    Node *rhs = init->expr ? init->expr : new_num(0, t);
    Node *dnode = init_desg_expr(desg, var, t);
    rhs = new_cast(rhs, dnode->ty);
    Node *n = new_binary(ND_ASSIGN, dnode, rhs, t);
    n->ty = dnode->ty;
    return n;
}

static Node *lvar_initializer(Token **rest, Token *t, Obj *var) {
    Initializer *init = initializer(rest, t, var->ty, NULL);
    Node *n = create_lvar_init_node(init, var->ty, NULL, var, t);
    if (!n) {
        n = new_node(ND_NOP, t);
        n->ty = ty_void;
    }
    /* wrap possibly-multiple nodes in a chain */
    Node *block = new_node(ND_BLOCK, t);
    block->ty = ty_void;
    block->body = n;
    return block;
}

/* ================= global initializers ================= */

static void relocate_pair(Obj *var, int offset, Obj *target, int64_t addend,
                          int rtype) {
    Reloc *r = (Reloc *)xcalloc(1, sizeof(Reloc));
    r->offset = offset;
    r->target = target;
    r->addend = addend;
    r->rtype = rtype;
    r->next = var->init_relocs;
    var->init_relocs = r;
}

/* evaluate a constant with optional symbol reference; returns value;
 * sets *base to the referenced object or NULL */
static int64_t eval2(Node *node, Obj **base);

/* The address of an lvalue as a base object plus an offset, for address
 * constants: a member adds its offset to its base's address, and through a
 * pointer it is the pointer expression itself -- which is how offsetof's
 * &((t *)0)->m folds. */
static int64_t eval_addr_of(Node *node, Obj **base, int64_t *addend_out) {
    if (node->kind == ND_MEMBER) {
        eval_addr_of(node->lhs, base, addend_out);
        *addend_out += node->member->offset;
        return 0;
    }
    if (node->kind == ND_DEREF) {
        Obj *b = NULL;
        int64_t v = eval2(node->lhs, &b);
        *base = b;
        *addend_out = v;
        return 0;
    }
    if (node->kind == ND_VAR && !node->var->is_local) {
        *base = node->var;
        *addend_out = 0;
        return 0;
    }
    error_tok(node->tok, "not a compile-time address constant");
    return 0;
}

static int64_t eval_addr(Node *node, Obj **base, int64_t *addend_out) {
    /* &global, global (array decay), global.member, global[i], &x.member */
    if (node->kind == ND_ADDR) {
        Node *inner = node->lhs;
        if (inner->kind == ND_VAR) {
            *base = inner->var;
            *addend_out = 0;
            return 0;
        }
        if (inner->kind == ND_MEMBER || inner->kind == ND_DEREF) {
            /* &x.member, offsetof's &((t *)0)->m and &((t *)0)->arr[i] */
            eval_addr_of(inner, base, addend_out);
            return 0;
        }
        error_tok(node->tok, "not a compile-time address constant");
    }
    if (node->kind == ND_VAR) {
        if (node->var->ty->kind == TY_ARRAY || node->var->ty->kind == TY_FUNC) {
            *base = node->var;
            *addend_out = 0;
            return 0;
        }
        error_tok(node->tok, "expected an address constant (array/function)");
    }
    error_tok(node->tok, "not a compile-time address constant");
    return 0;
}

/* the value of node reduced to its own integer type */
static int64_t eval_wrap(Node *node, int64_t v) {
    Type *ty = node->ty;
    if (!ty || !is_integer(ty)) {
        return v;
    }
    if (ty->kind == TY_BOOL) {
        return v != 0;
    }
    switch (ty->size) {
    case 1:
        return ty->is_unsigned ? (int64_t)(uint8_t)v : (int64_t)(int8_t)v;
    case 2:
        return ty->is_unsigned ? (int64_t)(uint16_t)v : (int64_t)(int16_t)v;
    case 4:
        return ty->is_unsigned ? (int64_t)(uint32_t)v : (int64_t)(int32_t)v;
    default:
        return v;
    }
}

/* Arithmetic follows the type of the operands (they were cast to their
 * common type), so unsigned division, shifts and comparisons wrap and
 * compare as the program's own arithmetic does. */
static int64_t eval2(Node *node, Obj **base) {
    switch (node->kind) {
    case ND_ADD: {
        Obj *b1 = NULL;
        Obj *b2 = NULL;
        int64_t v1 = eval2(node->lhs, &b1);
        int64_t v2 = eval2(node->rhs, &b2);
        if (b1 && b2) {
            error_tok(node->tok, "cannot add two addresses");
        }
        if (b1 || b2) {
            *base = b1 ? b1 : b2;
            return v1 + v2;
        }
        return eval_wrap(node, v1 + v2);
    }
    case ND_SUB: {
        Obj *b1 = NULL;
        Obj *b2 = NULL;
        int64_t v1 = eval2(node->lhs, &b1);
        int64_t v2 = eval2(node->rhs, &b2);
        if (b2 && !b1) {
            error_tok(node->tok, "invalid address arithmetic");
        }
        if (b1) {
            *base = b1;
            return v1 - v2;
        }
        return eval_wrap(node, v1 - v2);
    }
    case ND_MUL:
        return eval_wrap(node, eval2(node->lhs, base) * eval2(node->rhs, base));
    case ND_DIV: {
        int64_t r = eval2(node->rhs, base);
        if (r == 0) {
            error_tok(node->tok, "division by zero in constant expression");
        }
        if (node->ty->is_unsigned) {
            return eval_wrap(node, (int64_t)((uint64_t)eval2(node->lhs, base)
                                             / (uint64_t)r));
        }
        return eval_wrap(node, eval2(node->lhs, base) / r);
    }
    case ND_MOD: {
        int64_t r = eval2(node->rhs, base);
        if (r == 0) {
            error_tok(node->tok, "division by zero in constant expression");
        }
        if (node->ty->is_unsigned) {
            return eval_wrap(node, (int64_t)((uint64_t)eval2(node->lhs, base)
                                             % (uint64_t)r));
        }
        return eval_wrap(node, eval2(node->lhs, base) % r);
    }
    case ND_AND:
        return eval_wrap(node, eval2(node->lhs, base) & eval2(node->rhs, base));
    case ND_OR:
        return eval_wrap(node, eval2(node->lhs, base) | eval2(node->rhs, base));
    case ND_XOR:
        return eval_wrap(node, eval2(node->lhs, base) ^ eval2(node->rhs, base));
    case ND_SHL:
        return eval_wrap(node, (int64_t)((uint64_t)eval2(node->lhs, base)
                                         << (eval2(node->rhs, base) & 63)));
    case ND_SHR:
        if (node->ty->is_unsigned) {
            return eval_wrap(node, (int64_t)((uint64_t)eval2(node->lhs, base)
                                             >> (eval2(node->rhs, base) & 63)));
        }
        return eval_wrap(node, eval2(node->lhs, base) >> (eval2(node->rhs, base) & 63));
    case ND_EQ:
        return eval2(node->lhs, base) == eval2(node->rhs, base) ? 1 : 0;
    case ND_NE:
        return eval2(node->lhs, base) != eval2(node->rhs, base) ? 1 : 0;
    case ND_LT: {
        int64_t v1 = eval2(node->lhs, base);
        int64_t v2 = eval2(node->rhs, base);
        if (node->lhs->ty->is_unsigned) {
            return (uint64_t)v1 < (uint64_t)v2 ? 1 : 0;
        }
        return v1 < v2 ? 1 : 0;
    }
    case ND_LE: {
        int64_t v1 = eval2(node->lhs, base);
        int64_t v2 = eval2(node->rhs, base);
        if (node->lhs->ty->is_unsigned) {
            return (uint64_t)v1 <= (uint64_t)v2 ? 1 : 0;
        }
        return v1 <= v2 ? 1 : 0;
    }
    case ND_ANDAND:
        return (eval2(node->lhs, base) != 0 && eval2(node->rhs, base) != 0) ? 1 : 0;
    case ND_OROR:
        return (eval2(node->lhs, base) != 0 || eval2(node->rhs, base) != 0) ? 1 : 0;
    case ND_NOT:
        return eval2(node->lhs, base) == 0 ? 1 : 0;
    case ND_NEG:
        return eval_wrap(node, -eval2(node->lhs, base));
    case ND_BNOT:
        return eval_wrap(node, ~eval2(node->lhs, base));
    case ND_COND:
        if (eval2(node->cond, base) != 0) {
            return eval2(node->then_s, base);
        }
        return eval2(node->els, base);
    case ND_COMMA:
        eval2(node->lhs, base);
        return eval2(node->rhs, base);
    case ND_CAST:
        if (node->ty->kind == TY_BOOL) {
            return eval2(node->lhs, base) != 0;
        }
        return eval_wrap(node, eval2(node->lhs, base));
    case ND_NUM:
        return node->val;
    case ND_MEMBER: {
        /* an array member stands for its address, like an array variable */
        Obj *b = NULL;
        int64_t addend = 0;
        eval_addr_of(node, &b, &addend);
        *base = b;
        return addend;
    }
    case ND_ADDR:
    case ND_VAR: {
        int64_t addend = 0;
        Obj *b = NULL;
        int64_t v = eval_addr(node, &b, &addend);
        *base = b;
        return v + addend;
    }
    default:
        error_tok(node->tok, "not a compile-time constant");
    }
    return 0;
}

static int64_t const_eval(Node *node) {
    Obj *base = NULL;
    int64_t v = eval2(node, &base);
    if (base) {
        error_tok(node->tok, "address constant not allowed here");
    }
    return v;
}

static void write_gdata_node(Obj *var, int offset, int size, Node *node) {
    Obj *base = NULL;
    int64_t val = eval2(node, &base);
    if (base) {
        /* 64-bit absolute relocation */
        relocate_pair(var, offset, base, val, R_AARCH64_ABS64);
        bb_write_le((uint8_t *)var->init_data + offset, size, 0);
        return;
    }
    /* truncate to the field width */
    bb_write_le((uint8_t *)var->init_data + offset, size, (uint64_t)val);
}

/* whether an initializer tree gives a value anywhere */
static bool init_has_expr(Initializer *init) {
    if (!init) {
        return false;
    }
    if (init->expr) {
        return true;
    }
    if (!init->children) {
        return false;
    }
    Type *ty = init->ty;
    if (ty->kind == TY_ARRAY) {
        int n = ty->array_len < 0 ? 0 : ty->array_len;
        for (int i = 0; i < n; i++) {
            if (init_has_expr(init->children[i])) {
                return true;
            }
        }
        return false;
    }
    int i = 0;
    for (Member *m = ty->members; m; m = m->next, i++) {
        if (init_has_expr(init->children[i])) {
            return true;
        }
    }
    return false;
}

/* A union holds one member: the one its initializer gives a value to, or
 * the first one.  Returned as a member index. */
static int union_init_member(Type *ty, Initializer *init) {
    if (init && init->children) {
        int i = 0;
        for (Member *m = ty->members; m; m = m->next, i++) {
            if (init_has_expr(init->children[i])) {
                return i;
            }
        }
    }
    return 0;
}

static void write_gdata(Obj *var, Initializer *init, Type *ty, int offset) {
    if (ty->kind == TY_ARRAY) {
        int sz = ty->base->size;
        int n = ty->array_len < 0 ? 0 : ty->array_len;
        for (int i = 0; i < n; i++) {
            write_gdata(var, init ? init->children[i] : NULL, ty->base,
                        offset + sz * i);
        }
        return;
    }
    if (ty->kind == TY_STRUCT) {
        int i = 0;
        for (Member *m = ty->members; m; m = m->next) {
            write_gdata(var, init ? init->children[i] : NULL, m->ty,
                        offset + m->offset);
            i++;
        }
        return;
    }
    if (ty->kind == TY_UNION) {
        Member *m = ty->members;
        if (m) {
            for (int i = union_init_member(ty, init); i > 0; i--) {
                m = m->next;
            }
            write_gdata(var, init ? init->children[union_init_member(ty, init)] : NULL,
                        m->ty, offset);
        }
        return;
    }
    if (init && init->expr) {
        write_gdata_node(var, offset, ty->size, init->expr);
    }
}

/* ================= declarations ================= */

static Reloc *reloc_reverse(Reloc *head) {
    Reloc *prev = NULL;
    Reloc *cur = head;
    while (cur) {
        Reloc *next = cur->next;
        cur->next = prev;
        prev = cur;
        cur = next;
    }
    return prev;
}

static void stmt_list_append(Node **head, Node **tail, Node *n) {
    if (!n) {
        return;
    }
    if (!*head) {
        *head = n;
        *tail = n;
        return;
    }
    (*tail)->next = n;
    /* advance tail to the end of the (possibly multi-node) chain */
    while ((*tail)->next) {
        *tail = (*tail)->next;
    }
}

static Obj *find_existing_cur_scope(char *name) {
    Scope *sc = scope_chain;
    unsigned b = sym_hash(name) % SYM_BUCKETS;
    for (VarScope *vs = sc->tab[b]; vs; vs = vs->bucket_next) {
        if (vs->var && strcmp(vs->name, name) == 0) {
            return vs->var;
        }
    }
    return NULL;
}

/* _Static_assert ( constant-expression [ , string-literal ] ) ; */
static void static_assertion(Token **rest, Token *t) {
    Token *t2 = t->next;
    expect_tok(&t2, "(");
    Node *e = constant_expr(&t2, t2);
    int64_t v = const_eval(e);
    char *msg = NULL;
    if (equal_tok(t2, ",")) {
        Token *ts = t2->next;
        if (ts->kind != TK_STR) {
            error_tok(ts, "expected a string literal after the assertion");
        }
        msg = xstrndup(ts->str, (size_t)ts->cnt);
        t2 = ts->next;
    }
    expect_tok(&t2, ")");
    expect_tok(&t2, ";");
    if (v == 0) {
        error_tok(t, msg ? strcat2("static assertion failed: ", msg)
                         : (char *)"static assertion failed");
    }
    *rest = t2;
}

static void gvar_apply_init(Obj *var, Token **pt, bool is_const_rodata) {
    Token *t = (*pt)->next; /* past '=' */
    Initializer *init = initializer(&t, t, var->ty, NULL);
    var->ty = init->ty; /* flexible arrays get their length from the init */
    bool aggregate = init->ty->kind == TY_ARRAY ||
                     init->ty->kind == TY_STRUCT ||
                     init->ty->kind == TY_UNION;
    bool ro = is_const_rodata;
    if (!aggregate && init->expr && init->expr->kind == ND_VAR &&
        init->expr->var->is_string_lit) {
        ro = true;
    }
    var->sec = ro ? SEC_RODATA : SEC_DATA;
    var->init_size = var->ty->size;
    var->init_data = (char *)xcalloc(1, (size_t)(var->ty->size ? var->ty->size : 1));
    write_gdata(var, init, var->ty, 0);
    var->init_relocs = reloc_reverse(var->init_relocs);
    *pt = t;
}

/* (type){ ... }: an unnamed object.  Inside a function it is a temporary
 * of the frame, initialized where the literal is evaluated; at file scope
 * a static object.  The node is the object itself (an lvalue). */
static Node *compound_literal(Token **rest, Token *t, Type *ty, Token *start) {
    if (cur_fn) {
        Initializer *init = initializer(&t, t, ty, NULL);
        Obj *tmp = create_lvar(new_unique_name((char *)".L.compound"), init->ty);
        Node *initn = create_lvar_init_node(init, init->ty, NULL, tmp, start);
        if (!initn) {
            initn = new_node(ND_NOP, start);
        }
        /* the assignments are a statement list: run them as a block, then
         * the address of the object is the value */
        Node *block = new_node(ND_BLOCK, start);
        block->ty = ty_void;
        block->body = initn;
        Node *addr = new_unary(ND_ADDR, new_var_node(tmp, start), start);
        addr->ty = pointer_to(init->ty);
        Node *n = new_binary(ND_COMPOUND, block, addr, start);
        n->ty = addr->ty;
        Node *obj = new_unary(ND_DEREF, n, start);
        obj->ty = init->ty;
        *rest = t;
        return obj;
    }
    Initializer *init = initializer(&t, t, ty, NULL);
    Obj *var = create_gvar(new_unique_name((char *)".L.compound"), init->ty);
    var->is_static = true;
    var->sec = SEC_DATA;
    var->init_size = init->ty->size;
    var->init_data = (char *)xcalloc(1, (size_t)(init->ty->size ? init->ty->size : 1));
    write_gdata(var, init, init->ty, 0);
    var->init_relocs = reloc_reverse(var->init_relocs);
    *rest = t;
    return new_var_node(var, start);
}

static void plan_registers(Obj *fn);
static int64_t saved_locals_bytes(Obj *fn);
static void lay_out_frame(Obj *fn);

/* ================= inlining ================= */

static bool is_register_type(Type *ty);
static char *uniq_label(char *prefix);

/* A static function is made where it is called: the body of the function,
 * with variables of its own among the caller's, each parameter bound to its
 * argument, and every return going to the end of the whole, where the value
 * waited for is.  Two kinds of function are.  A small one, at every call,
 * read whole before the caller came to it.  And one that a single call is
 * left to once the whole file was read: the body moves to the one place it
 * came from.  What a body costs is estimated in instructions of the code the
 * generator makes of it, after the calls in it were made.  Of a function
 * that nothing is left to (no call, no address, no name in data) nothing is
 * written. */

#define INLINE_MAX_COST 24

typedef struct InlineVar {
    Obj *from, *to;
    struct InlineVar *next;
} InlineVar;

typedef struct InlineLbl {
    char *from, *to;
    struct InlineLbl *next;
} InlineLbl;

typedef struct InlineNode {
    Node *from, *to;
    struct InlineNode *next;
} InlineNode;

/* One parameter of the function made inline and what its argument became:
 * the argument itself, read where the parameter was, when it is a constant
 * or a local nothing else can change; else a local of the caller the
 * argument is put in first.  A parameter nothing reads has its argument
 * made for what it does alone, and only when it does something. */
typedef struct InlineParam {
    Obj *param;
    Node *arg;
    Obj *temp;
} InlineParam;

typedef struct Inl {
    InlineParam *params;
    int nparams;
    InlineVar *vars;
    InlineLbl *labels;
    InlineNode *nodes;
    Obj *ret;        /* where what is returned goes; NULL for void */
    char *end_label; /* the end of the whole, where the returns go */
} Inl;

/* what one node costs, its children apart */
static long cost_1(Node *n) {
    switch (n->kind) {
    case ND_NUM: case ND_NOP: case ND_LABEL: case ND_ADDR: case ND_MEMBER:
        return 0;
    case ND_A_ADD: case ND_A_SUB: case ND_A_MUL: case ND_A_DIV: case ND_A_MOD:
    case ND_A_AND: case ND_A_OR: case ND_A_XOR: case ND_A_SHR:
        return 3;
    case ND_POST_INCDEC: case ND_COND: case ND_SWITCH:
        return 3;
    case ND_FOR: case ND_DO:
        return 4;
    case ND_CALL: case ND_CALLPTR:
        return 6 + 2 * n->val;
    case ND_ASM: case ND_ASMOP: case ND_VA_START: case ND_VA_ARG: case ND_VA_COPY:
        return 10000;
    case ND_ASSIGN: case ND_IF:
        return 2;
    default:
        /* an operation, a comparison, a variable, a branch, a statement */
        return 1;
    }
}

/* what a list of nodes costs, each with all there is in it; the cases of a
 * switch are in the body too and are counted there once */
static long cost_of(Node *n) {
    long c = 0;
    for (; n; n = n->next) {
        c += cost_1(n) + cost_of(n->lhs) + cost_of(n->rhs) + cost_of(n->cond) +
             cost_of(n->then_s) + cost_of(n->els) + cost_of(n->init) + cost_of(n->inc) +
             cost_of(n->body) + cost_of(n->args);
    }
    return c;
}

/* whether nothing in the body is of what is not made inline */
static bool body_inlineable(Node *n) {
    for (; n; n = n->next) {
        if (n->kind == ND_ASM || n->kind == ND_ASMOP || n->kind == ND_VA_START ||
            n->kind == ND_VA_ARG || n->kind == ND_VA_COPY) {
            return false;
        }
        if (!body_inlineable(n->lhs) || !body_inlineable(n->rhs) ||
            !body_inlineable(n->cond) || !body_inlineable(n->then_s) ||
            !body_inlineable(n->els) || !body_inlineable(n->init) ||
            !body_inlineable(n->inc) || !body_inlineable(n->body) ||
            !body_inlineable(n->args)) {
            return false;
        }
    }
    return true;
}

/* Whether a function is of what is made inline, and what its body costs
 * where it is made: said when the function is read whole, so that it never
 * comes to be made in itself (a call of it inside its own body was read
 * before this was said).  A static function of scalar parameters, eight at
 * the most, that returns a scalar or nothing, and has no __asm__ and no
 * va_list; small enough, its calls are made as they are read. */
static void plan_inline(Obj *fn) {
    Type *ft = fn->ty;
    fn->can_inline = false;
    if (!fn->is_static || ft->is_varargs || fn->npargs > 8 || fn->npargs < 0 ||
        !(ft->ret->kind == TY_VOID || is_register_type(ft->ret)) ||
        !body_inlineable(fn->fn_body)) {
        return;
    }
    for (int i = 0; i < fn->npargs; i++) {
        if (!is_register_type(fn->pargs[i]->ty)) {
            return;
        }
    }
    fn->inline_cost = cost_of(fn->fn_body);
    fn->inline_shape = true;
    fn->can_inline = fn->inline_cost <= INLINE_MAX_COST;
}

/* the function a call is made in once the whole file was read, and the end
 * of its locals: what is made for it goes there, and its frame is laid out
 * again when the call is made */
static Obj *late_fn;
static Obj *late_tail;

/* a local of the function made inline as one of the caller's: of the same
 * type, come to in the same ways, and in no scope, so that it is nobody's
 * name where the caller is */
static Obj *inline_local(char *name, Type *ty, bool addr_taken) {
    Obj *v = new_var(name, ty, true);
    v->is_volatile = ty->is_volatile;
    v->addr_taken = addr_taken;
    if (late_fn) {
        if (late_tail) {
            late_tail->next = v;
        } else {
            late_fn->locals = v;
        }
        late_tail = v;
        return v;
    }
    place_in_frame(v);
    v->next = locals;
    locals = v;
    return v;
}

/* the parameter a local is, or -1 */
static int param_of(Inl *in, Obj *o) {
    for (int i = 0; i < in->nparams; i++) {
        if (in->params[i].param == o) {
            return i;
        }
    }
    return -1;
}

/* a local of the function made inline, as the caller's own it is from now
 * on: the local the parameter's argument was put in, or a copy of its own
 * made once */
static Obj *map_var(Inl *in, Obj *o) {
    if (!o->is_local || o->is_ret_marker) {
        return o;
    }
    int i = param_of(in, o);
    if (i >= 0) {
        return in->params[i].temp ? in->params[i].temp
                                  : inline_local(o->name, o->ty, o->addr_taken);
    }
    for (InlineVar *m = in->vars; m; m = m->next) {
        if (m->from == o) {
            return m->to;
        }
    }
    Obj *v = inline_local(o->name, o->ty, o->addr_taken);
    InlineVar *m = (InlineVar *)xcalloc(1, sizeof(InlineVar));
    m->from = o;
    m->to = v;
    m->next = in->vars;
    in->vars = m;
    return v;
}

/* a label of the function made inline, as one of the caller's own: the
 * same new name for every node that had the old one */
static char *map_label(Inl *in, char *l) {
    for (InlineLbl *m = in->labels; m; m = m->next) {
        if (strcmp(m->from, l) == 0) {
            return m->to;
        }
    }
    char *nl = uniq_label((char *)".L.inl.");
    InlineLbl *m = (InlineLbl *)xcalloc(1, sizeof(InlineLbl));
    m->from = l;
    m->to = nl;
    m->next = in->labels;
    in->labels = m;
    return nl;
}

/* The body of the function made inline as the caller's own: every node a
 * new one, a node come to twice one new node still, and a return the
 * storing of what it returns, in a block with the way to the end of the
 * whole after it;  the way is not made where the end is what comes next,
 * a return last at the top of the body.  top says whether the node is a
 * statement of the body itself. */
static Node *clone_in(Inl *in, Node *n, bool top) {
    if (!n) {
        return NULL;
    }
    for (InlineNode *m = in->nodes; m; m = m->next) {
        if (m->from == n) {
            return m->to;
        }
    }
    Node *c;
    if (n->kind == ND_RETURN) {
        bool go_on = !(top && !n->next);
        if (go_on && !in->end_label) {
            in->end_label = uniq_label((char *)".L.inl.end.");
        }
        Node *st = NULL;
        if (in->ret && n->lhs) {
            Node *dst = new_var_node(in->ret, n->tok);
            Node *asg = new_binary(ND_ASSIGN, dst, clone_in(in, n->lhs, false), n->tok);
            asg->ty = dst->ty;
            st = new_unary(ND_EXPR_STMT, asg, n->tok);
        }
        if (!go_on) {
            /* the end of the whole is what comes: nothing is gone to */
            c = st;
            if (!c) {
                c = new_node(ND_NOP, n->tok);
            }
            c->next = clone_in(in, n->next, top);
        } else {
            Node *go = new_node(ND_GOTO, n->tok);
            go->label = in->end_label;
            go->next = clone_in(in, n->next, top);
            if (!st) {
                c = go;
            } else {
                /* one statement where the return was one: the generator
                 * makes what it is given of a branch, a loop or a case, and
                 * that is one statement */
                st->next = go;
                c = new_node(ND_BLOCK, n->tok);
                c->ty = ty_void;
                c->body = st;
            }
        }
    } else {
        c = new_node(n->kind, n->tok);
        c->ty = n->ty;
        c->member = n->member;
        c->val = n->val;
        c->case_val = n->case_val;
        c->asm_text = n->asm_text;
        if (n->kind == ND_VAR && n->var->is_local && param_of(in, n->var) >= 0) {
            /* a parameter read where the argument was put in its place */
            InlineParam *p = &in->params[param_of(in, n->var)];
            if (!p->temp) {
                Node *a = p->arg;
                if (a->kind == ND_NUM) {
                    c->kind = ND_NUM;
                    c->val = a->val;
                } else {
                    c->var = a->var;
                }
                c->ty = n->ty;
                c->next = clone_in(in, n->next, top);
                return c;
            }
            c->var = p->temp;
        } else {
            if (n->var) {
                c->var = map_var(in, n->var);
            }
            if (n->ret_buf) {
                c->ret_buf = map_var(in, n->ret_buf);
            }
        }
        if (n->label) {
            c->label = map_label(in, n->label);
        }
        c->lhs = clone_in(in, n->lhs, false);
        c->rhs = clone_in(in, n->rhs, false);
        c->cond = clone_in(in, n->cond, false);
        c->then_s = clone_in(in, n->then_s, false);
        c->els = clone_in(in, n->els, false);
        c->init = clone_in(in, n->init, false);
        c->inc = clone_in(in, n->inc, false);
        c->body = clone_in(in, n->body, n->kind == ND_BLOCK ? top : false);
        c->args = clone_in(in, n->args, false);
        c->case_next = clone_in(in, n->case_next, false);
        c->default_case = clone_in(in, n->default_case, false);
        c->next = clone_in(in, n->next, top);
    }
    InlineNode *m = (InlineNode *)xcalloc(1, sizeof(InlineNode));
    m->from = n;
    m->to = c;
    m->next = in->nodes;
    in->nodes = m;
    return c;
}

/* an expression that can be read where a parameter was, after the call was
 * made, as the parameter would have been: a constant, or a local that no
 * address is taken of and that is not volatile, which nothing else changes */
static bool plain_arg(Node *a) {
    return a->kind == ND_NUM ||
           (a->kind == ND_VAR && a->var->is_local && !a->var->is_volatile &&
            !a->var->addr_taken);
}

/* how often a body reads a variable, and whether it writes it */
static void var_uses(Node *n, Obj *v, long *uses, bool *modified) {
    for (; n; n = n->next) {
        if (n->kind == ND_VAR && n->var == v) {
            (*uses)++;
        }
        if ((n->kind == ND_ASSIGN || (n->kind >= ND_A_ADD && n->kind <= ND_A_SHR)) &&
            n->lhs && n->lhs->kind == ND_VAR && n->lhs->var == v) {
            *modified = true;
        }
        var_uses(n->lhs, v, uses, modified);
        var_uses(n->rhs, v, uses, modified);
        var_uses(n->cond, v, uses, modified);
        var_uses(n->then_s, v, uses, modified);
        var_uses(n->els, v, uses, modified);
        var_uses(n->init, v, uses, modified);
        var_uses(n->inc, v, uses, modified);
        var_uses(n->body, v, uses, modified);
        var_uses(n->args, v, uses, modified);
    }
}

/* The call of a function that is made inline, as an expression: a block of
 * statements, the arguments put where the parameters were and then the body,
 * whose value is what was returned, written where the value of the call
 * goes. */
static Node *try_inline(Obj *fn, Node *call) {
    Token *tok = call->tok;
    Type *rt = fn->ty->ret;
    Inl *in = (Inl *)xcalloc(1, sizeof(Inl));
    in->nparams = fn->npargs;
    in->params = (InlineParam *)xcalloc((size_t)(in->nparams ? in->nparams : 1),
                                        sizeof(InlineParam));
    Node *first = NULL;
    Node **tail = &first;
    Node *arg = call->args;
    for (int i = 0; i < in->nparams; i++) {
        InlineParam *p = &in->params[i];
        p->param = fn->pargs[i];
        p->arg = arg;
        arg = arg ? arg->next : NULL;
        long uses = 0;
        bool modified = false;
        var_uses(fn->fn_body, p->param, &uses, &modified);
        modified = modified || p->param->addr_taken;
        Node *value = NULL;
        if (uses == 0) {
            /* read by nobody: made for what it does, if anything */
            if (p->arg && !plain_arg(p->arg)) {
                value = p->arg;
            }
        } else if (modified || !p->arg || !plain_arg(p->arg)) {
            p->temp = inline_local(p->param->name, p->param->ty, p->param->addr_taken);
            Node *dst = new_var_node(p->temp, tok);
            Node *asg = new_binary(ND_ASSIGN, dst, p->arg ? new_cast(p->arg, p->param->ty)
                                                         : new_num(0, tok), tok);
            asg->ty = dst->ty;
            value = asg;
        }
        if (value) {
            Node *st = new_unary(ND_EXPR_STMT, value, tok);
            *tail = st;
            tail = &st->next;
        }
    }
    if (rt->kind != TY_VOID) {
        /* What the returns are known by: a local of no frame and no register,
         * for nothing is kept in it; the returns write where the value of the
         * call goes (gen_expr_r, ND_COMPOUND). */
        in->ret = new_var((char *)".L.inl.ret", rt, true);
        in->ret->is_ret_marker = true;
    }
    Node *body = clone_in(in, fn->fn_body->body, true);
    fn->was_inlined = true;
    *tail = body;
    while (*tail) {
        tail = &(*tail)->next;
    }
    if (in->end_label) {
        Node *l = new_node(ND_LABEL, tok);
        l->label = in->end_label;
        *tail = l;
    }
    Node *blk = new_node(ND_BLOCK, tok);
    blk->ty = ty_void;
    blk->body = first;
    Node *res = in->ret ? new_var_node(in->ret, tok) : new_num(0, tok);
    Node *n = new_binary(ND_COMPOUND, blk, res, tok);
    n->ty = rt;
    n->var = in->ret; /* what the returns write; NULL for void */
    return n;
}

/* the functions a body comes to by name: in a call or by its address */
static void mark_fn_refs(Node *n) {
    for (; n; n = n->next) {
        if (n->kind == ND_VAR && n->var->is_function) {
            n->var->referenced = true;
        }
        mark_fn_refs(n->lhs);
        mark_fn_refs(n->rhs);
        mark_fn_refs(n->cond);
        mark_fn_refs(n->then_s);
        mark_fn_refs(n->els);
        mark_fn_refs(n->init);
        mark_fn_refs(n->inc);
        mark_fn_refs(n->body);
        mark_fn_refs(n->args);
    }
}

/* declaration or function definition */
static void declaration(Token **rest, Token *t,
                        Node **out_head, Node **out_tail) {
    bool is_typedef = false;
    bool is_static = false;
    bool is_extern = false;
    bool saw_qual = false;
    struct Attrs attrs;
    memset(&attrs, 0, sizeof(attrs));
    memset(&decl_attrs, 0, sizeof(decl_attrs));

    if (is_keyword(t, "_Static_assert")) {
        static_assertion(&t, t);
        *rest = t;
        return;
    }

    for (;;) {
        if (is_attribute(t)) {
            parse_attributes(&t, t, &decl_attrs);
            saw_qual = true;
            continue;
        }
        if (is_keyword(t, "typedef")) { is_typedef = true; saw_qual = true; t = t->next; continue; }
        if (is_keyword(t, "static"))  { is_static = true; saw_qual = true; t = t->next; continue; }
        if (is_keyword(t, "extern"))  { is_extern = true; saw_qual = true; t = t->next; continue; }
        if (is_typename(t) && (is_keyword(t, "inline") || is_keyword(t, "const") ||
            is_keyword(t, "volatile") || is_keyword(t, "restrict") ||
            is_keyword(t, "register") || is_keyword(t, "auto") ||
            is_keyword(t, "_Noreturn"))) {
            saw_qual = true;
            t = t->next;
            continue;
        }
        break;
    }

    Type *base = basetype(&t, t);
    Token *after_base = t;

    do {
        if (equal_tok(t, ";")) {
            /* e.g. "struct X;" - type definition only */
            *rest = t->next;
            return;
        }
        if (equal_tok(t, "{")) {
            error_tok(t, "expected a declarator");
        }

        /* first pass: declarator without parameter registration */
        Token *probe = t;
        last_ident_tok = NULL;
        Type *ty = declarator(&probe, base);
        Token *name = last_ident_tok;

        if (ty->kind == TY_FUNC) {
            if (!name) {
                error_tok(probe, "function name expected");
            }
            if (is_typedef) {
                /* e.g. typedef void (*handler)(int): register the type */
                push_scope(name->str);
                VarScope *vs = top_scope_var(name->str);
                vs->type_def = ty;
                expect_tok(&probe, ";");
                *rest = probe;
                return;
            }
            attrs = decl_attrs;
            parse_attributes(&probe, probe, &attrs);
            if (!equal_tok(probe, "{")) {
                /* plain declaration */
                Obj *fn = find_existing_cur_scope(name->str);
                if (!fn || !fn->is_function) {
                    fn = create_func(name->str, ty);
                } else if (!is_compatible(fn->ty, ty)) {
                    error_tok(name, "conflicting function declaration");
                }
                if (is_static) {
                    fn->is_static = true;
                }
                if (attrs.align > fn->align) {
                    fn->align = attrs.align;
                }
                if (equal_tok(probe, ",")) {
                    t = probe->next; /* "int f(int), g(int);" */
                    continue;
                }
                expect_tok(&probe, ";");
                *rest = probe;
                return;
            }
            /* definition: rewind and re-parse the parameter list so the
             * parameter variables become locals */
            Obj *fn = find_existing_cur_scope(name->str);
            if (!fn || !fn->is_function) {
                fn = create_func(name->str, ty);
            } else if (!is_compatible(fn->ty, ty)) {
                error_tok(name, "conflicting function declaration");
            }
            if (fn->is_definition) {
                error_tok(name, strcat2("redefinition of '", strcat2(name->str, "'")));
            }
            fn->is_definition = true;
            if (is_static) {
                fn->is_static = true;
            }
            if (attrs.align > fn->align) {
                fn->align = attrs.align;
            }
            locals = NULL;
            locals_total = 16; /* reserve fp/lr slots */
            cur_fn = fn;
            cur_fn_uid = fn_count++;
            gotos = NULL;
            labels = NULL;
            enter_scope();
            registering_params = true;
            Token *t2 = after_base;
            last_ident_tok = NULL;
            Type *ty2 = declarator(&t2, base);
            registering_params = false;
            if (!is_compatible(ty, ty2)) {
                error_tok(name, "conflicting types for function");
            }
            cur_fn->ty = ty;
            if (ty->ret->kind == TY_STRUCT || ty->ret->kind == TY_UNION) {
                fn->ret_slot = create_lvar(new_unique_name((char *)".L.retaddr"),
                                           ty_long);
            }
            Node *body = compound_stmt(&t2, t2);
            fn->fn_body = body;
            /* The list of the locals ran from the last declared to the first:
             * turned around, the parameters are at its head. */
            fn->locals = NULL;
            while (locals) {
                Obj *next = locals->next;
                locals->next = fn->locals;
                fn->locals = locals;
                locals = next;
            }
            /* Which locals live in a register is known now that the whole
             * function is read, and one that does keeps no slot: the frame is
             * laid out again for the others. */
            plan_registers(fn);
            lay_out_frame(fn);
            leave_scope();
            /* resolve gotos */
            for (struct GotoRef *g = gotos; g; g = g->next) {
                Node *found = NULL;
                for (struct LabelDef *l = labels; l; l = l->next) {
                    if (strcmp(l->name, g->name) == 0) {
                        found = l->node;
                        break;
                    }
                }
                if (!found) {
                    error_tok(g->node->tok,
                              strcat2("undefined label '", strcat2(g->name, "'")));
                }
                g->node->label = found->label;
            }
            gotos = NULL;
            labels = NULL;
            fn->fn_body = body;
            plan_inline(fn);
            fn->is_extern_proto = false;
            *rest = t2;
            return;
        }

        /* variable or typedef */
        if (!name) {
            /* e.g. "struct malix_stat { ... };" - type definition only */
            expect_tok(&probe, ";");
            *rest = probe;
            return;
        }

        attrs = decl_attrs;
        parse_attributes(&probe, probe, &attrs);
        /* an aligned attribute on an object: the greater of it and the type's */
        int valign = attrs.align > ty->align ? attrs.align : 0;
        if (is_typedef) {
            push_scope(name->str);
            VarScope *vs = top_scope_var(name->str);
            vs->type_def = ty;
            t = probe;
        } else {
            Obj *existing = find_existing_cur_scope(name->str);
            bool has_init = equal_tok(probe, "=");
            if (existing && existing->is_local) {
                error_tok(name, strcat2("redefinition of '", strcat2(name->str, "'")));
            }
            if (existing && !existing->is_local) {
                /* file-scope redeclaration */
                if (existing->init_data && has_init) {
                    error_tok(name, strcat2("redefinition of '", strcat2(name->str, "'")));
                }
                if (ty->kind == TY_ARRAY && existing->ty->kind == TY_ARRAY &&
                    existing->ty->array_len < 0 && ty->array_len >= 0) {
                    existing->ty = ty;
                } else if (!is_compatible(existing->ty, ty) &&
                           ty->kind != TY_ARRAY && existing->ty->kind != TY_ARRAY) {
                    error_tok(name, strcat2("conflicting types for '", strcat2(name->str, "'")));
                }
                if (ty->align > existing->align) {
                    existing->align = ty->align;
                }
                if (valign > existing->align) {
                    existing->align = valign;
                }
                t = probe;
                if (!is_extern) {
                    /* completes an earlier extern declaration of the same object */
                    existing->is_extern_proto = false;
                    existing->is_definition = true;
                }
                if (has_init) {
                    gvar_apply_init(existing, &t, false);
                }
            } else if (!existing && scope_chain->next != NULL && is_extern) {
                /* block-scope extern: another name for the file-scope object */
                VarScope *vs = find_var(name->str);
                Obj *outer = vs ? vs->var : NULL;
                if (!outer) {
                    outer = create_gvar(name->str, ty);
                    outer->is_definition = false;
                    outer->is_extern_proto = true;
                } else {
                    push_scope(name->str);
                    top_scope_var(name->str)->var = outer;
                }
                t = probe;
            } else if (!existing && scope_chain->next != NULL && is_static) {
                /* static local: unique global symbol, visible under its
                 * source name for the rest of the block */
                Obj *var = create_gvar(new_unique_name((char *)".L.static"), ty);
                var->is_static = true;
                if (valign) {
                    var->align = valign;
                }
                if (has_init) {
                    t = probe;
                    gvar_apply_init(var, &t, false);
                } else {
                    t = probe;
                    var->sec = SEC_BSS;
                }
                push_scope(name->str);
                top_scope_var(name->str)->var = var;
            } else if (!existing && scope_chain->next != NULL) {
                /* local variable */
                if (valign > 16) {
                    /* the frame is 16-byte aligned at x29; more cannot be
                     * promised to a slot inside it */
                    error_tok(name, "aligned on a local variable is not supported "
                                    "beyond 16");
                }
                if (has_init && ty->kind == TY_ARRAY && ty->array_len < 0) {
                    /* inferred-length array: size it from its initializer
                     * BEFORE allocating the stack slot (parse the init
                     * twice; harmless and deterministic) */
                    Token *t2 = probe;
                    t2 = t2->next; /* '=' */
                    Initializer *tmp = initializer(&t2, t2, ty, NULL);
                    if (tmp->ty && tmp->ty->array_len >= 0) {
                        ty = tmp->ty;
                    }
                }
                Obj *var = create_lvar(name->str, ty);
                if (has_init) {
                    t = probe;
                    t = t->next; /* '=' */
                    Node *initn = lvar_initializer(&t, t, var);
                    stmt_list_append(out_head, out_tail, initn);
                } else {
                    t = probe;
                }
            } else if (!existing) {
                Obj *var = create_gvar(name->str, ty);
                var->is_static = is_static;
                if (valign) {
                    var->align = valign;
                }
                /* "extern T x;" only declares: some other translation unit
                 * defines it ("extern T x = e;" is a definition) */
                var->is_extern_proto = is_extern && !has_init;
                var->is_definition = !var->is_extern_proto;
                if (has_init) {
                    t = probe;
                    gvar_apply_init(var, &t, false);
                } else {
                    t = probe;
                    var->sec = SEC_BSS;
                }
            } else {
                error_tok(name, "internal error: unhandled declaration case");
            }
        }

        if (equal_tok(t, ",")) {
            t = t->next;
            continue;
        }
        break;
    } while (true);

    expect_tok(&t, ";");
    *rest = t;
    (void)saw_qual;
}

/* ================= expressions ================= */

/* node-level decay: arrays and functions become pointers */
static Node *decay_node(Node *n) {
    if (n->ty->kind == TY_ARRAY || n->ty->kind == TY_FUNC) {
        Type *pt = pointer_to(n->ty->kind == TY_ARRAY ? n->ty->base : n->ty);
        Node *a = new_unary(ND_ADDR, n, n->tok);
        a->ty = pt;
        return a;
    }
    return n;
}

static Node *new_add(Node *lhs, Node *rhs, Token *t) {
    lhs = decay_node(lhs);
    rhs = decay_node(rhs);

    /* num + num */
    if (is_integer(lhs->ty) && is_integer(rhs->ty)) {
        Node *n = new_binary(ND_ADD, lhs, rhs, t);
        n->ty = common_type(lhs->ty, rhs->ty);
        n->lhs = new_cast(lhs, n->ty);
        n->rhs = new_cast(rhs, n->ty);
        return n;
    }
    /* ptr + num / num + ptr */
    if (is_ptr_like(lhs->ty) && is_integer(rhs->ty)) {
        Type *elem = lhs->ty->base;
        Type *lpt = lhs->ty->kind == TY_ARRAY ? pointer_to(elem) : lhs->ty;
        rhs = new_cast(rhs, ty_long);
        if (elem->size > 1) {
            Node *scale = new_num((int64_t)elem->size, t);
            scale->ty = ty_long;
            rhs = new_binary(ND_MUL, rhs, scale, t);
            rhs->ty = ty_long;
        }
        Node *n = new_binary(ND_ADD, lhs, rhs, t);
        n->ty = lpt;
        return n;
    }
    if (is_integer(lhs->ty) && is_ptr_like(rhs->ty)) {
        return new_add(rhs, lhs, t);
    }
    error_tok(t, "invalid operands to '+'");
    return NULL;
}

static Node *new_sub(Node *lhs, Node *rhs, Token *t) {
    lhs = decay_node(lhs);
    rhs = decay_node(rhs);

    if (is_integer(lhs->ty) && is_integer(rhs->ty)) {
        Node *n = new_binary(ND_SUB, lhs, rhs, t);
        n->ty = common_type(lhs->ty, rhs->ty);
        n->lhs = new_cast(lhs, n->ty);
        n->rhs = new_cast(rhs, n->ty);
        return n;
    }
    /* ptr - num */
    if (is_ptr_like(lhs->ty) && is_integer(rhs->ty)) {
        Type *elem = lhs->ty->base;
        Type *lpt = lhs->ty->kind == TY_ARRAY ? pointer_to(elem) : lhs->ty;
        rhs = new_cast(rhs, ty_long);
        if (elem->size > 1) {
            Node *scale = new_num((int64_t)elem->size, t);
            scale->ty = ty_long;
            rhs = new_binary(ND_MUL, rhs, scale, t);
            rhs->ty = ty_long;
        }
        Node *n = new_binary(ND_SUB, lhs, rhs, t);
        n->ty = lpt;
        return n;
    }
    /* ptr - ptr -> element count */
    if (is_ptr_like(lhs->ty) && is_ptr_like(rhs->ty)) {
        Type *elem = lhs->ty->base;
        Node *n = new_binary(ND_SUB, lhs, rhs, t);
        n->ty = ty_long;
        if (elem->size > 1) {
            Node *scale = new_num((int64_t)elem->size, t);
            scale->ty = ty_long;
            n = new_binary(ND_DIV, n, scale, t);
            n->ty = ty_long;
        }
        return n;
    }
    error_tok(t, "invalid operands to '-'");
    return NULL;
}

/* convert both operands and build a binary node */
static Node *new_arith(enum NodeKind kind, Node *lhs, Node *rhs, Token *t) {
    Node *n = new_binary(kind, lhs, rhs, t);
    if (is_integer(lhs->ty) && is_integer(rhs->ty)) {
        n->ty = common_type(lhs->ty, rhs->ty);
        n->lhs = new_cast(lhs, n->ty);
        n->rhs = new_cast(rhs, n->ty);
    } else {
        n->ty = ty_long;
        n->lhs = new_cast(lhs, ty_long);
        n->rhs = new_cast(rhs, ty_long);
    }
    return n;
}

static Node *new_compare(enum NodeKind kind, Node *lhs, Node *rhs, Token *t) {
    Node *n = new_binary(kind, lhs, rhs, t);
    n->ty = ty_int;
    if (is_integer(lhs->ty) && is_integer(rhs->ty)) {
        Type *ct = common_type(lhs->ty, rhs->ty);
        n->lhs = new_cast(lhs, ct);
        n->rhs = new_cast(rhs, ct);
    } else {
        n->lhs = new_cast(lhs, ty_ulong);
        n->rhs = new_cast(rhs, ty_ulong);
    }
    return n;
}

static Node *deref(Node *n) {
    if (n->ty->kind != TY_PTR) {
        error_tok(n->tok, "invalid dereference (not a pointer)");
    }
    Node *d = new_unary(ND_DEREF, n, n->tok);
    d->ty = n->ty->base;
    return d;
}

static Node *member_expr(Node *base, Member *mem, Token *t) {
    Node *n = new_node(ND_MEMBER, t);
    n->lhs = base;
    n->member = mem;
    n->ty = mem->ty;
    return n;
}

/* compound assignment: lhs evaluated once; rhs already scaled/converted */
static Node *to_assign(Node *lhs, Node *rhs, Token *t, int akind) {
    Node *n = new_node((enum NodeKind)akind, t);
    n->lhs = lhs;
    n->rhs = rhs;
    n->ty = lhs->ty;
    return n;
}

static Node *assign(Token **rest, Token *t) {
    Node *lhs = conditional(&t, t);

    if (equal_tok(t, "=")) {
        Node *rhs = assign(&t, t->next);
        if (!is_scalar(lhs->ty) && !is_struct_type(lhs->ty)) {
            error_tok(t, "invalid assignment target");
        }
        if (!value_fits_type(lhs->ty, rhs->ty)) {
            error_tok(t, types_given("incompatible types when assigning ", lhs->ty, rhs->ty));
        }
        if (!is_struct_type(lhs->ty)) {
            rhs = new_cast(rhs, lhs->ty);
        }
        Node *n = new_binary(ND_ASSIGN, lhs, rhs, t);
        n->ty = lhs->ty;
        *rest = t;
        return n;
    }

    /* compound assignments: lhs is evaluated once by codegen */
    int akind = -1;
    if (equal_tok(t, "+=")) { akind = ND_A_ADD; }
    else if (equal_tok(t, "-=")) { akind = ND_A_SUB; }
    else if (equal_tok(t, "*=")) { akind = ND_A_MUL; }
    else if (equal_tok(t, "/=")) { akind = ND_A_DIV; }
    else if (equal_tok(t, "%=")) { akind = ND_A_MOD; }
    else if (equal_tok(t, "&=")) { akind = ND_A_AND; }
    else if (equal_tok(t, "|=")) { akind = ND_A_OR; }
    else if (equal_tok(t, "^=")) { akind = ND_A_XOR; }
    else if (equal_tok(t, "<<=")) { akind = ND_A_SHL; }
    else if (equal_tok(t, ">>=")) { akind = ND_A_SHR; }

    if (akind != -1) {
        Node *rhs = assign(&t, t->next);
        *rest = t;
        if (akind == ND_A_ADD) {
            Node *sum = new_add(lhs, rhs, t);
            return to_assign(lhs, sum->rhs, t, ND_A_ADD);
        }
        if (akind == ND_A_SUB) {
            Node *diff = new_sub(lhs, rhs, t);
            return to_assign(lhs, diff->rhs, t, ND_A_SUB);
        }
        if (akind == ND_A_SHL || akind == ND_A_SHR) {
            /* rhs keeps its own type; lhs drives the result width */
            rhs = new_cast(rhs, ty_long);
            return to_assign(lhs, rhs, t, akind);
        }
        Node *tmp = NULL;
        if (akind == ND_A_MUL) { tmp = new_arith(ND_MUL, lhs, rhs, t); }
        else if (akind == ND_A_DIV) { tmp = new_arith(ND_DIV, lhs, rhs, t); }
        else if (akind == ND_A_MOD) { tmp = new_arith(ND_MOD, lhs, rhs, t); }
        else if (akind == ND_A_AND) { tmp = new_arith(ND_AND, lhs, rhs, t); }
        else if (akind == ND_A_OR) { tmp = new_arith(ND_OR, lhs, rhs, t); }
        else if (akind == ND_A_XOR) { tmp = new_arith(ND_XOR, lhs, rhs, t); }
        if (!tmp) {
            error_tok(t, "internal error: bad compound assignment");
        }
        return to_assign(lhs, tmp->rhs, t, akind);
    }

    /* plain expression (no assignment operator) */
    *rest = t;
    return lhs;
}

static Node *conditional(Token **rest, Token *t) {
    Node *cond = logor(&t, t);

    if (!equal_tok(t, "?")) {
        *rest = t;
        return cond;
    }
    Node *n = new_node(ND_COND, t);
    t = t->next;
    n->cond = cond;
    n->cond = new_cast(n->cond, ty_bool);
    n->then_s = expr(&t, t);
    expect_tok(&t, ":");
    n->els = conditional(&t, t);

    Type *t1 = decay_node(n->then_s)->ty;
    Type *t2 = decay_node(n->els)->ty;
    /* a struct or a union on one side only, or one of another type: the
     * two would be read alike */
    if (!value_fits_type(t1, t2)) {
        error_tok(t, "type mismatch in conditional expression");
    }
    if (is_integer(t1) && is_integer(t2)) {
        Type *ct = common_type(t1, t2);
        n->then_s = new_cast(n->then_s, ct);
        n->els = new_cast(n->els, ct);
        n->ty = ct;
    } else {
        n->ty = t1;
    }
    *rest = t;
    return n;
}

static Node *logor(Token **rest, Token *t) {
    Node *lhs = logand(&t, t);
    for (;;) {
        Token *start = t;
        if (equal_tok(t, "||")) {
            Node *rhs = logand(&t, t->next);
            lhs = new_binary(ND_OROR, lhs, rhs, start);
            lhs->ty = ty_int;
            lhs->lhs = new_cast(lhs->lhs, ty_bool);
            lhs->rhs = new_cast(lhs->rhs, ty_bool);
            continue;
        }
        *rest = t;
        return lhs;
    }
}

static Node *logand(Token **rest, Token *t) {
    Node *lhs = bitor_(&t, t);
    for (;;) {
        Token *start = t;
        if (equal_tok(t, "&&")) {
            Node *rhs = bitor_(&t, t->next);
            lhs = new_binary(ND_ANDAND, lhs, rhs, start);
            lhs->ty = ty_int;
            lhs->lhs = new_cast(lhs->lhs, ty_bool);
            lhs->rhs = new_cast(lhs->rhs, ty_bool);
            continue;
        }
        *rest = t;
        return lhs;
    }
}

static Node *bitor_(Token **rest, Token *t) {
    Node *lhs = bitxor(&t, t);
    for (;;) {
        Token *start = t;
        if (equal_tok(t, "|") && !(t->next && equal_tok(t->next, "|"))) {
            lhs = new_arith(ND_OR, lhs, bitxor(&t, t->next), start);
            continue;
        }
        *rest = t;
        return lhs;
    }
}

static Node *bitxor(Token **rest, Token *t) {
    Node *lhs = bitand_(&t, t);
    for (;;) {
        Token *start = t;
        if (equal_tok(t, "^")) {
            lhs = new_arith(ND_XOR, lhs, bitand_(&t, t->next), start);
            continue;
        }
        *rest = t;
        return lhs;
    }
}

static Node *bitand_(Token **rest, Token *t) {
    Node *lhs = equality(&t, t);
    for (;;) {
        Token *start = t;
        if (equal_tok(t, "&") && !(t->next && equal_tok(t->next, "&"))) {
            lhs = new_arith(ND_AND, lhs, equality(&t, t->next), start);
            continue;
        }
        *rest = t;
        return lhs;
    }
}

static Node *equality(Token **rest, Token *t) {
    Node *lhs = relational(&t, t);
    for (;;) {
        Token *start = t;
        if (equal_tok(t, "==")) {
            lhs = new_compare(ND_EQ, lhs, relational(&t, t->next), start);
            continue;
        }
        if (equal_tok(t, "!=")) {
            lhs = new_compare(ND_NE, lhs, relational(&t, t->next), start);
            continue;
        }
        *rest = t;
        return lhs;
    }
}

static Node *relational(Token **rest, Token *t) {
    Node *lhs = shift(&t, t);
    for (;;) {
        Token *start = t;
        if (equal_tok(t, "<")) {
            lhs = new_compare(ND_LT, lhs, shift(&t, t->next), start);
            continue;
        }
        if (equal_tok(t, "<=")) {
            lhs = new_compare(ND_LE, lhs, shift(&t, t->next), start);
            continue;
        }
        if (equal_tok(t, ">")) {
            Node *rhs = shift(&t, t->next);
            lhs = new_compare(ND_LT, rhs, lhs, start);
            continue;
        }
        if (equal_tok(t, ">=")) {
            Node *rhs = shift(&t, t->next);
            lhs = new_compare(ND_LE, rhs, lhs, start);
            continue;
        }
        *rest = t;
        return lhs;
    }
}

static Node *shift(Token **rest, Token *t) {
    Node *lhs = add(&t, t);
    for (;;) {
        Token *start = t;
        /* Each operand is promoted before the shift (C11 6.5.7p3) and the
         * result has the promoted type of the left one: a char or short
         * from memory must not be shifted in its own narrow width, which
         * cut (uint8_t)0x12 << 4 down to 0x20. */
        Type *lty = is_integer(lhs->ty) && lhs->ty->size < 4 ? ty_int : lhs->ty;
        if (equal_tok(t, "<<")) {
            Node *rhs = add(&t, t->next);
            Node *n = new_binary(ND_SHL, lhs, rhs, start);
            n->ty = lty;
            n->lhs = new_cast(lhs, lty);
            n->rhs = new_cast(rhs, ty_long);
            lhs = n;
            continue;
        }
        if (equal_tok(t, ">>")) {
            Node *rhs = add(&t, t->next);
            Node *n = new_binary(ND_SHR, lhs, rhs, start);
            n->ty = lty;
            n->lhs = new_cast(lhs, lty);
            n->rhs = new_cast(rhs, ty_long);
            lhs = n;
            continue;
        }
        *rest = t;
        return lhs;
    }
}

static Node *add(Token **rest, Token *t) {
    Node *lhs = mul(&t, t);
    for (;;) {
        Token *start = t;
        if (equal_tok(t, "+")) {
            lhs = new_add(lhs, mul(&t, t->next), start);
            continue;
        }
        if (equal_tok(t, "-")) {
            lhs = new_sub(lhs, mul(&t, t->next), start);
            continue;
        }
        *rest = t;
        return lhs;
    }
}

static Node *mul(Token **rest, Token *t) {
    Node *lhs = cast_expr(&t, t);
    for (;;) {
        Token *start = t;
        if (equal_tok(t, "*")) {
            lhs = new_arith(ND_MUL, lhs, cast_expr(&t, t->next), start);
            continue;
        }
        if (equal_tok(t, "/")) {
            lhs = new_arith(ND_DIV, lhs, cast_expr(&t, t->next), start);
            continue;
        }
        if (equal_tok(t, "%")) {
            lhs = new_arith(ND_MOD, lhs, cast_expr(&t, t->next), start);
            continue;
        }
        *rest = t;
        return lhs;
    }
}


/* cast / unary / postfix / primary */

static Node *cast_expr(Token **rest, Token *t) {
    /* cast: '(' typename ')' followed by a cast-expression */
    if (equal_tok(t, "(") && is_typename(t->next)) {
        Token *save = t;
        Token *probe = t->next;
        Type *ty = basetype(&probe, probe);
        ty = abstract_declarator(&probe, ty);
        if (equal_tok(probe, ")")) {
            Token *after = probe->next;
            if (equal_tok(after, "{")) {
                /* a compound literal, not a cast */
                return compound_literal(rest, after, ty, t);
            }
            /* must be followed by an expression (not e.g. ';' or operator) */
            if (!equal_tok(after, ";") && !equal_tok(after, ")") &&
                !equal_tok(after, ",") && !equal_tok(after, "]") &&
                !equal_tok(after, "?") && !equal_tok(after, ":") &&
                !equal_tok(after, "=") && !equal_tok(after, "}") &&
                !equal_tok(after, "&&") && !equal_tok(after, "||")) {
                Node *lhs = cast_expr(&after, after);
                Node *n = new_cast(lhs, ty);
                *rest = after;
                return n;
            }
        }
        t = save;
    }
    return unary(rest, t);
}

static Node *unary(Token **rest, Token *t) {
    if (equal_tok(t, "+")) {
        Node *n = cast_expr(rest, t->next);
        if (!is_scalar(n->ty)) {
            error_tok(t, "invalid operand to unary '+'");
        }
        return n;
    }
    if (equal_tok(t, "-")) {
        Node *n = new_unary(ND_NEG, cast_expr(&t, t->next), t);
        n->ty = n->lhs->ty;
        if (!is_integer(n->ty)) {
            n->ty = ty_long;
            n->lhs = new_cast(n->lhs, ty_long);
        }
        if (n->ty->size < 4) {
            n->ty = ty_int;
            n->lhs = new_cast(n->lhs, ty_int);
        }
        *rest = t;
        return n;
    }
    if (equal_tok(t, "~")) {
        Node *n = new_unary(ND_BNOT, cast_expr(&t, t->next), t);
        if (!is_integer(n->lhs->ty)) {
            error_tok(t, "invalid operand to '~'");
        }
        if (n->lhs->ty->size < 4) {
            n->lhs = new_cast(n->lhs, ty_int);
        }
        n->ty = n->lhs->ty;
        *rest = t;
        return n;
    }
    if (equal_tok(t, "!")) {
        Node *n = new_unary(ND_NOT, cast_expr(&t, t->next), t);
        n->lhs = new_cast(n->lhs, ty_bool);
        n->ty = ty_int;
        *rest = t;
        return n;
    }
    if (equal_tok(t, "&")) {
        Node *n = cast_expr(&t, t->next);
        if (n->kind == ND_VAR) {
            /* the address is out there: the variable is where it is */
            n->var->addr_taken = true;
        }
        Node *a = new_unary(ND_ADDR, n, t);
        a->ty = pointer_to(n->ty);
        *rest = t;
        return a;
    }
    if (equal_tok(t, "*")) {
        Node *n = cast_expr(&t, t->next);
        /* an array decays to a pointer to its first element first */
        n = deref(decay_node(n));
        *rest = t;
        return n;
    }
    if (equal_tok(t, "++")) {
        Node *n = cast_expr(&t, t->next);
        Node *one = new_num(1, t);
        one->ty = ty_int;
        Node *sum = new_add(n, one, t);
        Node *a = to_assign(n, sum->rhs, t, ND_A_ADD);
        a->ty = n->ty;
        *rest = t;
        return a;
    }
    if (equal_tok(t, "--")) {
        Node *n = cast_expr(&t, t->next);
        Node *one = new_num(1, t);
        one->ty = ty_int;
        Node *diff = new_sub(n, one, t);
        Node *a = to_assign(n, diff->rhs, t, ND_A_SUB);
        a->ty = n->ty;
        *rest = t;
        return a;
    }
    if (equal_tok(t, "sizeof")) {
        /* sizeof(type) or sizeof expr */
        if (equal_tok(t->next, "(") && is_typename(t->next->next)) {
            Token *save = tok;
            (void)save;
            Token *probe = t->next->next;
            Type *ty = basetype(&probe, probe);
            ty = abstract_declarator(&probe, ty);
            if (equal_tok(probe, ")")) {
                if ((ty->kind == TY_STRUCT || ty->kind == TY_UNION ||
                     ty->kind == TY_ENUM) && !ty->is_complete) {
                    error_tok(t, "sizeof incomplete type");
                }
                Node *n = new_num((int64_t)ty->size, t);
                n->ty = ty_ulong;
                *rest = probe->next;
                return n;
            }
        }
        Node *n = unary(&t, t->next);
        Type *ty = n->ty;
        Node *sz = new_num((int64_t)ty->size, t);
        sz->ty = ty_ulong;
        *rest = t;
        return sz;
    }
    if (equal_tok(t, "_Alignof")) {
        if (equal_tok(t->next, "(") && is_typename(t->next->next)) {
            Token *probe = t->next->next;
            Type *ty = basetype(&probe, probe);
            ty = abstract_declarator(&probe, ty);
            expect_tok(&probe, ")");
            Node *n = new_num((int64_t)ty->align, t);
            n->ty = ty_ulong;
            *rest = probe;
            return n;
        }
        error_tok(t, "expected a type after _Alignof");
    }
    return postfix(rest, t);
}

static Node *funcall(Token **rest, Token *t, Node *fn) {
    Node head;
    Node *tail = &head;
    head.next = NULL;
    int nargs = 0;

    t = t->next; /* past '(' */
    while (!equal_tok(t, ")")) {
        if (t->kind == TK_EOF) {
            error_tok(t, "unterminated call");
        }
        if (nargs > 0) {
            expect_tok(&t, ",");
        }
        Node *arg = assign(&t, t);
        tail->next = arg;
        tail = arg;
        nargs++;
    }
    expect_tok(&t, ")");

    /* Only a plain function name is a direct call.  Any other expression
     * of function type -- "(*fp)", a cast -- names the function through the
     * pointer value it evaluates to. */
    bool is_ptr_call = !(fn->kind == ND_VAR && fn->var->is_function);
    Type *ftype = fn->ty->kind == TY_FUNC ? fn->ty : fn->ty->base;
    int nproto = ftype->nparams;

    /* argument type adjustment into a fresh list */
    Node nhead;
    Node *ntail = &nhead;
    nhead.next = NULL;
    int i = 0;
    for (Node *arg = head.next; arg;) {
        Node *next = arg->next;
        Type *target = NULL;
        if (i < nproto) {
            target = ftype->params[i];
        }
        if (target) {
            if (target->kind == TY_ARRAY) {
                target = pointer_to(target->base);
            }
            if (!is_scalar(target) && !is_struct_type(target)) {
                error_tok(arg->tok, "unsupported parameter type");
            }
            /* The argument must be of the parameter's type: a struct or a
             * union of another type, or one where a scalar is looked for,
             * would be read by the callee as something it is not. */
            if (!value_fits_type(target, arg->ty)) {
                char *of = (fn->kind == ND_VAR && fn->var->name)
                             ? strcat2((char *)" of '", strcat2(fn->var->name, (char *)"'"))
                             : (char *)"";
                error_tok(arg->tok, strcat2(strcat2((char *)"incompatible type for argument ",
                                                   i2s((long)(i + 1))), of));
            }
            if (is_struct_type(target)) {
                arg = struct_arg_copy(arg);
            } else {
                arg = new_cast(arg, target);
            }
        } else {
            /* variadic / unprototyped: default argument promotions */
            if (is_struct_type(arg->ty)) {
                arg = struct_arg_copy(arg);
            } else if (is_integer(arg->ty) && arg->ty->size < 4) {
                arg = new_cast(arg, ty_int);
            }
        }
        ntail->next = arg;
        ntail = arg;
        arg = next;
        i++;
    }
    ntail->next = NULL;

    Node *n = new_node(is_ptr_call ? ND_CALLPTR : ND_CALL, fn->tok);
    n->lhs = fn;
    n->ty = ftype->ret;
    n->args = nhead.next;
    n->val = nargs;
    if (ftype->ret->kind == TY_STRUCT || ftype->ret->kind == TY_UNION) {
        /* the callee receives its address in x8 and returns it in x0 */
        n->ret_buf = create_lvar(new_unique_name((char *)".L.ret"), ftype->ret);
    }
    if (n->kind == ND_CALL && fn->var->can_inline) {
        Node *inl = try_inline(fn->var, n);
        *rest = t;
        return inl;
    }
    *rest = t;
    return n;
}

/* Structs travel by reference to a copy: the caller copies the argument
 * into a temporary of its own frame and passes the copy's address (a
 * callee that gets the address of a local cannot have it overwritten
 * behind its back), and a returned struct is written to a buffer of the
 * caller's frame whose address goes in x8.  mcc code agrees with itself;
 * nothing in the gcc-built runtime takes or returns a struct by value. */
static Node *struct_arg_copy(Node *arg) {
    Token *t = arg->tok;
    Obj *tmp = create_lvar(new_unique_name((char *)".L.arg"), arg->ty);
    Node *dst = new_var_node(tmp, t);
    Node *copy = new_binary(ND_ASSIGN, dst, arg, t);
    copy->ty = arg->ty;
    Node *addr = new_unary(ND_ADDR, new_var_node(tmp, t), t);
    addr->ty = pointer_to(arg->ty);
    Node *n = new_binary(ND_COMMA, copy, addr, t);
    n->ty = addr->ty;
    n->ret_buf = tmp; /* says the argument is a struct, and where its copy is */
    return n;
}

static Node *postfix(Token **rest, Token *t) {
    Node *n = primary(&t, t);

    for (;;) {
        if (equal_tok(t, "(") && n->ty->kind == TY_FUNC) {
            n = funcall(&t, t, n);
            continue;
        }
        if (equal_tok(t, "(") && n->ty->kind == TY_PTR &&
            n->ty->base->kind == TY_FUNC) {
            n = funcall(&t, t, n);
            continue;
        }
        if (equal_tok(t, "(") && n->ty->kind != TY_FUNC &&
            !(n->ty->kind == TY_PTR && n->ty->base->kind == TY_FUNC)) {
            error_tok(t, "call of non-function");
        }
        if (equal_tok(t, "[")) {
            Node *idx = expr(&t, t->next);
            expect_tok(&t, "]");
            Node *ptr = new_add(n, idx, t);
            n = deref(ptr);
            continue;
        }
        if (equal_tok(t, ".")) {
            if (n->ty->kind != TY_STRUCT && n->ty->kind != TY_UNION) {
                error_tok(t, "expected a struct or union");
            }
            if (!n->ty->is_complete) {
                error_tok(t, "incomplete struct type");
            }
            Token *mt = t->next;
            if (mt->kind != TK_IDENT) {
                error_tok(mt, "expected a member name");
            }
            Member *m = find_member(n->ty, mt->str);
            if (!m) {
                error_tok(mt, strcat2("no member named '", strcat2(mt->str, "'")));
            }
            n = member_expr(n, m, t);
            t = mt->next;
            continue;
        }
        if (equal_tok(t, "->")) {
            if (n->ty->kind != TY_PTR ||
                (n->ty->base->kind != TY_STRUCT && n->ty->base->kind != TY_UNION)) {
                error_tok(t, "expected a pointer to struct or union");
            }
            Type *st = n->ty->base;
            if (!st->is_complete) {
                error_tok(t, "dereferencing pointer to incomplete type");
            }
            Token *mt = t->next;
            if (mt->kind != TK_IDENT) {
                error_tok(mt, "expected a member name");
            }
            Member *m = find_member(st, mt->str);
            if (!m) {
                error_tok(mt, strcat2("no member named '", strcat2(mt->str, "'")));
            }
            Node *d = deref(n);
            n = member_expr(d, m, t);
            t = mt->next;
            continue;
        }
        if (equal_tok(t, "++")) {
            Node *one = new_num(1, t);
            one->ty = ty_int;
            Node *sum = new_add(n, one, t);
            Node *a = to_assign(n, sum->rhs, t, ND_A_ADD);
            a->ty = n->ty;
            /* postfix: value is the OLD value; codegen handles this via
             * ND_A_ADD with kind flag on node: we use a wrapper node */
            Node *wrapper = new_node(ND_POST_INCDEC, t);
            wrapper->lhs = a;
            wrapper->ty = n->ty;
            n = wrapper;
            t = t->next;
            continue;
        }
        if (equal_tok(t, "--")) {
            Node *one = new_num(1, t);
            one->ty = ty_int;
            Node *diff = new_sub(n, one, t);
            Node *a = to_assign(n, diff->rhs, t, ND_A_SUB);
            a->ty = n->ty;
            Node *wrapper = new_node(ND_POST_INCDEC, t);
            wrapper->lhs = a;
            wrapper->ty = n->ty;
            n = wrapper;
            t = t->next;
            continue;
        }
        break;
    }

    *rest = t;
    return n;
}

static Obj *create_string_lit(Token *t) {
    Obj *lit = find_string_lit(t->str, t->cnt);
    if (lit) {
        return lit;
    }
    char *name = strcat2((char *)".L.str.", i2s((long)str_lit_count));
    str_lit_count++;
    Type *ty = array_of(ty_char, t->cnt + 1);
    Obj *v = new_var(name, ty, false);
    v->is_string_lit = true;
    v->is_definition = true;
    v->sec = SEC_RODATA;
    v->init_size = t->cnt + 1;
    v->init_data = (char *)xmalloc((size_t)t->cnt + 1);
    memcpy(v->init_data, t->str, (size_t)t->cnt);
    v->init_data[t->cnt] = '\0';
    v->align = 1;
    return v;
}

/* __builtin_offsetof(type, member-designator): a constant like offsetof in
 * <stddef.h>, read straight off the type's layout */
static Node *builtin_offsetof(Token **rest, Token *t) {
    Token *t2 = t->next->next;
    Type *ty = basetype(&t2, t2);
    ty = abstract_declarator(&t2, ty);
    expect_tok(&t2, ",");
    int64_t off = 0;
    /* the designator starts with a bare member name */
    if ((ty->kind != TY_STRUCT && ty->kind != TY_UNION) || t2->kind != TK_IDENT) {
        error_tok(t2, "expected a member name");
    }
    Member *first = find_member(ty, t2->str);
    if (!first) {
        error_tok(t2, strcat2("no member named '", strcat2(t2->str, "'")));
    }
    off += first->offset;
    ty = first->ty;
    t2 = t2->next;
    for (;;) {
        if (equal_tok(t2, ".")) {
            Token *mt = t2->next;
            if ((ty->kind != TY_STRUCT && ty->kind != TY_UNION) || mt->kind != TK_IDENT) {
                error_tok(mt, "expected a member name");
            }
            Member *m = find_member(ty, mt->str);
            if (!m) {
                error_tok(mt, strcat2("no member named '", strcat2(mt->str, "'")));
            }
            off += m->offset;
            ty = m->ty;
            t2 = mt->next;
        } else if (equal_tok(t2, "[")) {
            Token *t3 = t2->next;
            if (ty->kind != TY_ARRAY) {
                error_tok(t2, "subscripted value is not an array");
            }
            Node *e = constant_expr(&t3, t3);
            expect_tok(&t3, "]");
            off += const_eval(e) * ty->base->size;
            ty = ty->base;
            t2 = t3;
        } else {
            break;
        }
    }
    expect_tok(&t2, ")");
    Node *n = new_num(off, t);
    n->ty = ty_ulong;
    *rest = t2;
    return n;
}

/* __builtin_va_start(ap[, last]), __builtin_va_arg(ap, type),
 * __builtin_va_end(ap) and __builtin_va_copy(dst, src): the callee side of
 * a variadic function (<stdarg.h> maps the standard names onto these).
 * va_list is one element of { next register slot, next stack slot,
 * register slots left }, as stdarg.h defines it. */
static Node *va_builtin(Token **rest, Token *t) {
    enum NodeKind kind;
    if (strcmp(t->str, "__builtin_va_start") == 0) {
        kind = ND_VA_START;
    } else if (strcmp(t->str, "__builtin_va_end") == 0) {
        kind = ND_VA_END;
    } else if (strcmp(t->str, "__builtin_va_copy") == 0) {
        kind = ND_VA_COPY;
    } else if (strcmp(t->str, "__builtin_va_arg") == 0) {
        kind = ND_VA_ARG;
    } else {
        return NULL;
    }
    /* only va_start needs a variadic function: va_arg also serves the
     * vprintf-style functions that consume a list their caller started */
    if (kind == ND_VA_START && (!cur_fn || !cur_fn->ty->is_varargs)) {
        error_tok(t, "va_start used outside a variadic function");
    }
    Token *t2 = t->next->next; /* past the '(' */
    if (kind == ND_VA_ARG) {
        Node *ap = assign(&t2, t2);
        expect_tok(&t2, ",");
        Type *ty = basetype(&t2, t2);
        ty = abstract_declarator(&t2, ty);
        expect_tok(&t2, ")");
        if (!is_scalar(ty) || ty->kind == TY_ARRAY) {
            error_tok(t, "va_arg: only integer and pointer types are supported");
        }
        if (is_integer(ty) && ty->size < 4) {
            ty = ty_int; /* the call promoted it to int */
        }
        Node *n = new_unary(kind, ap, t);
        n->ty = ty;
        *rest = t2;
        return n;
    }
    Node *first = assign(&t2, t2);
    Node *second = NULL;
    if (equal_tok(t2, ",")) {
        Token *t3 = t2->next;
        second = assign(&t3, t3);
        t2 = t3;
    }
    expect_tok(&t2, ")");
    if (kind == ND_VA_COPY && !second) {
        error_tok(t, "va_copy takes two va_lists");
    }
    Node *n = new_node(kind, t);
    n->lhs = first;
    n->rhs = second;
    n->ty = ty_void;
    *rest = t2;
    return n;
}

static Node *primary(Token **rest, Token *t) {
    if (equal_ident(t, "__builtin_offsetof") && equal_tok(t->next, "(")) {
        return builtin_offsetof(rest, t);
    }
    if (t->kind == TK_IDENT && equal_tok(t->next, "(")) {
        Node *n = va_builtin(rest, t);
        if (n) {
            return n;
        }
    }
    if (equal_tok(t, "(")) {
        if (equal_tok(t->next, "{")) {
            error_tok(t, "GNU statement expressions are not supported");
        }
        Node *n = expr(&t, t->next);
        expect_tok(&t, ")");
        *rest = t;
        return n;
    }
    if (t->kind == TK_NUM) {
        Node *n = new_node(ND_NUM, t);
        n->val = t->val;
        /* literal typing: suffix first, then value magnitude */
        int64_t v = t->val;
        if (t->suf_u && t->suf_l) {
            n->ty = ty_ulong;
        } else if (t->suf_l) {
            n->ty = ty_long;
        } else if (t->suf_u) {
            n->ty = (v <= 4294967295LL) ? ty_uint : ty_ulong;
        } else if (v >= -2147483648LL && v <= 2147483647LL) {
            n->ty = ty_int;
        } else if (v >= 0 && v <= 4294967295LL) {
            n->ty = ty_uint;
        } else {
            n->ty = ty_long;
        }
        *rest = t->next;
        return n;
    }
    if (t->kind == TK_STR) {
        /* collect adjacent string literals first, then dedupe */
        int total = t->cnt;
        for (Token *nt = t->next; nt && nt->kind == TK_STR; nt = nt->next) {
            total += nt->cnt;
        }
        char *merged = (char *)xmalloc((size_t)total + 1);
        int pos = 0;
        for (Token *nt = t; nt && nt->kind == TK_STR; nt = nt->next) {
            memcpy(merged + pos, nt->str, (size_t)nt->cnt);
            pos += nt->cnt;
        }
        merged[total] = '\0';
        Token merged_tok;
        merged_tok = *t;
        merged_tok.str = merged;
        merged_tok.cnt = total;
        Obj *lit = create_string_lit(&merged_tok);
        Node *n = new_node(ND_VAR, t);
        n->var = lit;
        n->ty = lit->ty;
        *rest = t->next;
        while ((*rest)->kind == TK_STR) {
            *rest = (*rest)->next;
        }
        return n;
    }
    if (t->kind == TK_IDENT) {
        VarScope *vs = find_var(t->str);
        if (vs) {
            if (vs->var) {
                Node *n = new_node(ND_VAR, t);
                n->var = vs->var;
                n->ty = vs->var->is_function && !vs->var->is_definition
                            ? vs->var->ty
                            : vs->var->ty;
                *rest = t->next;
                return n;
            }
            if (vs->enum_ty) {
                Node *n = new_node(ND_NUM, t);
                n->val = vs->enum_val;
                n->ty = vs->enum_ty;
                *rest = t->next;
                return n;
            }
        }
        /* A function nothing has declared is not C, and has not been since
         * C99.  Taken as one returning int, a call to it came to a symbol
         * nothing defined while the definition stood further down the file,
         * and the link failed on it */
        if (equal_tok(t->next, "(")) {
            error_tok(t, strcat2("implicit declaration of function '", strcat2(t->str, "'")));
        }
        error_tok(t, strcat2("undefined variable '", strcat2(t->str, "'")));
    }
    if (equal_tok(t, "sizeof") || equal_tok(t, "_Alignof")) {
        error_tok(t, "unexpected keyword");
    }
    error_tok(t, "expected an expression");
    return NULL;
}

/* ================= statements ================= */

static int uniq_counter;

static char *uniq_label(char *prefix) {
    uniq_counter++;
    return strcat2(prefix, i2s((long)uniq_counter));
}

static char *goto_label_name(char *name) {
    return strcat2(strcat2((char *)".L.lbl.", name),
                   strcat2((char *)".", i2s((long)cur_fn_uid)));
}

static Node *brk_label;
static Node *cont_label;
static Node *case_tail_holder; /* last case node of current switch */

static Node *stmt(Token **rest, Token *t);

static Node *compound_stmt(Token **rest, Token *start) {
    Node *n = new_node(ND_BLOCK, start);
    n->ty = ty_void;
    enter_scope();

    Node head;
    Node *tail = &head;
    head.next = NULL;

    Token *t = start->next; /* past '{' */
    while (!equal_tok(t, "}")) {
        if (t->kind == TK_EOF) {
            error_tok(t, "unexpected end of file in block");
        }
        if ((is_typename(t) || is_attribute(t) || is_keyword(t, "_Static_assert")) &&
            !equal_tok(t->next, ":")) {
            declaration(&t, t, &head.next, &tail);
            continue;
        }
        Node *s = stmt(&t, t);
        stmt_list_append(&head.next, &tail, s);
    }
    n->body = head.next;
    *rest = t->next; /* past '}' */
    leave_scope();
    return n;
}

/* ---- __asm__ ---- */

/* what an operand of __asm__ does: it is written, read, or both */
#define ASMOP_OUT   1
#define ASMOP_IN    2
#define ASMOP_INOUT 3

/* the operands one statement may have: each has a register of its own */
#define ASM_MAX_OPS 8

/* __asm__, asm or __asm, a qualifier or two, then "(": an identifier named
 * asm followed by anything else is an expression */
static bool is_asm_stmt(Token *t) {
    if (!equal_ident(t, "__asm__") && !equal_ident(t, "asm") && !equal_ident(t, "__asm")) {
        return false;
    }
    Token *next = t->next;
    while (equal_ident(next, "volatile") || equal_ident(next, "__volatile__") ||
           equal_ident(next, "inline") || equal_ident(next, "__inline__")) {
        next = next->next;
    }
    if (equal_ident(next, "goto")) {
        next = next->next;
    }
    return equal_tok(next, "(");
}

/* the first part of the statement: its strings, joined */
static char *asm_template(Token **rest, Token *t) {
    if (t->kind != TK_STR) {
        error_tok(t, "expected the assembly in quotes");
    }
    struct ByteBuf b;
    bb_init(&b);
    Token *s;
    for (s = t; s->kind == TK_STR; s = s->next) {
        if (s->cnt > 0) {
            bb_put(&b, s->str, (size_t)s->cnt);
        }
    }
    bb_put8(&b, 0);
    *rest = s;
    return (char *)b.data;
}

/* "constraint" (expression).  An operand is a general register: "r" is
 * read, "=r" and "=&r" are written, "+r" and "+&r" are both.  The
 * early-clobber mark changes nothing here, as no two operands share a
 * register */
static Node *asm_operand(Token **rest, Token *t, bool output) {
    if (t->kind != TK_STR) {
        error_tok(t, "expected a constraint in quotes, as \"r\", before the operand");
    }
    char *c = t->str;
    int kind = ASMOP_IN;
    bool ok = !strcmp(c, "r");
    if (!ok && output && (!strcmp(c, "=r") || !strcmp(c, "=&r"))) {
        kind = ASMOP_OUT;
        ok = true;
    }
    if (!ok && output && (!strcmp(c, "+r") || !strcmp(c, "+&r"))) {
        kind = ASMOP_INOUT;
        ok = true;
    }
    if (!ok) {
        error_tok(t, strcat2("the constraint \"", strcat2(c, "\" is not supported: an operand is a general "
                           "register, \"r\"; one that is written is \"=r\" or \"=&r\", "
                           "one that is read and written \"+r\" or \"+&r\"")));
    }
    Node *op = new_node(ND_ASMOP, t);
    op->val = kind;
    op->ty = ty_void;
    Token *next = t->next;
    if (!equal_tok(next, "(")) {
        error_tok(next, "expected '(' after the constraint");
    }
    op->lhs = assign(&next, next->next);
    if (!equal_tok(next, ")")) {
        error_tok(next, "expected ')' after the operand");
    }
    Type *ty = op->lhs->ty;
    if (!is_scalar(ty)) {
        error_tok(op->lhs->tok, "an operand of __asm__ is an integer or a pointer");
    }
    if (kind != ASMOP_IN && (!is_integer(ty) && ty->kind != TY_PTR)) {
        error_tok(op->lhs->tok, "an operand that __asm__ writes is an integer or a pointer variable");
    }
    if (kind != ASMOP_IN && op->lhs->kind != ND_VAR && op->lhs->kind != ND_MEMBER &&
        op->lhs->kind != ND_DEREF) {
        error_tok(op->lhs->tok, "an operand that __asm__ writes is a variable, a member or a place a pointer names");
    }
    *rest = next->next;
    return op;
}

/* a clobber that names a general register: x or w and a number */
static bool asm_reg_clobber(char *name) {
    if ((name[0] != 'x' && name[0] != 'w') || !is_digit(name[1])) {
        return false;
    }
    for (char *p = name + 1; *p; p++) {
        if (!is_digit(*p)) {
            return false;
        }
    }
    return true;
}

/* what the statement says it changes besides its operands.  Memory and the
 * flags are nothing to a variable kept in a register, of which no address
 * was ever taken; x19..x28 are where such a variable lives, and a function
 * that clobbers one of them keeps none there; the registers the frame
 * lives in are not allowed */
static void asm_clobber(char *name, Token *t) {
    static const char *const frame[] = {
        "x29", "w29", "fp", "x30", "w30", "lr", "sp", "wsp"
    };
    if (!strcmp(name, "memory") || !strcmp(name, "cc")) {
        return;
    }
    for (int i = 0; i < 8; i++) {
        if (!strcmp(name, frame[i])) {
            error_tok(t, strcat2("'", strcat2(name, "' keeps the frame: __asm__ cannot clobber x29, x30 or sp")));
        }
    }
    if (!asm_reg_clobber(name)) {
        error_tok(t, strcat2("unknown clobber \"", strcat2(name, "\": memory, cc, or a register x0..x30")));
    }
    /* x19..x28 are where a local lives when one is kept in a register: in a
     * function with such a clobber none is */
    if (cur_fn) {
        int n = name[1] - '0';
        if (name[2]) {
            n = n * 10 + (name[2] - '0');
        }
        if (n >= 19 && n <= 28) {
            cur_fn->no_reg_vars = true;
        }
    }
}

/* the operands of one part: "constraint" (expression), comma-separated,
 * up to the ":" or ")" that ends the part */
static Node *asm_operands(Token **rest, Token *t, bool output, int *nops) {
    Node head;
    head.next = NULL;
    Node *tail = &head;
    while (!equal_tok(t, ":") && !equal_tok(t, ")")) {
        Node *op = asm_operand(&t, t, output);
        if (++*nops > ASM_MAX_OPS) {
            error_tok(op->tok, "an __asm__ statement has at most 8 operands");
        }
        tail->next = op;
        tail = op;
        if (equal_tok(t, ",")) {
            t = t->next;
        }
    }
    *rest = t;
    return head.next;
}

/* __asm__ [volatile] ( "assembly" : outputs : inputs : clobbers );
 * A statement is emitted where it stands, with or without volatile, with
 * or without outputs.  The assembly is what the encoder of .S files reads,
 * with "%2" and "%w2" in place of a register, and numeric labels that are
 * the statement's own */
static Node *asm_stmt(Token **rest, Token *t) {
    Node *n = new_node(ND_ASM, t);
    n->ty = ty_void;
    Token *next = t->next;
    while (equal_ident(next, "volatile") || equal_ident(next, "__volatile__") ||
           equal_ident(next, "inline") || equal_ident(next, "__inline__")) {
        next = next->next;
    }
    if (equal_ident(next, "goto")) {
        error_tok(next, "__asm__ goto is not supported: a branch goes through an \"r\" operand");
    }
    if (!equal_tok(next, "(")) {
        error_tok(next, strcat2("expected '(' after '", strcat2(xstrndup(t->loc, (size_t)t->slen), "'")));
    }
    n->asm_text = asm_template(&next, next->next);

    int nops = 0;
    if (equal_tok(next, ":")) {
        n->lhs = asm_operands(&next, next->next, true, &nops);
    }
    if (equal_tok(next, ":")) {
        n->rhs = asm_operands(&next, next->next, false, &nops);
    }
    if (equal_tok(next, ":")) {
        next = next->next;
        while (!equal_tok(next, ")")) {
            if (next->kind != TK_STR) {
                error_tok(next, "expected a clobber in quotes, as \"memory\"");
            }
            asm_clobber(next->str, next);
            next = next->next;
            if (equal_tok(next, ",")) {
                next = next->next;
            }
        }
    }
    if (!equal_tok(next, ")")) {
        error_tok(next, "expected ')' to close __asm__");
    }
    if (!equal_tok(next->next, ";")) {
        error_tok(next->next, "expected ';' after __asm__");
    }
    *rest = next->next->next;
    return n;
}

/* label check: IDENT ':' (but not "default:") */
static bool is_label(Token *t) {
    return t->kind == TK_IDENT && t->next && equal_tok(t->next, ":") &&
           !equal_ident(t, "default");
}

static Node *stmt(Token **rest, Token *t) {
    if (is_asm_stmt(t)) {
        return asm_stmt(rest, t);
    }
    if (equal_tok(t, "return")) {
        Node *n = new_node(ND_RETURN, t);
        Type *ret = cur_fn->ty->ret;
        if (equal_tok(t->next, ";")) {
            if (ret->kind != TY_VOID) {
                /* missing return value: C89 style; produce 0 */
                Node *z = new_num(0, t);
                z->ty = ret;
                n->lhs = z;
            }
            *rest = t->next->next;
            return n;
        }
        Node *e = expr(&t, t->next);
        /* of the type the function was defined to return: a struct or a
         * union of another type would be read by the caller as something
         * it is not */
        if (ret->kind != TY_VOID && !value_fits_type(ret, e->ty)) {
            error_tok(e->tok,
                      strcat2(strcat2("incompatible types when returning type '",
                                      strcat2(type_name(e->ty), "' but '")),
                              strcat2(type_name(ret), "' was defined to return")));
        }
        if (!is_struct_type(ret) && ret->kind != TY_VOID) {
            e = new_cast(e, ret);
        }
        n->lhs = e;
        expect_tok(&t, ";");
        *rest = t;
        return n;
    }
    if (equal_tok(t, "if")) {
        Node *n = new_node(ND_IF, t);
        Token *t2 = t->next;
        expect_tok(&t2, "(");
        Node *c = expr(&t2, t2);
        n->cond = new_cast(c, ty_bool);
        expect_tok(&t2, ")");
        n->then_s = stmt(&t2, t2);
        if (equal_tok(t2, "else")) {
            n->els = stmt(&t2, t2->next);
        }
        *rest = t2;
        return n;
    }
    if (equal_tok(t, "while")) {
        Node *n = new_node(ND_FOR, t);
        Token *t2 = t->next;
        expect_tok(&t2, "(");
        Node *c = expr(&t2, t2);
        n->cond = new_cast(c, ty_bool);
        expect_tok(&t2, ")");
        Node *saved_brk = brk_label;
        Node *saved_cont = cont_label;
        brk_label = new_node(ND_NOP, t);
        brk_label->label = uniq_label((char *)".L.brk.");
        cont_label = new_node(ND_NOP, t);
        cont_label->label = uniq_label((char *)".L.cont.");
        n->body = stmt(&t2, t2);
        n->inc = cont_label;
        n->case_next = cont_label;
        n->els = brk_label; /* reuse: ND_FOR uses els as break label */
        brk_label = saved_brk;
        cont_label = saved_cont;
        *rest = t2;
        return n;
    }
    if (equal_tok(t, "do")) {
        Node *n = new_node(ND_DO, t);
        Node *saved_brk = brk_label;
        Node *saved_cont = cont_label;
        brk_label = new_node(ND_NOP, t);
        brk_label->label = uniq_label((char *)".L.brk.");
        cont_label = new_node(ND_NOP, t);
        cont_label->label = uniq_label((char *)".L.cont.");
        Token *t2 = t->next;
        n->body = stmt(&t2, t2);
        n->case_next = cont_label;
        n->inc = cont_label;
        n->els = brk_label;
        brk_label = saved_brk;
        cont_label = saved_cont;
        expect_tok(&t2, "while");
        expect_tok(&t2, "(");
        Node *c = expr(&t2, t2);
        n->cond = new_cast(c, ty_bool);
        expect_tok(&t2, ")");
        expect_tok(&t2, ";");
        *rest = t2;
        return n;
    }
    if (equal_tok(t, "for")) {
        Node *n = new_node(ND_FOR, t);
        Token *t2 = t->next;
        expect_tok(&t2, "(");
        enter_scope();
        if (!equal_tok(t2, ";")) {
            if (is_typename(t2)) {
                Node *fhead = NULL;
                Node *ftail = NULL;
                declaration(&t2, t2, &fhead, &ftail);
                /* one statement per initialized declarator */
                Node *init_block = new_node(ND_BLOCK, t);
                init_block->ty = ty_void;
                init_block->body = fhead;
                n->init = init_block;
            } else {
                n->init = new_unary(ND_EXPR_STMT, expr(&t2, t2), t);
                expect_tok(&t2, ";");
            }
        } else {
            expect_tok(&t2, ";");
        }
        if (!equal_tok(t2, ";")) {
            Node *c = expr(&t2, t2);
            n->cond = new_cast(c, ty_bool);
        }
        expect_tok(&t2, ";");
        if (!equal_tok(t2, ")")) {
            n->inc = new_unary(ND_EXPR_STMT, expr(&t2, t2), t);
        }
        expect_tok(&t2, ")");
        Node *saved_brk = brk_label;
        Node *saved_cont = cont_label;
        brk_label = new_node(ND_NOP, t);
        brk_label->label = uniq_label((char *)".L.brk.");
        cont_label = new_node(ND_NOP, t);
        cont_label->label = uniq_label((char *)".L.cont.");
        n->body = stmt(&t2, t2);
        n->case_next = cont_label;
        n->els = brk_label;
        brk_label = saved_brk;
        cont_label = saved_cont;
        leave_scope();
        *rest = t2;
        return n;
    }
    if (equal_tok(t, "switch")) {
        Node *n = new_node(ND_SWITCH, t);
        Token *t2 = t->next;
        expect_tok(&t2, "(");
        Node *c = expr(&t2, t2);
        if (!is_integer(c->ty)) {
            error_tok(t, "switch condition must be an integer");
        }
        n->cond = new_cast(c, c->ty->size < 4 ? ty_int : c->ty);
        expect_tok(&t2, ")");
        Node *saved_brk = brk_label;
        Node *saved_sw = cur_switch;
        Node *saved_case_tail = case_tail_holder;
        brk_label = new_node(ND_NOP, t);
        brk_label->label = uniq_label((char *)".L.brk.");
        cur_switch = n;
        case_tail_holder = NULL;
        n->body = stmt(&t2, t2);
        n->els = brk_label;
        brk_label = saved_brk;
        cur_switch = saved_sw;
        case_tail_holder = saved_case_tail;
        *rest = t2;
        return n;
    }
    if (equal_tok(t, "case")) {
        if (!cur_switch) {
            error_tok(t, "case outside of switch");
        }
        Token *t2 = t->next;
        Node *e = constant_expr(&t2, t2);
        int64_t v = const_eval(e);
        expect_tok(&t2, ":");
        Node *n = new_node(ND_CASE, t);
        n->case_val = v;
        n->label = uniq_label((char *)".L.case.");
        /* chain into the switch's case list */
        if (case_tail_holder) {
            case_tail_holder->case_next = n;
        } else {
            cur_switch->case_next = n;
        }
        case_tail_holder = n;
        n->lhs = stmt(&t2, t2);
        *rest = t2;
        return n;
    }
    if (equal_tok(t, "default")) {
        if (!cur_switch) {
            error_tok(t, "default outside of switch");
        }
        Token *t2 = t->next;
        expect_tok(&t2, ":");
        Node *n = new_node(ND_LABEL, t);
        n->label = uniq_label((char *)".L.default.");
        cur_switch->default_case = n;
        n->lhs = stmt(&t2, t2);
        *rest = t2;
        return n;
    }
    if (equal_tok(t, "break")) {
        if (!brk_label) {
            error_tok(t, "break outside of loop or switch");
        }
        Node *n = new_node(ND_GOTO, t);
        n->label = brk_label->label;
        Token *t2 = t->next;
        expect_tok(&t2, ";");
        *rest = t2;
        return n;
    }
    if (equal_tok(t, "continue")) {
        if (!cont_label) {
            error_tok(t, "continue outside of loop");
        }
        Node *n = new_node(ND_GOTO, t);
        n->label = cont_label->label;
        Token *t2 = t->next;
        expect_tok(&t2, ";");
        *rest = t2;
        return n;
    }
    if (equal_tok(t, "goto")) {
        Token *nt = t->next;
        if (nt->kind != TK_IDENT) {
            error_tok(nt, "expected a label name");
        }
        Node *n = new_node(ND_GOTO, t);
        n->label = goto_label_name(nt->str);
        struct GotoRef *g = (struct GotoRef *)xcalloc(1, sizeof(struct GotoRef));
        g->name = nt->str;
        g->node = n;
        g->next = gotos;
        gotos = g;
        Token *t2 = nt->next;
        expect_tok(&t2, ";");
        *rest = t2;
        return n;
    }
    if (is_label(t)) {
        char *name = t->str;
        for (struct LabelDef *l = labels; l; l = l->next) {
            if (strcmp(l->name, name) == 0) {
                error_tok(t, strcat2("duplicate label '", strcat2(name, "'")));
            }
        }
        Node *n = new_node(ND_LABEL, t);
        n->label = goto_label_name(name);
        struct LabelDef *l = (struct LabelDef *)xcalloc(1, sizeof(struct LabelDef));
        l->name = name;
        l->node = n;
        l->next = labels;
        labels = l;
        Node *inner = stmt(&t, t->next->next);
        n->lhs = inner;
        *rest = t;
        return n;
    }
    if (equal_tok(t, "{")) {
        return compound_stmt(rest, t);
    }
    if (equal_tok(t, ";")) {
        Node *n = new_node(ND_NOP, t);
        n->ty = ty_void;
        *rest = t->next;
        return n;
    }

    /* expression statement */
    Node *n = new_node(ND_EXPR_STMT, t);
    n->lhs = expr(&t, t);
    expect_tok(&t, ";");
    *rest = t;
    return n;
}

static Node *constant_expr(Token **rest, Token *t) {
    return conditional(rest, t);
}

static Node *expr(Token **rest, Token *t) {
    Node *n = assign(&t, t);
    for (;;) {
        if (equal_tok(t, ",")) {
            Node *rhs = assign(&t, t->next);
            Node *c = new_binary(ND_COMMA, n, rhs, t);
            c->ty = rhs->ty;
            n = c;
            continue;
        }
        break;
    }
    *rest = t;
    return n;
}

/* ================= top level ================= */

static void parse_program(Token *root) {
    tok = root;
    while (tok->kind != TK_EOF) {
        if (is_typename(tok) || is_attribute(tok) || is_keyword(tok, "_Static_assert")) {
            declaration(&tok, tok, NULL, NULL);
        } else {
            error_tok(tok, "expected a declaration at file scope");
        }
    }
}

/* ================= codegen (AArch64) ================= */

/* Registers used: x0-x7 carry a call's arguments and x0 its result; x8 says
 * where a returned struct goes; x9-x17 hold the values an expression makes
 * on its way; x19-x28 hold the local variables a function keeps in
 * registers, each saved in the frame of a function that uses them; a
 * function that calls nothing keeps its locals in the top of x9-x17 instead
 * and saves nothing; x29 is the frame. */

#define R_X0 0
#define R_X1 1
#define R_X2 2
#define R_X8 8
#define R_X9 9
#define R_X10 10
#define R_X11 11
#define R_X12 12
#define R_X13 13
#define R_X14 14
#define R_X15 15
#define R_X16 16
#define R_X17 17
#define R_SP 31
#define R_XZR 31
#define R_X29 29
#define R_X30 30

/* relocation fixup kinds for .text */
#define FX_ADRPG    0   /* ADR_PREL_PG_HI21 */
#define FX_LO12_ADD 1   /* ADD_ABS_LO12_NC */
#define FX_LO12_LD  2   /* LDST*_ABS_LO12_NC (rtype field carries the type) */
#define FX_CALL26   3

struct Fixup {
    int   insn_idx;   /* word index in codebuf */
    int   kind;
    Obj  *sym;
    int64_t addend;
    int   rtype;      /* for FX_LO12_LD: exact R_AARCH64_LDST*_ type */
};

/* the form of a branch that inline assembly wrote: b and bl, the 19-bit
 * and 14-bit branches, adr */
#define ASM_26  1
#define ASM_19  2
#define ASM_14  3
#define ASM_21  4

/* the compiler's own tests of a register: cbz and cbnz */
#define JF_CBZ  5
#define JF_CBNZ 6

struct JumpFix {
    int  insn_idx;
    char *label;
    bool conditional;
    int  cond_code;   /* for conditional branches */
    bool invert;      /* invert the condition */
    int  form;        /* 0 for the compiler's own branches, else a branch of
                        * the inline assembly with its field still empty,
                        * else JF_CBZ or JF_CBNZ */
    int  reg;         /* the register a JF_CBZ or JF_CBNZ tests */
};

static uint32_t *codebuf;
static int codelen;
static int codecap;
static struct Fixup *fixup_buf;
static int fixup_len;
static int fixup_cap;
static struct JumpFix *jfix_buf;
static int jfix_len;
static int jfix_cap;

static char **label_names;
static int   *label_pos;
static int   nlabels;
static int   labels_cap;

/* the __asm__ statement being assembled: its number in the function, and
 * how many numeric labels it has defined so far (the assembler keeps the
 * lists) */
static int asm_stmt_id;
static int nalabdefs;

static int emit(uint32_t w) {
    if (codelen >= codecap) {
        codecap = codecap ? codecap * 2 : 256;
        codebuf = (uint32_t *)xrealloc(codebuf, sizeof(uint32_t) * (size_t)codecap);
    }
    codebuf[codelen] = w;
    codelen++;
    return codelen - 1;
}

static void add_fixup(int insn_idx, int kind, Obj *sym, int64_t addend, int rtype) {
    if (fixup_len >= fixup_cap) {
        fixup_cap = fixup_cap ? fixup_cap * 2 : 64;
        fixup_buf = (struct Fixup *)xrealloc(fixup_buf,
                                             sizeof(struct Fixup) * (size_t)fixup_cap);
    }
    fixup_buf[fixup_len].insn_idx = insn_idx;
    fixup_buf[fixup_len].kind = kind;
    fixup_buf[fixup_len].sym = sym;
    fixup_buf[fixup_len].addend = addend;
    fixup_buf[fixup_len].rtype = rtype;
    fixup_len++;
}

static int define_label(char *name) {
    /* A branch to what comes next goes nowhere: it is not made, where no
     * label was already set to what comes next, for that one would come to
     * point past it. */
    bool followed = false;
    for (int i = 0; i < nlabels; i++) {
        followed = followed || label_pos[i] == codelen;
    }
    if (!followed && jfix_len > 0 && codelen > 0 &&
        jfix_buf[jfix_len - 1].insn_idx == codelen - 1 &&
        !jfix_buf[jfix_len - 1].conditional && jfix_buf[jfix_len - 1].label == name) {
        codelen--;
        jfix_len--;
    }
    for (int i = 0; i < nlabels; i++) {
        if (strcmp(label_names[i], name) == 0) {
            label_pos[i] = codelen;
            return i;
        }
    }
    if (nlabels >= labels_cap) {
        labels_cap = labels_cap ? labels_cap * 2 : 32;
        label_names = (char **)xrealloc(label_names, sizeof(char *) * (size_t)labels_cap);
        label_pos = (int *)xrealloc(label_pos, sizeof(int) * (size_t)labels_cap);
    }
    label_names[nlabels] = name;
    label_pos[nlabels] = codelen;
    nlabels++;
    return nlabels - 1;
}

static void branch_to(char *name, bool conditional, int cond_code, bool invert) {
    int idx = emit(conditional ? (0x54000000u | ((uint32_t)(cond_code ^ (invert ? 1u : 0u))))
                               : 0x14000000u);
    if (jfix_len >= jfix_cap) {
        jfix_cap = jfix_cap ? jfix_cap * 2 : 64;
        jfix_buf = (struct JumpFix *)xrealloc(jfix_buf,
                                              sizeof(struct JumpFix) * (size_t)jfix_cap);
    }
    jfix_buf[jfix_len].insn_idx = idx;
    jfix_buf[jfix_len].label = name;
    jfix_buf[jfix_len].conditional = conditional;
    jfix_buf[jfix_len].cond_code = conditional ? (cond_code ^ (invert ? 1 : 0)) : 0;
    jfix_buf[jfix_len].invert = invert;
    jfix_buf[jfix_len].form = 0; /* not a branch of inline assembly, whatever
                                  * an earlier function left in this slot */
    jfix_buf[jfix_len].reg = 0;
    jfix_len++;
}

/* forward */
static void gen_stmt(Node *node);
static void gen_expr_r(Node *node, int dst, bool used);
static void gen_cond_jump(Node *cond, char *label, bool if_true);
static void gen_asm(Node *node);

static void e_push_xreg(int reg);
static void e_pop(int reg);
static void e_stp_pre(int r1, int r2);
static void e_ldp_post(int r1, int r2);

/* --- the registers of an expression --- */

/* The values an expression makes on their way live in scratch_regs, taken in
 * this order and given back in the reverse, as from a stack: scratch_top is
 * how many are in use.  A call leaves none of them what it was, and pushes
 * the ones in use before it and pops them after.  An expression nested
 * deeper than there are registers has the oldest of them give up its
 * register to the stack until the deeper one is done; so does the next
 * register when it is one the caller said to keep.  A register given up
 * this way has its value back by the time the deeper expression is made, as
 * every slot taken inside one is given back inside it; so a value is safe
 * across a deeper expression unless it is used while that expression's own
 * register is still in use, and then the two are named together to
 * take_scratch_n. */
static int scratch_regs[] = {R_X9, R_X10, R_X11, R_X12, R_X13, R_X14, R_X15, R_X16, R_X17};
/* how many of them an expression can have: in a function that calls nothing
 * the top ones hold its locals (plan_registers).  No part of this generator
 * holds more than N_SCRATCH - N_LEAF_REGS of them at once, the block copy
 * above all. */
#define N_SCRATCH ((int)(sizeof(scratch_regs) / sizeof(scratch_regs[0])))
static int n_scratch = N_SCRATCH;
static int scratch_top;

#define MAX_SLOTS 64

static int  slot_regno[MAX_SLOTS];    /* the register of each slot in use */
static int  slot_gave[MAX_SLOTS];     /* the slot whose register this one took */
static bool slot_on_stack[MAX_SLOTS];
static bool slot_holds[MAX_SLOTS];    /* whether the expression that took the slot waits for a value in its register: so unless it said the register was empty to begin with, and again from the moment a deeper one names the register to leave alone */
static bool slot_gave_empty[MAX_SLOTS]; /* the register this slot took had nothing in it: nothing was pushed for it */

/* A scratch register; the registers named in keep, as many as there are,
 * are not handed out.  The caller gives the register back with give_scratch
 * once its value is used.  A slot holds a value, and keeps it around a call,
 * unless the one that took it said the register was empty to begin with
 * (scratch_empty): the register a statement or a condition is made in holds
 * nothing while its first operand is made, and is not saved around a call in
 * that operand, nor is anything pushed when a deeper slot takes it.  From
 * the moment a deeper one names the register it holds a value again. */
static int take_scratch_n(const int *keep, int nkeep) {
    if (scratch_top >= MAX_SLOTS) {
        error_nof("internal error: an expression nested too deeply");
    }
    int slot = scratch_top;
    int r;
    bool free_one = slot < n_scratch;
    for (int k = 0; k < nkeep; k++) {
        free_one = free_one && scratch_regs[slot] != keep[k];
        for (int i = 0; i < slot; i++) {
            if (slot_regno[i] == keep[k]) {
                slot_holds[i] = true;
            }
        }
    }
    if (free_one) {
        r = scratch_regs[slot];
        slot_gave[slot] = -1;
    } else {
        /* a slot that holds nothing gives its register before any other does,
         * and for nothing */
        int giver = -1;
        for (int pass = 0; pass < 2 && giver < 0; pass++) {
            for (int i = 0; i < slot; i++) {
                if (slot_on_stack[i] || (pass == 0 && slot_holds[i])) {
                    continue;
                }
                bool kept = false;
                for (int k = 0; k < nkeep; k++) {
                    kept = kept || slot_regno[i] == keep[k];
                }
                if (!kept) {
                    giver = i;
                    break;
                }
            }
        }
        if (giver < 0) {
            error_nof("internal error: no register for an expression");
        }
        r = slot_regno[giver];
        slot_gave_empty[slot] = !slot_holds[giver];
        if (!slot_gave_empty[slot]) {
            e_push_xreg(r);
        }
        slot_on_stack[giver] = true;
        slot_gave[slot] = giver;
    }
    slot_regno[slot] = r;
    slot_holds[slot] = true;
    scratch_top++;
    return r;
}

static int take_scratch2(int keep, int keep2) {
    int keep_both[2] = {keep, keep2};
    return take_scratch_n(keep_both, 2);
}

/* that nothing is in the register yet: an expression is about to be made
 * in it, and until a deeper one names it nothing waits for it.  A slot
 * whose value is on the stack, because a deeper one took its register,
 * keeps its mark: the value comes back into the register with the slot */
static void scratch_empty(int reg) {
    for (int i = 0; i < scratch_top; i++) {
        if (slot_regno[i] == reg && !slot_on_stack[i]) {
            slot_holds[i] = false;
        }
    }
}

static int take_scratch(int keep) {
    return take_scratch2(keep, -1);
}

static void give_scratch(void) {
    scratch_top--;
    if (slot_gave[scratch_top] >= 0) {
        if (!slot_gave_empty[scratch_top]) {
            e_pop(slot_regno[scratch_top]);
        }
        slot_on_stack[slot_gave[scratch_top]] = false;
    }
}

/* The scratch registers in use that have to come through a call: those with
 * a value in them waited for, and in their registers, with dst, which the
 * call is about to fill, left out.  The list goes to saved, and how many
 * there are is what comes back. */
static int live_for_call(int dst, int *saved) {
    int n = 0;
    for (int i = 0; i < scratch_top; i++) {
        if (slot_holds[i] && !slot_on_stack[i] && slot_regno[i] != dst) {
            saved[n++] = slot_regno[i];
        }
    }
    return n;
}

/* registers onto the stack, two to 16 bytes, and back off it in the other
 * order */
static void push_regs(const int *regs, int n) {
    int i = n;
    for (; i >= 2; i -= 2) {
        e_stp_pre(regs[i - 2], regs[i - 1]);
    }
    if (i == 1) {
        e_push_xreg(regs[0]);
    }
}

static void pop_regs(const int *regs, int n) {
    int i = 0;
    if (n & 1) {
        e_pop(regs[0]);
        i = 1;
    }
    for (; i < n; i += 2) {
        e_ldp_post(regs[i], regs[i + 1]);
    }
}

/* --- instruction emitters --- */

/* rd = rn +/- rm.  Register 31 is the stack pointer only in the extended
 * register form; the shifted form reads and writes the zero register there. */
static void e_add_reg(int rd, int rn, int rm) {
    emit(0x8B206000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void e_sub_reg(int rd, int rn, int rm) {
    emit(0xCB206000u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

/* The power of two a value is, or -1 when it is not one */
static int pow2_of(uint64_t v) {
    if (v == 0 || (v & (v - 1)) != 0) {
        return -1;
    }
    int k = 0;
    while (!(v & 1)) {
        v >>= 1;
        k++;
    }
    return k;
}

/* rd = rn + rm << shift */
static void e_add_lsl(int rd, int rn, int rm, int shift) {
    emit(0x8B000000u | ((uint32_t)rm << 16) | ((uint32_t)shift << 10) |
         ((uint32_t)rn << 5) | (uint32_t)rd);
}

static int log2i(int64_t v) {
    int n = 0;
    while (v > 1) {
        v >>= 1;
        n++;
    }
    return n;
}

/* The fields of a logical immediate, the mask a single and, orr or eor can
 * carry: N, immr and imms for a value of the given width; -1 when the value
 * is not one.  The mask is a run of ones, turned anywhere, in an element of
 * 2, 4, 8, 16, 32 or 64 bits that fills the width by repetition; the element
 * is the smallest the value allows, and it is neither all ones nor all
 * zeros.  Checked against every field combination GNU's disassembler
 * accepts. */
static int enc_logical_imm(uint64_t val, int width) {
    for (int e = 2; e <= width; e *= 2) {
        uint64_t mask = e == 64 ? ~0ULL : ((1ULL << e) - 1);
        uint64_t v = val & mask;
        bool repeated = true;
        for (int r = e; r < width; r += e) {
            if (((val >> r) & mask) != v) {
                repeated = false;
                break;
            }
        }
        if (!repeated || v == 0 || v == mask) {
            continue;
        }
        int ones = 0;
        for (uint64_t w = v; w; w >>= 1) {
            ones += (int)(w & 1);
        }
        uint64_t run = (1ULL << ones) - 1;
        for (int r = 0; r < e; r++) {
            /* the run turned right by r: immr */
            uint64_t turned = r ? ((run >> r) | (run << (e - r))) : run;
            if ((turned & mask) == v) {
                int len = log2i(e);
                /* S is the run less its first one; the bits of imms above S
                 * say the size of the element, and N the widest one */
                int imms = e == 64 ? ones - 1
                                  : ((((1 << (5 - len)) - 1) << (len + 1)) | (ones - 1));
                return (e == 64 ? 1 << 12 : 0) | (r << 6) | imms;
            }
        }
        return -1;
    }
    return -1;
}

/* rd = imm */
static void e_load_imm(int rd, int64_t imm) {
    uint64_t u = (uint64_t)imm;
    int f = enc_logical_imm(u, 64);
    if (f >= 0) {
        /* orr rd, xzr, #mask */
        emit(0xB2000000u | ((uint32_t)f << 10) | (31u << 5) | (uint32_t)rd);
        return;
    }
    if (imm < 0 && imm >= -65536) {
        /* movn rd, #~imm */
        emit(0x92800000u | ((uint32_t)(~u & 0xFFFFu) << 5) | (uint32_t)rd);
        return;
    }
    uint32_t part[4];
    for (int g = 0; g < 4; g++) {
        part[g] = (uint32_t)((u >> (16 * g)) & 0xFFFFu);
    }
    bool first = true;
    for (int g = 0; g < 4; g++) {
        if (part[g] == 0 && !first) {
            continue;
        }
        emit((first ? 0xD2800000u : 0xF2800000u) | ((uint32_t)g << 21) | (part[g] << 5) |
             (uint32_t)rd);
        first = false;
    }
}

/* rd = the low 32 bits of imm and nothing above: a value of a 4-byte type */
static void e_load_imm32(int rd, int64_t imm) {
    uint32_t u = (uint32_t)(uint64_t)imm;
    int f = enc_logical_imm(u, 32);
    if (f >= 0) {
        emit(0x32000000u | ((uint32_t)f << 10) | (31u << 5) | (uint32_t)rd);
        return;
    }
    if ((int32_t)u < 0 && (int32_t)u >= -65536) {
        /* movn wd, #~imm */
        emit(0x12800000u | ((uint32_t)(~u & 0xFFFFu) << 5) | (uint32_t)rd);
        return;
    }
    uint32_t part[2] = {u & 0xFFFFu, u >> 16};
    bool first = true;
    for (int g = 0; g < 2; g++) {
        if (part[g] == 0 && !first) {
            continue;
        }
        emit((first ? 0x52800000u : 0x72800000u) | ((uint32_t)g << 21) | (part[g] << 5) |
             (uint32_t)rd);
        first = false;
    }
}

/* rd = rn + imm and rd = rn - imm for any imm: in the instruction when it
 * fits and through a scratch register when it does not; rn is kept, and so
 * is the register rd is in, whose turn to be written is still to come */
static void e_add_imm(int rd, int rn, int64_t imm) {
    if (imm >= 0 && imm <= 4095) {
        emit(0x91000000u | ((uint32_t)imm << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
    } else if (imm < 0 && imm >= -4095) {
        emit(0xD1000000u | ((uint32_t)(-imm) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
    } else {
        int t = take_scratch2(rn, rd);
        e_load_imm(t, imm);
        e_add_reg(rd, rn, t);
        give_scratch();
    }
}

static void e_sub_imm(int rd, int rn, int64_t imm) {
    if (imm >= 0 && imm <= 4095) {
        emit(0xD1000000u | ((uint32_t)imm << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
    } else if (imm < 0 && imm >= -4095) {
        emit(0x91000000u | ((uint32_t)(-imm) << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
    } else {
        int t = take_scratch2(rn, rd);
        e_load_imm(t, imm);
        e_sub_reg(rd, rn, t);
        give_scratch();
    }
}

static void e_mov_reg(int rd, int rm) {
    /* register 31 means XZR in ORR but SP in add/sub Rn fields */
    if (rm == R_SP) {
        /* mov rd, sp == add rd, sp, #0 */
        emit(0x91000000u | (0u << 10) | ((uint32_t)R_SP << 5) | (uint32_t)rd);
    } else if (rd == R_SP) {
        /* mov sp, rm == add sp, rm, #0 */
        emit(0x91000000u | (0u << 10) | ((uint32_t)rm << 5) | (uint32_t)R_SP);
    } else {
        /* orr rd, xzr, rm */
        emit(0xAA000000u | ((uint32_t)rm << 16) | ((uint32_t)R_XZR << 5) | (uint32_t)rd);
    }
}

/* rd = the value of the type in rm: 8 bytes whole, or the low 32 bits,
 * which is all a narrower type keeps in a register; a write to a w register
 * sees to the rest */
static void e_mov_typed(Type *ty, int rd, int rm) {
    if (rd == rm) {
        return;
    }
    if (ty->size == 8) {
        e_mov_reg(rd, rm);
    } else {
        emit(0x2A0003E0u | ((uint32_t)rm << 16) | (uint32_t)rd); /* mov wd, wm */
    }
}

static void e_push_xreg(int reg) {
    /* str Xreg, [sp, #-16]! */
    emit(0xF8000C00u | ((uint32_t)(-16 & 0x1FF) << 12) | ((uint32_t)R_SP << 5) |
         (uint32_t)reg);
}

static void e_pop(int reg) {
    /* ldr Xreg, [sp], #16 */
    emit(0xF8400400u | ((uint32_t)16 << 12) | ((uint32_t)R_SP << 5) | (uint32_t)reg);
}

/* two x registers to [sp] and back: stp r1, r2, [sp, #-16]! and
 * ldp r1, r2, [sp], #16 */
static void e_stp_pre(int r1, int r2) {
    emit(0xA9BF0000u | ((uint32_t)r2 << 10) | ((uint32_t)R_SP << 5) | (uint32_t)r1);
}

static void e_ldp_post(int r1, int r2) {
    emit(0xA8C10000u | ((uint32_t)r2 << 10) | ((uint32_t)R_SP << 5) | (uint32_t)r1);
}

/* ldp or stp of two x registers at rn: by a signed offset of whole 8-byte
 * steps (mode 0), or after it with the offset added to rn (mode 1) */
static void e_pair(int mode, bool load, int r1, int r2, int rn, int64_t steps) {
    emit((mode == 1 ? 0xA8800000u : 0xA9000000u) | (load ? 0x00400000u : 0u) |
         ((uint32_t)(steps & 0x7F) << 15) | ((uint32_t)r2 << 10) | ((uint32_t)rn << 5) |
         (uint32_t)r1);
}

/* cbz or cbnz rt, label */
static void branch_zero(int rt, char *label, bool nonzero) {
    int idx = emit(0xB4000000u | (nonzero ? 0x01000000u : 0u) | (uint32_t)rt);
    if (jfix_len >= jfix_cap) {
        jfix_cap = jfix_cap ? jfix_cap * 2 : 64;
        jfix_buf = (struct JumpFix *)xrealloc(jfix_buf,
                                              sizeof(struct JumpFix) * (size_t)jfix_cap);
    }
    jfix_buf[jfix_len].insn_idx = idx;
    jfix_buf[jfix_len].label = label;
    jfix_buf[jfix_len].conditional = false;
    jfix_buf[jfix_len].cond_code = 0;
    jfix_buf[jfix_len].invert = false;
    jfix_buf[jfix_len].form = nonzero ? JF_CBNZ : JF_CBZ;
    jfix_buf[jfix_len].reg = rt;
    jfix_len++;
}

/* --- loads and stores --- */

/* the size of the access a type loads and stores with: log2 of its bytes */
static int size_shift(Type *ty) {
    return ty->size == 1 ? 0 : ty->size == 2 ? 1 : ty->size == 4 ? 2 : 3;
}

static bool fits_uimm(int64_t off, int shift) {
    return off >= 0 && !(off & ((1 << shift) - 1)) && (off >> shift) < 4096;
}

/* The size and opc fields of a load or a store of type ty.  A load of a
 * narrower type extends it as the type's signedness says, and to 32 bits
 * only: see "a value in a register" below. */
static uint32_t ls_head(Type *ty, bool load) {
    int size = size_shift(ty);
    int opc = 0;
    if (load) {
        if (size < 2) {
            /* ldrb or ldrh, or ldrsb or ldrsh into a w register */
            opc = ty->is_unsigned || ty->kind == TY_BOOL ? 1 : 3;
        } else {
            opc = 1;
        }
    }
    return ((uint32_t)size << 30) | ((uint32_t)opc << 22);
}

/* load ty from [rn + off] into rt */
static void gen_load_at(Type *ty, int rn, int64_t off, int rt) {
    uint32_t head = ls_head(ty, true);
    if (fits_uimm(off, size_shift(ty))) {
        emit(head | 0x39000000u | ((uint32_t)(off >> size_shift(ty)) << 10) |
             ((uint32_t)rn << 5) | (uint32_t)rt);
        return;
    }
    int t = take_scratch2(rn, rt);
    e_add_imm(t, rn, off);
    emit(head | 0x39000000u | ((uint32_t)t << 5) | (uint32_t)rt);
    give_scratch();
}

/* store rt as ty at [rn + off] */
static void gen_store_at(Type *ty, int rn, int64_t off, int rt) {
    uint32_t head = ls_head(ty, false);
    if (fits_uimm(off, size_shift(ty))) {
        emit(head | 0x39000000u | ((uint32_t)(off >> size_shift(ty)) << 10) |
             ((uint32_t)rn << 5) | (uint32_t)rt);
        return;
    }
    int t = take_scratch2(rn, rt);
    e_add_imm(t, rn, off);
    emit(head | 0x39000000u | ((uint32_t)t << 5) | (uint32_t)rt);
    give_scratch();
}

/* load or store of type ty at [rn + rm] or [rn + rm << the size of ty] */
static void gen_ls_indexed(Type *ty, bool load, int rn, int rm, bool by_size, int rt) {
    emit(ls_head(ty, load) | 0x38200800u | ((uint32_t)rm << 16) | (3u << 13) |
         (by_size ? 1u << 12 : 0u) | ((uint32_t)rn << 5) | (uint32_t)rt);
}

/* the relocation of a load or a store through the low 12 bits of a symbol */
static int ldst_reloc(Type *ty) {
    static const int types[4] = {
        R_AARCH64_LDST8_ABS_LO12_NC, R_AARCH64_LDST16_ABS_LO12_NC,
        R_AARCH64_LDST32_ABS_LO12_NC, R_AARCH64_LDST64_ABS_LO12_NC
    };
    return types[size_shift(ty)];
}

/* adrp rd, sym */
static void emit_adrp(int rd, Obj *sym) {
    int i = emit(0x90000000u | (uint32_t)rd);
    add_fixup(i, FX_ADRPG, sym, 0, R_AARCH64_ADR_PREL_PG_HI21);
}

/* add rd, rd, :lo12:sym */
static void emit_lo12_add(int rd, Obj *sym) {
    int i = emit(0x91000000u | ((uint32_t)rd << 5) | (uint32_t)rd);
    add_fixup(i, FX_LO12_ADD, sym, 0, R_AARCH64_ADD_ABS_LO12_NC);
}

/* ldr rt, [page, :lo12:sym] or str rt there */
static void emit_ls_lo12(Type *ty, bool load, int page, int rt, Obj *sym) {
    int i = emit(ls_head(ty, load) | 0x39000000u | ((uint32_t)page << 5) | (uint32_t)rt);
    add_fixup(i, FX_LO12_LD, sym, 0, ldst_reloc(ty));
}

/* load a variable that is not a local: its page and the load in two
 * instructions */
static void load_var(Obj *var, Type *ty, int dst) {
    emit_adrp(dst, var);
    emit_ls_lo12(ty, true, dst, dst, var);
}

/* store to a variable that is not a local */
static void store_var(Obj *var, Type *ty, int src) {
    int page = take_scratch(src);
    emit_adrp(page, var);
    emit_ls_lo12(ty, false, page, src, var);
    give_scratch();
}

/* A value in a register.  One of 8 bytes fills the register.  One of 1, 2
 * or 4 bytes sits in its low bits with everything above them zero, the
 * narrow type extended to 32 bits as its signedness says: a write to a w
 * register sees to the upper half, and so do the loads.  So an operation on
 * a 4-byte type is one w instruction and needs nothing after it, and a value
 * of such a type widens to 8 bytes with one sxtw when the type is signed. */

/* The value of a 1 or 2-byte type after an operation on it in 32 bits: the
 * low bits again, as the type says; a bool, which only an assignment like
 * b += 1 operates on, 0 or 1 */
static void canon_narrow(Type *ty, int rd) {
    if (ty->kind == TY_BOOL) {
        emit(0x7100001Fu | ((uint32_t)rd << 5)); /* cmp wd, #0 */
        emit(0x9A9F07E0u | (uint32_t)rd);        /* cset rd, ne */
        return;
    }
    bool sign = !ty->is_unsigned;
    if (ty->size == 1) {
        emit((sign ? 0x13001C00u : 0x53001C00u) | ((uint32_t)rd << 5) | (uint32_t)rd);
    } else if (ty->size == 2) {
        emit((sign ? 0x13003C00u : 0x53003C00u) | ((uint32_t)rd << 5) | (uint32_t)rd);
    }
}

/* a constant of a type in a register */
static void load_const(Type *ty, int dst, int64_t v) {
    /* v is of the type already, a narrow one extended to 32 bits */
    if (ty->size == 8) {
        e_load_imm(dst, v);
    } else {
        e_load_imm32(dst, v);
    }
}

/* What a call left in a register as its result, made a value of its type:
 * the callee says nothing of the bits above a narrow one */
static void canon_result(Type *ty, int rd) {
    if (ty->size == 4 && is_integer(ty)) {
        emit(0x2A0003E0u | ((uint32_t)rd << 16) | (uint32_t)rd); /* mov wd, wd */
    } else if (ty->size < 4 && is_integer(ty)) {
        emit(0x2A0003E0u | ((uint32_t)rd << 16) | (uint32_t)rd); /* mov wd, wd */
        canon_narrow(ty, rd);
    }
}

/* a cast: the value of node->lhs->ty in rd becomes one of node->ty */
static void gen_cast(Node *node, int rd) {
    Type *to = node->ty;
    Type *from = node->lhs->ty;
    uint32_t r = (uint32_t)rd << 5 | (uint32_t)rd;
    if (to->kind == TY_BOOL) {
        /* x0 = (x0 != 0) */
        emit((from->size == 8 ? 0xF100001Fu : 0x7100001Fu) | ((uint32_t)rd << 5));
        emit(0x9A9F07E0u | (uint32_t)rd); /* cset rd, ne */
        return;
    }
    if (from->kind == TY_BOOL) {
        /* a bool is loaded as the byte it was stored as: 0 or 1 when it was
         * stored as one, and made that here whatever it was */
        emit(0x7100001Fu | ((uint32_t)rd << 5)); /* cmp wd, #0 */
        emit(0x9A9F07E0u | (uint32_t)rd);        /* cset rd, ne */
        return;
    }
    if (!is_integer(from)) {
        /* a pointer to an integer: a value of 8 bytes */
        if (to->size == 4) {
            emit(0x2A0003E0u | ((uint32_t)rd << 16) | (uint32_t)rd);
        } else if (to->size < 4) {
            emit(0x2A0003E0u | ((uint32_t)rd << 16) | (uint32_t)rd);
            canon_narrow(to, rd);
        }
        return;
    }
    bool sign = !(from->is_unsigned || from->kind == TY_BOOL);
    if (to->size == 8) {
        if (from->size == 4 && sign) {
            emit(0x93407C00u | r); /* sxtw xd, wd */
        } else if (from->size == 2 && sign) {
            emit(0x93403C00u | r); /* sxth xd, wd */
        } else if (from->size == 1 && sign) {
            emit(0x93401C00u | r); /* sxtb xd, wd */
        }
        return;
    }
    if (to->size == 4) {
        if (from->size == 8) {
            emit(0x2A0003E0u | ((uint32_t)rd << 16) | (uint32_t)rd); /* mov wd, wd */
        } else if (from->size < 4 && sign) {
            emit((from->size == 2 ? 0x13003C00u : 0x13001C00u) | r); /* sxth/sxtb wd, wd */
        }
        return;
    }
    canon_narrow(to, rd);
}

/* a value one register holds: an integer, an enum or a pointer.  An array
 * is not one, pointer-like as the arithmetic of its name is. */
static bool is_register_type(Type *ty) {
    return is_integer(ty) || ty->kind == TY_PTR;
}

/* whether the expression comes to the variable at all: it is read, or
 * written, anywhere in it */
static bool uses_var(Node *n, Obj *var) {
    if (!n) {
        return false;
    }
    if (n->kind == ND_VAR && n->var == var) {
        return true;
    }
    if (uses_var(n->lhs, var) || uses_var(n->rhs, var) || uses_var(n->cond, var) ||
        uses_var(n->then_s, var) || uses_var(n->els, var) || uses_var(n->init, var) ||
        uses_var(n->inc, var) || uses_var(n->body, var)) {
        return true;
    }
    for (Node *a = n->args; a; a = a->next) {
        if (uses_var(a, var)) {
            return true;
        }
    }
    return false;
}

static Node *strip_const(Node *addr, int64_t *dist);

/* A place through a pointer that lives in a register: *p, p->a, p->a->b,
 * and one a constant distance from them.  The register is what comes back
 * and the distance goes to *off; -1 when the place is not of that kind. */
static int reg_deref_base(Node *node, int64_t *off) {
    Node *n = node;
    int64_t d = 0;
    while (n->kind == ND_MEMBER) {
        d += n->member->offset;
        n = n->lhs;
    }
    if (n->kind != ND_DEREF) {
        return -1;
    }
    int64_t c;
    Node *p = strip_const(n->lhs, &c);
    if (p->kind != ND_VAR || !p->var->is_local || p->var->reg < 0) {
        return -1;
    }
    *off = d + c;
    return p->var->reg;
}

/* --- addresses --- */

static bool is_pow2(int64_t v) {
    return v > 0 && (v & (v - 1)) == 0;
}

/* The value of a node that is a constant integer expression, as the
 * instructions would make it; false when it is not one. */
static bool fold_int(Node *n, int64_t *out) {
    if (!is_integer(n->ty)) {
        return false;
    }
    int64_t v = 0;
    switch (n->kind) {
    case ND_NUM:
        v = n->val;
        break;
    case ND_CAST:
    case ND_NEG:
    case ND_BNOT:
    case ND_NOT: {
        if (!fold_int(n->lhs, &v)) {
            return false;
        }
        if (n->kind == ND_NEG) {
            v = (int64_t)0 - v;
        } else if (n->kind == ND_BNOT) {
            v = ~v;
        } else if (n->kind == ND_NOT) {
            v = v == 0;
        }
        break;
    }
    case ND_ADD: case ND_SUB: case ND_MUL:
    case ND_AND: case ND_OR: case ND_XOR:
    case ND_SHL: case ND_SHR: case ND_DIV: case ND_MOD:
    case ND_EQ: case ND_NE: case ND_LT: case ND_LE: {
        int64_t a, b;
        if (!fold_int(n->lhs, &a) || !fold_int(n->rhs, &b)) {
            return false;
        }
        bool uns = n->lhs->ty->is_unsigned;
        switch (n->kind) {
        case ND_ADD: v = (int64_t)((uint64_t)a + (uint64_t)b); break;
        case ND_SUB: v = (int64_t)((uint64_t)a - (uint64_t)b); break;
        case ND_MUL: v = (int64_t)((uint64_t)a * (uint64_t)b); break;
        case ND_AND: v = a & b; break;
        case ND_OR: v = a | b; break;
        case ND_XOR: v = a ^ b; break;
        case ND_SHL:
        case ND_SHR: {
            /* the count is taken to the bits the instruction works on */
            int bits = n->lhs->ty->size == 8 ? 64 : 32;
            int c = (int)(b & (bits - 1));
            v = n->kind == ND_SHL ? (int64_t)((uint64_t)a << c)
                                  : uns ? (int64_t)((uint64_t)a >> c) : a >> c;
            break;
        }
        case ND_DIV:
        case ND_MOD:
            if (b == 0) {
                return false;
            }
            if (uns) {
                v = n->kind == ND_DIV ? (int64_t)((uint64_t)a / (uint64_t)b)
                                      : (int64_t)((uint64_t)a % (uint64_t)b);
            } else if (a == (int64_t)0x8000000000000000LL && b == -1) {
                /* what sdiv and msub give where C leaves it open */
                v = n->kind == ND_DIV ? a : 0;
            } else {
                v = n->kind == ND_DIV ? a / b : a % b;
            }
            break;
        case ND_EQ: v = a == b; break;
        case ND_NE: v = a != b; break;
        case ND_LT: v = uns ? (uint64_t)a < (uint64_t)b : a < b; break;
        case ND_LE: v = uns ? (uint64_t)a <= (uint64_t)b : a <= b; break;
        default:
            return false;
        }
        break;
    }
    default:
        return false;
    }
    *out = eval_wrap(n, v);
    return true;
}

/* An address that is another one at a distance: the expression the address
 * is made from is returned and the distance in *dist; the node itself, at
 * no distance, when it is not one. */
static Node *strip_const(Node *addr, int64_t *dist) {
    *dist = 0;
    if (addr->kind != ND_ADD && addr->kind != ND_SUB) {
        return addr;
    }
    int64_t c;
    if (is_ptr_like(addr->lhs->ty) && fold_int(addr->rhs, &c)) {
        *dist = addr->kind == ND_ADD ? c : -c;
        return addr->lhs;
    }
    if (addr->kind == ND_ADD && is_ptr_like(addr->rhs->ty) && fold_int(addr->lhs, &c)) {
        *dist = c;
        return addr->rhs;
    }
    return addr;
}

/* Whether an address is a pointer and an index beside it, the index times a
 * scale that is a power of two: p + i, p + i * n, a[i].  The parts are
 * returned; false when it is not one. */
static bool index_parts(Node *addr, Node **ptr, Node **idx, int64_t *scale) {
    if (addr->kind != ND_ADD) {
        return false;
    }
    Node *p, *o;
    if (is_ptr_like(addr->lhs->ty) && is_integer(addr->rhs->ty)) {
        p = addr->lhs;
        o = addr->rhs;
    } else if (is_ptr_like(addr->rhs->ty) && is_integer(addr->lhs->ty)) {
        p = addr->rhs;
        o = addr->lhs;
    } else {
        return false;
    }
    Node *i;
    int64_t s, other;
    if (o->kind == ND_MUL) {
        if (fold_int(o->lhs, &s) && !fold_int(o->rhs, &other)) {
            i = o->rhs;
        } else if (fold_int(o->rhs, &s) && !fold_int(o->lhs, &other)) {
            i = o->lhs;
        } else {
            return false;
        }
    } else {
        i = o;
        s = 1;
    }
    /* the scale is the size of what the pointer reaches, and an instruction
     * can shift by at most three */
    if (!is_pow2(s) || s > 8 || p->ty->base == NULL || p->ty->base->size != s) {
        return false;
    }
    *ptr = p;
    *idx = i;
    *scale = s;
    return true;
}

/* The local variable an lvalue is a member of, and the byte distance into
 * the frame to it; NULL when the lvalue is not one.  A plain local is at the
 * distance of its own offset. */
static Obj *local_member_base(Node *node, int64_t *off) {
    *off = 0;
    Node *n = node;
    while (n->kind == ND_MEMBER) {
        *off += n->member->offset;
        n = n->lhs;
    }
    if (n->kind != ND_VAR || !n->var->is_local) {
        return NULL;
    }
    *off += n->var->offset;
    return n->var;
}

/* Whether an expression makes a call on its way */
static bool node_has_call(Node *n);
static bool stmts_have_call(Node *s) {
    for (; s; s = s->next) {
        if (node_has_call(s)) {
            return true;
        }
    }
    return false;
}
static bool node_has_call(Node *n) {
    if (!n) {
        return false;
    }
    switch (n->kind) {
    case ND_CALL:
    case ND_CALLPTR:
        return true;
    case ND_BLOCK:
        return stmts_have_call(n->body);
    case ND_COMPOUND:
        return stmts_have_call(n->lhs) || node_has_call(n->rhs);
    default:
        return node_has_call(n->lhs) || node_has_call(n->rhs) || node_has_call(n->cond) ||
               node_has_call(n->then_s) || node_has_call(n->els) || node_has_call(n->body) ||
               node_has_call(n->init) || node_has_call(n->inc);
    }
}

/* --- the address of an lvalue --- */

/* The address of the lvalue in dst, with a constant distance to it left in
 * *off for the load or the store to carry; the distance is added to what
 * *off held. */
static void gen_addr_off(Node *node, int dst, int64_t *off) {
    switch (node->kind) {
    case ND_VAR:
        if (node->var->is_local) {
            if (node->var->reg >= 0) {
                error_nof("internal error: the address of a variable in a register");
            }
            e_add_imm(dst, R_X29, (int64_t)node->var->offset);
        } else {
            emit_adrp(dst, node->var);
            emit_lo12_add(dst, node->var);
        }
        return;
    case ND_DEREF: {
        /* the pointer, with a constant distance left to the load */
        Node *p = strip_const(node->lhs, off);
        Node *base, *idx;
        int64_t scale;
        if (index_parts(p, &base, &idx, &scale)) {
            gen_expr_r(base, dst, true);
            int t = take_scratch(dst);
            gen_expr_r(idx, t, true);
            if (scale == 1) {
                e_add_reg(dst, dst, t);
            } else {
                e_add_lsl(dst, dst, t, log2i(scale));
            }
            give_scratch();
        } else {
            gen_expr_r(p, dst, true);
        }
        return;
    }
    case ND_MEMBER:
        gen_addr_off(node->lhs, dst, off);
        *off += node->member->offset;
        return;
    case ND_CALL:
    case ND_CALLPTR:
        /* the member of a struct a call returns: the value of the call is
         * where the struct is, in the frame of this function */
        if (node->ty->kind == TY_STRUCT || node->ty->kind == TY_UNION) {
            gen_expr_r(node, dst, true);
            return;
        }
        break;
    case ND_COMMA: {
        int t = take_scratch(dst);
        scratch_empty(dst);
        gen_expr_r(node->lhs, t, false);
        give_scratch();
        gen_addr_off(node->rhs, dst, off);
        return;
    }
    case ND_ASSIGN:
    case ND_A_ADD:
    case ND_A_SUB:
    case ND_A_MUL:
    case ND_A_DIV:
    case ND_A_MOD:
    case ND_A_AND:
    case ND_A_OR:
    case ND_A_XOR:
    case ND_A_SHL:
    case ND_A_SHR:
        /* the value of an assignment is the place it stored to */
        gen_addr_off(node->lhs, dst, off);
        return;
    case ND_CAST:
        gen_addr_off(node->lhs, dst, off);
        return;
    case ND_COND: {
        /* ?: of lvalues (rare) */
        char *lelse = uniq_label((char *)".L.celse.");
        char *lend = uniq_label((char *)".L.cend.");
        gen_cond_jump(node->cond, lelse, false);
        gen_addr_off(node->then_s, dst, off);
        branch_to(lend, false, 0, false);
        define_label(lelse);
        gen_addr_off(node->els, dst, off);
        define_label(lend);
        return;
    }
    default:
        error_tok(node->tok, "not an lvalue");
    }
}

/* the address of the lvalue in dst */
static void gen_addr_r(Node *node, int dst) {
    int64_t off = 0;
    gen_addr_off(node, dst, &off);
    if (off != 0) {
        e_add_imm(dst, dst, off);
    }
}

/* --- block copies --- */

/* size bytes from [src] to [dst]; both are kept, and the scratch registers
 * above the ones in use do the work: three at the most, since a function that
 * calls nothing has four of the nine for its locals.  Few bytes go in pairs
 * of instructions; many go 16 at a time in a loop that walks the two
 * addresses, put back where they were when live says they are read after.
 * Nothing is read or written beyond the bytes themselves. */
static void gen_block_copy(int dst, int src, int64_t size, bool live) {
    if (size <= 0) {
        return;
    }
    int keep[4];
    int nk = 0;
    keep[nk++] = dst;
    keep[nk++] = src;
    int t0 = take_scratch_n(keep, nk);
    keep[nk++] = t0;
    int t1 = take_scratch_n(keep, nk);
    if (size <= 64) {
        int64_t d = 0;
        for (; size - d >= 16; d += 16) {
            e_pair(0, true, t0, t1, src, d / 8);
            e_pair(0, false, t0, t1, dst, d / 8);
        }
        if (size - d >= 8) {
            emit(0xF9400000u | ((uint32_t)(d / 8) << 10) | ((uint32_t)src << 5) | (uint32_t)t0);
            emit(0xF9000000u | ((uint32_t)(d / 8) << 10) | ((uint32_t)dst << 5) | (uint32_t)t0);
            d += 8;
        }
        if (size - d >= 4) {
            emit(0xB9400000u | ((uint32_t)(d / 4) << 10) | ((uint32_t)src << 5) | (uint32_t)t0);
            emit(0xB9000000u | ((uint32_t)(d / 4) << 10) | ((uint32_t)dst << 5) | (uint32_t)t0);
            d += 4;
        }
        if (size - d >= 2) {
            emit(0x79400000u | ((uint32_t)(d / 2) << 10) | ((uint32_t)src << 5) | (uint32_t)t0);
            emit(0x79000000u | ((uint32_t)(d / 2) << 10) | ((uint32_t)dst << 5) | (uint32_t)t0);
            d += 2;
        }
        if (size - d >= 1) {
            emit(0x39400000u | ((uint32_t)d << 10) | ((uint32_t)src << 5) | (uint32_t)t0);
            emit(0x39000000u | ((uint32_t)d << 10) | ((uint32_t)dst << 5) | (uint32_t)t0);
        }
        give_scratch();
        give_scratch();
        return;
    }
    keep[nk++] = t1;
    int n = take_scratch_n(keep, nk);
    char *loop = uniq_label((char *)".L.mcpy.");
    char *tail = uniq_label((char *)".L.mcpytail.");
    int64_t rest = size % 16;
    e_load_imm(n, size / 16);
    define_label(loop);
    branch_zero(n, tail, false);
    e_pair(1, true, t0, t1, src, 2);  /* ldp t0, t1, [src], #16 */
    e_pair(1, false, t0, t1, dst, 2); /* stp t0, t1, [dst], #16 */
    e_add_imm(n, n, -1);
    branch_to(loop, false, 0, false);
    define_label(tail);
    int64_t d = 0;
    if (rest >= 8) {
        emit(0xF9400000u | ((uint32_t)src << 5) | (uint32_t)t0);
        emit(0xF9000000u | ((uint32_t)dst << 5) | (uint32_t)t0);
        d = 8;
    }
    for (; d < rest; d++) {
        /* the rest by bytes: nothing says where it stands */
        emit(0x39400000u | ((uint32_t)d << 10) | ((uint32_t)src << 5) | (uint32_t)t0);
        emit(0x39000000u | ((uint32_t)d << 10) | ((uint32_t)dst << 5) | (uint32_t)t0);
    }
    give_scratch();
    give_scratch();
    give_scratch();
    if (live) {
        /* the two addresses again where they were */
        e_sub_imm(src, src, size - rest);
        e_sub_imm(dst, dst, size - rest);
    }
}

/* --- expressions: the operation of a binary node --- */

static int cond_code_for(Node *node) {
    switch (node->kind) {
    case ND_EQ: return 0;
    case ND_NE: return 1;
    /* the operands were cast to their common type; a comparison itself is int */
    case ND_LT: return node->lhs->ty->is_unsigned ? 3 : 11; /* CC or LT */
    case ND_LE: return node->lhs->ty->is_unsigned ? 9 : 13; /* LS or LE */
    default: return -1;
    }
}

static bool is_cmp_kind(int kind) {
    return kind == ND_EQ || kind == ND_NE || kind == ND_LT || kind == ND_LE;
}

static bool is_commutative(int kind) {
    return kind == ND_ADD || kind == ND_MUL || kind == ND_AND || kind == ND_OR ||
           kind == ND_XOR || kind == ND_EQ || kind == ND_NE;
}

/* cmp rn, c with c in the instruction; false when it does not fit */
static bool e_cmp_imm(Type *ty, int rn, int64_t c) {
    uint32_t sf = ty->size == 8 ? 1u << 31 : 0u;
    if (ty->size == 4) {
        c = (int32_t)c;
    }
    if (c >= 0 && c <= 4095) {
        emit(0x7100001Fu | sf | ((uint32_t)c << 10) | ((uint32_t)rn << 5));
        return true;
    }
    if (c < 0 && c >= -4095) {
        /* cmn rn, #-c */
        emit(0x3100001Fu | sf | ((uint32_t)(-c) << 10) | ((uint32_t)rn << 5));
        return true;
    }
    return false;
}

/* cmp rn, rm, in the width of the type */
static void gen_compare(Type *ty, int rn, int rm) {
    emit((ty->size == 8 ? 1u << 31 : 0u) | 0x6B00001Fu | ((uint32_t)rm << 16) |
         ((uint32_t)rn << 5));
}

/* dst = dst OP rm, an operand of type ty; the operation is one of the binary
 * nodes', an assignment's included.  The result is a value of the type. */
static void e_binop_reg(int kind, Type *ty, int dst, int rm) {
    bool x = ty->size == 8;
    uint32_t sf = x ? 1u << 31 : 0u;
    uint32_t m = (uint32_t)rm << 16, n = (uint32_t)dst << 5, d = (uint32_t)dst;
    bool uns = ty->is_unsigned;
    switch (kind) {
    case ND_ADD:
    case ND_A_ADD:
        emit(sf | 0x0B000000u | m | n | d);
        break;
    case ND_SUB:
    case ND_A_SUB:
        emit(sf | 0x4B000000u | m | n | d);
        break;
    case ND_MUL:
    case ND_A_MUL:
        emit(sf | 0x1B007C00u | m | n | d); /* mul */
        break;
    case ND_DIV:
    case ND_A_DIV:
        emit(sf | (uns ? 0x1AC00800u : 0x1AC00C00u) | m | n | d);
        break;
    case ND_MOD:
    case ND_A_MOD: {
        /* q = dst / rm; dst = dst - q * rm, q a register of its own */
        int q = take_scratch2(dst, rm);
        emit(sf | (uns ? 0x1AC00800u : 0x1AC00C00u) | m | n | (uint32_t)q); /* sdiv or udiv */
        emit(sf | 0x1B008000u | m | (d << 10) | ((uint32_t)q << 5) | d);    /* msub */
        give_scratch();
        break;
    }
    case ND_AND:
    case ND_A_AND:
        emit(sf | 0x0A000000u | m | n | d);
        break;
    case ND_OR:
    case ND_A_OR:
        emit(sf | 0x2A000000u | m | n | d);
        break;
    case ND_XOR:
    case ND_A_XOR:
        emit(sf | 0x4A000000u | m | n | d);
        break;
    case ND_SHL:
    case ND_A_SHL:
        emit(sf | 0x1AC02000u | m | n | d); /* lslv */
        break;
    case ND_SHR:
    case ND_A_SHR:
        emit(sf | (uns ? 0x1AC02400u : 0x1AC02800u) | m | n | d); /* lsrv or asrv */
        break;
    default:
        error_nof("internal error: bad binary op");
    }
    if (!x) {
        canon_narrow(ty, dst);
    }
}

/* dst = dst OP c with c in the instruction itself; false when it does not
 * fit one.  A count a shift is not defined for does not fit. */
/* dst = dst * c where c is a power of two, or one more or one less than
 * one, or any of those times a power of two: in shifts, an add or a sub and
 * a neg.  False when c is of no such shape, and the caller multiplies in the
 * ordinary way */
static bool e_mul_imm(Type *ty, int dst, int64_t c) {
    bool x = ty->size == 8;
    uint32_t sf = x ? 1u << 31 : 0u;
    uint32_t r = (uint32_t)dst << 5 | (uint32_t)dst;
    int bits = x ? 64 : 32;
    /* the constant as the type has it, as many bits as the type, and its
     * size without the sign when it has one */
    uint64_t m = x ? (uint64_t)c : (uint64_t)(uint32_t)c;
    bool neg = !ty->is_unsigned && (x ? c < 0 : (int32_t)m < 0);
    if (neg) {
        m = x ? (uint64_t)0 - m : (uint64_t)(0u - (uint32_t)m);
    }
    if (m == 0) {
        emit((x ? 0xAA1F03E0u : 0x2A1F03E0u) | (uint32_t)dst); /* mov dst, zr */
    } else if (m != 1) {
        int j = pow2_of(m);
        if (j < 0) {
            /* the odd part, and the power of two it is scaled by */
            j = 0;
            while (!(m & 1)) {
                m >>= 1;
                j++;
            }
        } else {
            m = 1;
        }
        if (m != 1) {
            int k = pow2_of(m - 1);
            if (k >= 1) {
                /* add dst, dst, dst, lsl #k: times 2^k + 1 */
                emit(sf | 0x0B000000u | ((uint32_t)dst << 16) | ((uint32_t)k << 10) | r);
            } else {
                k = pow2_of(m + 1);
                if (k < 1 || k >= bits) {
                    /* not of the shape, or 2^k - 1 all the bits of the type:
                     * the shift would not fit the instruction */
                    return false;
                }
                /* sub dst, dst, dst, lsl #k: times 1 - 2^k, which is the
                 * size of 2^k - 1 the other way round */
                emit(sf | 0x4B000000u | ((uint32_t)dst << 16) | ((uint32_t)k << 10) | r);
                neg = !neg;
            }
        }
        if (j > 0) {
            /* lsl dst, dst, #j: ubfm from bit bits - j */
            emit(sf | (x ? 1u << 22 : 0u) | (1u << 30) | 0x13000000u |
                 ((uint32_t)(bits - j) << 16) | ((uint32_t)(bits - 1 - j) << 10) | r);
        }
    }
    if (neg) {
        emit(sf | 0x4B0003E0u | ((uint32_t)dst << 16) | (uint32_t)dst); /* neg dst, dst */
    }
    if (!x) {
        canon_narrow(ty, dst);
    }
    return true;
}

static bool e_binop_imm(int kind, Type *ty, int dst, int64_t c) {
    bool x = ty->size == 8;
    uint32_t sf = x ? 1u << 31 : 0u;
    uint32_t r = (uint32_t)dst << 5 | (uint32_t)dst;
    if (kind == ND_ADD || kind == ND_A_ADD || kind == ND_SUB || kind == ND_A_SUB) {
        bool sub = kind == ND_SUB || kind == ND_A_SUB;
        if (!sub && c < 0 && c >= -4095) {
            sub = true;
            c = -c;
        } else if (sub && c < 0 && c >= -4095) {
            sub = false;
            c = -c;
        }
        if (c < 0 || c > 4095) {
            return false;
        }
        emit((sub ? 0x51000000u : 0x11000000u) | sf | ((uint32_t)c << 10) | r);
    } else if (kind == ND_AND || kind == ND_A_AND || kind == ND_OR || kind == ND_A_OR ||
               kind == ND_XOR || kind == ND_A_XOR) {
        int f = x ? enc_logical_imm((uint64_t)c, 64) : enc_logical_imm((uint32_t)(uint64_t)c, 32);
        if (f < 0) {
            return false;
        }
        uint32_t op = kind == ND_AND || kind == ND_A_AND ? 0x00000000u
                    : kind == ND_OR || kind == ND_A_OR ? 0x20000000u : 0x40000000u;
        emit(0x12000000u | op | sf | ((uint32_t)f << 10) | r);
    } else if (kind == ND_SHL || kind == ND_A_SHL || kind == ND_SHR || kind == ND_A_SHR) {
        int bits = x ? 64 : 32;
        if (c < 0 || c >= bits) {
            return false;
        }
        if (c == 0) {
            return true;
        }
        bool left = kind == ND_SHL || kind == ND_A_SHL;
        bool arith = !left && !ty->is_unsigned;
        /* lsl, lsr and asr are the bitfield moves: ubfm, and sbfm for asr.
         * A left shift by c takes the field from bit bits - c; the others
         * from bit c; the field runs to the top of the register */
        uint32_t from = left ? (uint32_t)(bits - c) : (uint32_t)c;
        uint32_t upto = left ? (uint32_t)(bits - 1 - c) : (uint32_t)(bits - 1);
        emit(sf | (x ? 1u << 22 : 0u) | (arith ? 0u : 1u << 30) | 0x13000000u | (from << 16) |
             (upto << 10) | r);
    } else if (kind == ND_MUL || kind == ND_A_MUL) {
        return e_mul_imm(ty, dst, c);
    } else if ((kind == ND_DIV || kind == ND_A_DIV || kind == ND_MOD || kind == ND_A_MOD) &&
               ty->is_unsigned) {
        /* unsigned, by a power of two: a shift, or the bits a mask keeps */
        uint64_t m = x ? (uint64_t)c : (uint64_t)(uint32_t)c;
        int k = pow2_of(m);
        if (k < 0) {
            return false;
        }
        if (k == 0) {
            if (kind == ND_DIV || kind == ND_A_DIV) {
                return true;
            }
            emit((x ? 0xAA1F03E0u : 0x2A1F03E0u) | (uint32_t)dst); /* mov dst, zr */
        } else if (kind == ND_DIV || kind == ND_A_DIV) {
            return e_binop_imm(ND_SHR, ty, dst, k);
        } else {
            return e_binop_imm(ND_AND, ty, dst, (int64_t)m - 1);
        }
    } else {
        return false;
    }
    if (!x) {
        canon_narrow(ty, dst);
    }
    return true;
}

/* Whether an expression, made, is seen of no one and keeps no order with
 * anything else: a constant, a local variable not declared volatile, what
 * such a one names through its members, and operations on those.  C leaves
 * the order of the two operands of an operation open, so one of these can be
 * made after the other one, whatever that one does */
static bool is_quiet(Node *n) {
    switch (n->kind) {
    case ND_NUM:
        return true;
    case ND_VAR:
        return n->var->is_local && !n->var->is_volatile;
    case ND_MEMBER:
    case ND_DEREF:
        return !n->ty->is_volatile && is_quiet(n->lhs);
    case ND_CAST:
    case ND_NOT:
    case ND_NEG:
    case ND_BNOT:
        return is_quiet(n->lhs);
    case ND_ADD: case ND_SUB: case ND_MUL: case ND_DIV: case ND_MOD:
    case ND_AND: case ND_OR: case ND_XOR: case ND_SHL: case ND_SHR:
    case ND_EQ: case ND_NE: case ND_LT: case ND_LE:
        return is_quiet(n->lhs) && is_quiet(n->rhs);
    default:
        return false;
    }
}

/* A binary operation, a comparison among them, into dst: the left operand
 * into dst first and the right one after it, in the instruction when it is
 * a constant that fits one and in a scratch register otherwise.  The left
 * first keeps the registers an expression needs to those its right side
 * goes down.  The right one comes first when it calls and the left one is
 * quiet: a value made before a call is pushed around the call, and made
 * after it is not. */
static void gen_binary(Node *node, int dst) {
    Node *lhs = node->lhs, *rhs = node->rhs;
    int64_t rc, lc;
    bool rconst = fold_int(rhs, &rc);
    if (!rconst && is_commutative(node->kind) && fold_int(lhs, &lc)) {
        /* the constant on the right, where the instruction can take it */
        Node *t = lhs;
        lhs = rhs;
        rhs = t;
        rc = lc;
        rconst = true;
    }
    if (node_has_call(rhs) && is_quiet(lhs)) {
        /* the one that calls first; dst is kept for the other operand, and
         * holds nothing until that one is made in it */
        int t = take_scratch(dst);
        scratch_empty(dst);
        gen_expr_r(rhs, t, true);
        gen_expr_r(lhs, dst, true);
        if (is_cmp_kind(node->kind)) {
            gen_compare(lhs->ty, dst, t);
            /* cset dst, cond: csinc rd, xzr, xzr, invert(cond) */
            emit(0x9A9F07E0u | ((uint32_t)((cond_code_for(node) ^ 1) & 0xF) << 12) |
                 (uint32_t)dst);
        } else {
            e_binop_reg(node->kind, node->ty, dst, t);
        }
        give_scratch();
        return;
    }
    gen_expr_r(lhs, dst, true);
    /* the right operand: in the instruction, or in its own register when it
     * is a variable that lives in one, or in a scratch register */
    if (is_cmp_kind(node->kind)) {
        if (!(rconst && e_cmp_imm(lhs->ty, dst, rc))) {
            if (rhs->kind == ND_VAR && rhs->var->reg >= 0) {
                gen_compare(lhs->ty, dst, rhs->var->reg);
            } else {
                int t = take_scratch(dst);
                gen_expr_r(rhs, t, true);
                gen_compare(lhs->ty, dst, t);
                give_scratch();
            }
        }
        /* cset dst, cond: csinc rd, xzr, xzr, invert(cond) */
        emit(0x9A9F07E0u | ((uint32_t)((cond_code_for(node) ^ 1) & 0xF) << 12) | (uint32_t)dst);
        return;
    }
    if (!(rconst && e_binop_imm(node->kind, node->ty, dst, rc))) {
        if (rhs->kind == ND_VAR && rhs->var->reg >= 0) {
            e_binop_reg(node->kind, node->ty, dst, rhs->var->reg);
        } else {
            int t = take_scratch(dst);
            gen_expr_r(rhs, t, true);
            e_binop_reg(node->kind, node->ty, dst, t);
            give_scratch();
        }
    }
}

/* --- expressions: lvalues --- */

/* the value of the scalar lvalue node in dst */
static void gen_load_lvalue(Node *node, int dst) {
    int64_t off;
    if (node->kind == ND_VAR && node->var->reg >= 0) {
        /* a variable that lives in a register */
        e_mov_typed(node->ty, dst, node->var->reg);
        return;
    }
    int rb = reg_deref_base(node, &off);
    if (rb >= 0) {
        /* a member, or what a pointer names, the pointer in a register */
        gen_load_at(node->ty, rb, off, dst);
        return;
    }
    Obj *base = local_member_base(node, &off);
    if (base) {
        gen_load_at(node->ty, R_X29, off, dst);
        return;
    }
    if (node->kind == ND_VAR) {
        load_var(node->var, node->ty, dst);
        return;
    }
    if (node->kind == ND_DEREF) {
        /* an element beside its pointer: found and read in one instruction */
        Node *p = strip_const(node->lhs, &off);
        Node *ptr, *idx;
        int64_t scale;
        if (off == 0 && index_parts(p, &ptr, &idx, &scale)) {
            int b = ptr->kind == ND_VAR && ptr->var->reg >= 0 ? ptr->var->reg : dst;
            if (b == dst) {
                gen_expr_r(ptr, dst, true);
            }
            int t = take_scratch(b);
            gen_expr_r(idx, t, true);
            gen_ls_indexed(node->ty, true, b, t, scale != 1, dst);
            give_scratch();
            return;
        }
    }
    off = 0;
    gen_addr_off(node, dst, &off);
    gen_load_at(node->ty, dst, off, dst);
}

/* store src, a value of the lvalue's type, into the scalar lvalue node */
static void store_to(Node *node, int src) {
    int64_t off;
    if (node->kind == ND_VAR && node->var->reg >= 0) {
        e_mov_typed(node->ty, node->var->reg, src);
        return;
    }
    int rb = reg_deref_base(node, &off);
    if (rb >= 0) {
        gen_store_at(node->ty, rb, off, src);
        return;
    }
    if (local_member_base(node, &off)) {
        gen_store_at(node->ty, R_X29, off, src);
        return;
    }
    if (node->kind == ND_VAR) {
        store_var(node->var, node->ty, src);
        return;
    }
    int a = take_scratch(src);
    off = 0;
    gen_addr_off(node, a, &off);
    gen_store_at(node->ty, a, off, src);
    give_scratch();
}

/* The return of a function made inline is the statement `ret = v`, with ret
 * the local the inliner knows the call by;  its value goes where the value of
 * the call went, inline_dst, and nothing is kept for it.  The place is free
 * from the moment the call's expression begins until a return writes it, the
 * statements of the body living in scratch registers of their own, and a
 * return is followed by nothing but the way to the end.  A call made inline
 * in the body has a place and a local of its own for the time it is made. */
static Obj *inline_ret;
static int inline_dst;

/* x = v: the place in dst, as the value of the assignment when it is one */
static void gen_assign(Node *node, int dst, bool used) {
    Node *lhs = node->lhs;
    Type *ty = node->ty;
    if (inline_ret && !used && lhs->kind == ND_VAR && lhs->var == inline_ret) {
        /* the return of a function made inline: where the value of the call
         * goes */
        gen_expr_r(node->rhs, inline_dst, true);
        return;
    }
    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
        /* a struct value is its address */
        int s = take_scratch(dst);
        scratch_empty(dst);
        gen_expr_r(node->rhs, s, true);
        int d = take_scratch(s);
        gen_addr_r(lhs, d);
        gen_block_copy(d, s, ty->size, used);
        if (used) {
            e_mov_reg(dst, d);
        }
        give_scratch();
        give_scratch();
        return;
    }
    int64_t off;
    if (lhs->kind == ND_VAR && lhs->var->reg >= 0) {
        /* A variable that lives in a register.  The new value is made in the
         * register itself when the expression does not read the variable;
         * when it does, it is made apart and moved in. */
        int r = lhs->var->reg;
        if (uses_var(node->rhs, lhs->var)) {
            gen_expr_r(node->rhs, dst, true);
            e_mov_typed(ty, r, dst);
        } else {
            gen_expr_r(node->rhs, r, true);
            if (used && dst != r) {
                e_mov_typed(ty, dst, r);
            }
        }
        return;
    }
    int rb = reg_deref_base(lhs, &off);
    if (rb >= 0) {
        gen_expr_r(node->rhs, dst, true);
        gen_store_at(ty, rb, off, dst);
        return;
    }
    if (local_member_base(lhs, &off)) {
        gen_expr_r(node->rhs, dst, true);
        gen_store_at(ty, R_X29, off, dst);
        return;
    }
    /* The element of an array, with nothing calling on either side: the
     * value first, then the place found and written in two instructions. */
    Node *ptr, *idx;
    int64_t scale;
    if (lhs->kind == ND_DEREF && index_parts(lhs->lhs, &ptr, &idx, &scale) &&
        !node_has_call(node->rhs) && !node_has_call(ptr) && !node_has_call(idx)) {
        gen_expr_r(node->rhs, dst, true);
        int a = -1;
        int b = dst;
        int held[3];
        int nheld = 0;
        held[nheld++] = dst;
        if (ptr->kind == ND_VAR && ptr->var->reg >= 0) {
            b = ptr->var->reg; /* the pointer where it lives */
        } else {
            a = take_scratch(dst);
            b = a;
            held[nheld++] = a;
            gen_expr_r(ptr, a, true);
        }
        /* the value, the place and the index are all in use at the store */
        int t = take_scratch_n(held, nheld);
        gen_expr_r(idx, t, true);
        gen_ls_indexed(ty, false, b, t, scale != 1, dst);
        give_scratch();
        if (a >= 0) {
            give_scratch();
        }
        return;
    }
    if (lhs->kind == ND_VAR) {
        gen_expr_r(node->rhs, dst, true);
        store_var(lhs->var, ty, dst);
        return;
    }
    int a = take_scratch(dst);
    scratch_empty(dst);
    off = 0;
    gen_addr_off(lhs, a, &off);
    gen_expr_r(node->rhs, dst, true);
    gen_store_at(ty, a, off, dst);
    give_scratch();
}

/* x OP= v, and so x++ and x--: the place once, the old value operated on
 * and stored back; the value of the assignment in dst when it is one */
/* The operation of a compound assignment on dst, which holds the old value
 * of the variable: with the constant in the instruction where there is one
 * the instruction takes, else with the operand made in a scratch register
 * that leaves the registers named alone.  A division or a remainder by an
 * operand of a type wider than the variable's runs in that type, as C has
 * it, and what comes out is cut back to the variable's. */
static void compound_op(Node *node, Type *ty, int dst, int keep, int keep2) {
    Type *ot = ty;
    bool cut = false;
    if ((node->kind == ND_A_DIV || node->kind == ND_A_MOD) && ty->size < 8 &&
        node->rhs->ty->size == 8) {
        ot = node->rhs->ty;
        cut = true;
        /* the old value made a value of the wider type: a signed one widens,
         * an unsigned one is whole already */
        if (!ty->is_unsigned) {
            emit(0x93407C00u | ((uint32_t)dst << 5) | (uint32_t)dst); /* sxtw dst, dst */
        }
    }
    int64_t d;
    if (!cut && fold_int(node->rhs, &d) && e_binop_imm(node->kind, ty, dst, d)) {
        /* in the instruction */
        return;
    }
    int t = take_scratch2(keep, keep2);
    gen_expr_r(node->rhs, t, true);
    e_binop_reg(node->kind, ot, dst, t);
    give_scratch();
    if (cut) {
        emit(0x2A0003E0u | ((uint32_t)dst << 16) | (uint32_t)dst); /* mov wd, wm */
        canon_narrow(ty, dst);
    }
}

static void gen_compound_assign(Node *node, int dst, bool used) {
    Node *lhs = node->lhs;
    Type *ty = node->ty;
    int64_t off;
    if (lhs->kind == ND_VAR && lhs->var->reg >= 0) {
        /* the old value is in the register, and the new one is made there:
         * the operation reads the register before it writes it */
        int r = lhs->var->reg;
        compound_op(node, ty, r, r, -1);
        if (used && dst != r) {
            e_mov_typed(ty, dst, r);
        }
        return;
    }
    int rb = reg_deref_base(lhs, &off);
    if (rb >= 0) {
        gen_load_at(lhs->ty, rb, off, dst);
        compound_op(node, ty, dst, dst, rb);
        gen_store_at(ty, rb, off, dst);
        return;
    }
    Obj *base = local_member_base(lhs, &off);
    int a = -1;
    if (base) {
        gen_load_at(lhs->ty, R_X29, off, dst);
    } else if (lhs->kind == ND_VAR) {
        /* a variable elsewhere: its page once, for the load and the store */
        a = take_scratch(dst);
        emit_adrp(a, lhs->var);
        emit_ls_lo12(lhs->ty, true, a, dst, lhs->var);
        off = 0;
    } else {
        a = take_scratch(dst);
        off = 0;
        gen_addr_off(lhs, a, &off);
        gen_load_at(lhs->ty, a, off, dst);
    }
    /* the place, when it is in a register, and the old value are both in
     * use at the operation */
    compound_op(node, ty, dst, dst, a);
    if (base) {
        gen_store_at(ty, R_X29, off, dst);
    } else if (lhs->kind == ND_VAR) {
        emit_ls_lo12(ty, false, a, dst, lhs->var);
        give_scratch();
    } else {
        gen_store_at(ty, a, off, dst);
        give_scratch();
    }
    (void)used;
}

/* x++ and x--: the old value in dst when it is one */
static void gen_incdec(Node *node, int dst, bool used) {
    Node *a = node->lhs; /* the assignment of the distance: x += d or x -= d */
    if (!used) {
        gen_compound_assign(a, dst, false);
        return;
    }
    Node *lhs = a->lhs;
    Type *ty = node->ty;
    int64_t off;
    int r = -1;
    if (lhs->kind == ND_VAR && lhs->var->reg >= 0) {
        /* the old value goes to dst, and the register gets the new one */
        int vr = lhs->var->reg;
        e_mov_typed(ty, dst, vr);
        int64_t d;
        if (fold_int(a->rhs, &d) && e_binop_imm(a->kind, ty, vr, d)) {
            /* in the instruction */
        } else {
            int t = take_scratch(vr);
            gen_expr_r(a->rhs, t, true);
            e_binop_reg(a->kind, ty, vr, t);
            give_scratch();
        }
        return;
    }
    int rb = reg_deref_base(lhs, &off);
    Obj *base = local_member_base(lhs, &off);
    if (rb >= 0) {
        gen_load_at(lhs->ty, rb, off, dst);
    } else if (base) {
        gen_load_at(lhs->ty, R_X29, off, dst);
    } else if (lhs->kind == ND_VAR) {
        load_var(lhs->var, lhs->ty, dst);
    } else {
        r = take_scratch(dst);
        scratch_empty(dst);
        off = 0;
        gen_addr_off(lhs, r, &off);
        gen_load_at(lhs->ty, r, off, dst);
    }
    int64_t d;
    int t = take_scratch(dst);
    e_mov_reg(t, dst);
    if (fold_int(a->rhs, &d)) {
        if (a->kind == ND_A_ADD) {
            e_add_imm(t, dst, d);
        } else {
            e_sub_imm(t, dst, d);
        }
    } else {
        /* the new value and the place are in use at the operation */
        int held[2];
        int nheld = 0;
        held[nheld++] = t;
        if (r >= 0) {
            held[nheld++] = r;
        }
        int u = take_scratch_n(held, nheld);
        gen_expr_r(a->rhs, u, true);
        e_binop_reg(a->kind, ty, t, u);
        give_scratch();
    }
    if (rb >= 0) {
        gen_store_at(ty, rb, off, t);
    } else if (base) {
        gen_store_at(ty, R_X29, off, t);
    } else if (lhs->kind == ND_VAR) {
        store_var(lhs->var, ty, t);
    } else {
        gen_store_at(ty, r, off, t);
        give_scratch();
    }
    give_scratch();
}

/* --- expressions: the rest --- */

/* Branch to label when cond is true, or when it is false if if_true is not
 * set: the comparison and the branch, with no 0 or 1 made on the way */
static void gen_cond_jump(Node *cond, char *label, bool if_true) {
    switch (cond->kind) {
    case ND_ANDAND:
        if (if_true) {
            char *lfalse = uniq_label((char *)".L.scfalse.");
            gen_cond_jump(cond->lhs, lfalse, false);
            gen_cond_jump(cond->rhs, label, true);
            define_label(lfalse);
        } else {
            gen_cond_jump(cond->lhs, label, false);
            gen_cond_jump(cond->rhs, label, false);
        }
        return;
    case ND_OROR:
        if (if_true) {
            gen_cond_jump(cond->lhs, label, true);
            gen_cond_jump(cond->rhs, label, true);
        } else {
            char *ltrue = uniq_label((char *)".L.sctrue.");
            gen_cond_jump(cond->lhs, ltrue, true);
            gen_cond_jump(cond->rhs, label, false);
            define_label(ltrue);
        }
        return;
    case ND_NOT:
        gen_cond_jump(cond->lhs, label, !if_true);
        return;
    case ND_CAST:
        if (cond->ty->kind == TY_BOOL) {
            gen_cond_jump(cond->lhs, label, if_true);
            return;
        }
        break;
    case ND_NUM: {
        int64_t v;
        if (fold_int(cond, &v)) {
            if ((v != 0) == if_true) {
                branch_to(label, false, 0, false);
            }
            return;
        }
        break;
    }
    case ND_EQ:
    case ND_NE:
    case ND_LT:
    case ND_LE: {
        /* the left operand in its own register when it is a variable that
         * lives in one, else in a scratch register */
        int d;
        bool borrowed = !(cond->lhs->kind == ND_VAR && cond->lhs->var->reg >= 0);
        if (borrowed) {
            d = take_scratch(-1);
            scratch_empty(d);
            gen_expr_r(cond->lhs, d, true);
        } else {
            d = cond->lhs->var->reg;
        }
        int64_t c;
        bool zero = (cond->kind == ND_EQ || cond->kind == ND_NE) &&
                    fold_int(cond->rhs, &c) && c == 0;
        if (zero) {
            /* the test of a register alone; the branch reads it, so the
             * register is given back only after it */
            branch_zero(d, label, (cond->kind == ND_NE) == if_true);
        } else {
            if (fold_int(cond->rhs, &c) && e_cmp_imm(cond->lhs->ty, d, c)) {
                /* compared with the constant in the instruction */
            } else if (cond->rhs->kind == ND_VAR && cond->rhs->var->reg >= 0) {
                /* or with a variable where it lives */
                gen_compare(cond->lhs->ty, d, cond->rhs->var->reg);
            } else {
                int t = take_scratch(d);
                gen_expr_r(cond->rhs, t, true);
                gen_compare(cond->lhs->ty, d, t);
                give_scratch();
            }
            branch_to(label, true, cond_code_for(cond), !if_true);
        }
        if (borrowed) {
            give_scratch();
        }
        return;
    }
    default:
        break;
    }
    if (cond->kind == ND_VAR && cond->var->reg >= 0) {
        /* a variable in a register is true or false where it is */
        branch_zero(cond->var->reg, label, if_true);
        return;
    }
    int d = take_scratch(-1);
    scratch_empty(d);
    gen_expr_r(cond, d, true);
    branch_zero(d, label, if_true);
    give_scratch();
}

/* a && b and a || b as a value: 0 or 1 in dst */
static void gen_logic_value(Node *node, int dst) {
    bool is_and = node->kind == ND_ANDAND;
    char *lshort = uniq_label((char *)".L.scshort.");
    char *lend = uniq_label((char *)".L.scend.");
    if (is_and) {
        gen_cond_jump(node->lhs, lshort, false);
    } else {
        gen_cond_jump(node->lhs, lshort, true);
    }
    gen_expr_r(node->rhs, dst, true);
    emit((node->rhs->ty->size == 8 ? 0xF100001Fu : 0x7100001Fu) | ((uint32_t)dst << 5));
    emit(0x9A9F07E0u | (uint32_t)dst); /* cset dst, ne */
    branch_to(lend, false, 0, false);
    define_label(lshort);
    load_const(ty_int, dst, is_and ? 0 : 1);
    define_label(lend);
}

/* str rt, [sp, #off] */
static void store_at_sp(int rt, int64_t off) {
    if (fits_uimm(off, 3)) {
        emit(0xF9000000u | ((uint32_t)(off >> 3) << 10) | ((uint32_t)R_SP << 5) | (uint32_t)rt);
        return;
    }
    int t = take_scratch2(rt, R_SP);
    e_add_imm(t, R_SP, off);
    emit(0xF9000000u | ((uint32_t)t << 5) | (uint32_t)rt);
    give_scratch();
}

/* The stack arguments of a call or of a function's parameters, types[8] on:
 * where each stands from the first one, 8 bytes apart and a struct as many
 * as its size takes in whole 8-byte words.  What they take together is what
 * comes back. */
static int64_t stack_arg_layout(Type **types, int n, int64_t *offs) {
    int64_t cur = 0;
    for (int i = 8; i < n; i++) {
        offs[i] = cur;
        cur += is_struct_type(types[i]) ? align_to(types[i]->size, 8) : 8;
    }
    return cur;
}

/* a call: the arguments in x0..x7 and on the stack, the result in dst when
 * it is used */
static void gen_call(Node *node, int dst, bool used) {
    bool is_ptr = node->kind == ND_CALLPTR;
    Node *args[64];
    int nargs = 0;
    for (Node *a = node->args; a; a = a->next) {
        if (nargs >= 64) {
            error_tok(node->tok, "too many call arguments");
        }
        args[nargs++] = a;
    }
    int nreg = nargs < 8 ? nargs : 8;

    /* What each argument passes: a struct goes as the address of a copy the
     * caller made when it has a register to go in, and as its bytes on the
     * stack when it has not. */
    Type *types[64];
    for (int i = 0; i < nargs; i++) {
        types[i] = args[i]->ret_buf ? args[i]->ret_buf->ty : args[i]->ty;
    }
    int64_t offs[64];
    int64_t stack_size = align_to(stack_arg_layout(types, nargs, offs), 16);

    /* An argument with a call in it cannot be evaluated into its register:
     * the call would leave the arguments already there in pieces.  When one
     * has a call in it, or the expression of a function called through a
     * pointer does, the register arguments are put in an area of the stack,
     * 8 bytes apart, and read into their registers from there.  That area
     * is under the stack arguments, and gone by the time of the call. */
    bool direct = !(is_ptr && node_has_call(node->lhs));
    for (int i = 0; direct && i < nargs; i++) {
        direct = !node_has_call(args[i]);
    }
    int64_t staging = direct ? 0 : align_to(8 * nreg, 16);

    /* the address of a function called through a pointer: found before the
     * arguments when they call, and kept over them */
    int freg = -1;
    if (is_ptr && !direct) {
        freg = take_scratch(dst);
        gen_expr_r(node->lhs, freg, true);
    }

    /* The scratch registers in use now are in their registers until the
     * call: pushed here, under everything the arguments take, which is
     * where the callee's stack begins.  The list is this call's own: the
     * arguments may make calls, with lists of their own. */
    int saved[MAX_SLOTS];
    int nsaved = live_for_call(dst, saved);
    push_regs(saved, nsaved);
    if (staging + stack_size > 0) {
        e_sub_imm(R_SP, R_SP, staging + stack_size);
    }
    /* the stack arguments, the last one first */
    for (int i = nargs - 1; i >= 8; i--) {
        int64_t at = staging + offs[i];
        if (args[i]->ret_buf) {
            /* the copy made, its address in a register, and its bytes onto
             * the stack from it */
            int s = take_scratch(dst);
            gen_expr_r(args[i], s, true);
            int d = take_scratch(s);
            e_add_imm(d, R_SP, at);
            gen_block_copy(d, s, types[i]->size, false);
            give_scratch();
            give_scratch();
        } else {
            int t = take_scratch(dst);
            gen_expr_r(args[i], t, true);
            store_at_sp(t, at);
            give_scratch();
        }
    }
    if (!direct) {
        for (int i = nreg - 1; i >= 0; i--) {
            gen_expr_r(args[i], R_X0, true);
            store_at_sp(R_X0, 8 * i);
        }
        for (int i = 0; i < nreg; i += 2) {
            if (i + 1 < nreg) {
                e_pair(0, true, i, i + 1, R_SP, i);
            } else {
                emit(0xF9400000u | ((uint32_t)i << 10) | ((uint32_t)R_SP << 5) | (uint32_t)i);
            }
        }
    } else {
        for (int i = nreg - 1; i >= 0; i--) {
            gen_expr_r(args[i], i, true);
        }
        if (is_ptr) {
            /* after the arguments, which made no call */
            freg = take_scratch(dst);
            gen_expr_r(node->lhs, freg, true);
        }
    }
    if (staging > 0) {
        /* the stack begins where the callee reads its arguments */
        e_add_imm(R_SP, R_SP, staging);
    }
    if (node->ret_buf) {
        /* x8: where the callee puts a returned struct */
        e_add_imm(R_X8, R_X29, (int64_t)node->ret_buf->offset);
    }
    if (is_ptr) {
        emit(0xD63F0000u | ((uint32_t)freg << 5)); /* blr */
    } else {
        int i = emit(0x94000000u); /* bl sym */
        add_fixup(i, FX_CALL26, node->lhs->var, 0, R_AARCH64_CALL26);
    }
    if (stack_size > 0) {
        e_add_imm(R_SP, R_SP, stack_size);
    }
    pop_regs(saved, nsaved);
    if (freg >= 0) {
        give_scratch();
    }
    if (used) {
        if (dst != R_X0 && node->ty->kind != TY_VOID) {
            e_mov_reg(dst, R_X0);
        }
        canon_result(node->ty, dst);
    }
}

/* the value of the expression node in dst.  When used is not set the value
 * is thrown away by the caller, and need not be put there. */
static void gen_expr_r(Node *node, int dst, bool used) {
    uint32_t r = (uint32_t)dst << 5 | (uint32_t)dst;
    int64_t v;
    /* A call fills x0 and may leave any of x0..x7 in pieces: a value half
     * made in one of them would not survive a call further in.  Such an
     * expression is made in a scratch register, which calls do save, and
     * moved; a call on its own needs nothing saved. */
    if (dst < 8 && node->kind != ND_CALL && node->kind != ND_CALLPTR &&
        node_has_call(node)) {
        int t = take_scratch(-1);
        scratch_empty(t);
        gen_expr_r(node, t, used);
        if (used) {
            e_mov_reg(dst, t);
        }
        give_scratch();
        return;
    }
    if (fold_int(node, &v)) {
        load_const(node->ty, dst, v);
        return;
    }
    switch (node->kind) {
    case ND_NUM:
        load_const(node->ty, dst, node->val);
        return;
    case ND_VAR:
        /* an array, a struct or a function is its address; the variable's
         * type says so, where the node's may have decayed to a pointer */
        if (is_register_type(node->var->ty)) {
            gen_load_lvalue(node, dst);
        } else {
            gen_addr_r(node, dst);
        }
        return;
    case ND_MEMBER:
    case ND_DEREF:
        if (is_register_type(node->ty)) {
            gen_load_lvalue(node, dst);
            return;
        }
        /* a struct, an array or a function: the value is its address */
        {
            int64_t off = 0;
            gen_addr_off(node, dst, &off);
            if (off != 0) {
                e_add_imm(dst, dst, off);
            }
        }
        return;
    case ND_CAST:
        gen_expr_r(node->lhs, dst, true);
        gen_cast(node, dst);
        return;
    case ND_ADDR:
        gen_addr_r(node->lhs, dst);
        return;
    case ND_ASSIGN:
        gen_assign(node, dst, used);
        return;
    case ND_A_ADD:
    case ND_A_SUB:
    case ND_A_MUL:
    case ND_A_DIV:
    case ND_A_MOD:
    case ND_A_AND:
    case ND_A_OR:
    case ND_A_XOR:
    case ND_A_SHL:
    case ND_A_SHR:
        gen_compound_assign(node, dst, used);
        return;
    case ND_POST_INCDEC:
        gen_incdec(node, dst, used);
        return;
    case ND_ADD:
    case ND_SUB:
    case ND_MUL:
    case ND_DIV:
    case ND_MOD:
    case ND_AND:
    case ND_OR:
    case ND_XOR:
    case ND_SHL:
    case ND_SHR:
    case ND_EQ:
    case ND_NE:
    case ND_LT:
    case ND_LE:
        gen_binary(node, dst);
        return;
    case ND_ANDAND:
    case ND_OROR:
        gen_logic_value(node, dst);
        return;
    case ND_COND: {
        char *lelse = uniq_label((char *)".L.telse.");
        char *lend = uniq_label((char *)".L.tend.");
        gen_cond_jump(node->cond, lelse, false);
        gen_expr_r(node->then_s, dst, used);
        branch_to(lend, false, 0, false);
        define_label(lelse);
        gen_expr_r(node->els, dst, used);
        define_label(lend);
        return;
    }
    case ND_COMMA: {
        int t = take_scratch(dst);
        scratch_empty(dst);
        gen_expr_r(node->lhs, t, false);
        give_scratch();
        gen_expr_r(node->rhs, dst, used);
        return;
    }
    case ND_NOT:
        gen_expr_r(node->lhs, dst, true);
        emit((node->lhs->ty->size == 8 ? 0xF100001Fu : 0x7100001Fu) | r); /* cmp, #0 */
        emit(0x9A9F17E0u | (uint32_t)dst); /* cset dst, eq */
        return;
    case ND_NEG:
        gen_expr_r(node->lhs, dst, true);
        /* neg and mvn read their operand in the Rm field */
        emit((node->ty->size == 8 ? 0xCB0003E0u : 0x4B0003E0u) | ((uint32_t)dst << 16) |
             (uint32_t)dst); /* neg */
        return;
    case ND_BNOT:
        gen_expr_r(node->lhs, dst, true);
        emit((node->ty->size == 8 ? 0xAA2003E0u : 0x2A2003E0u) | ((uint32_t)dst << 16) |
             (uint32_t)dst); /* mvn */
        return;
    case ND_CALL:
    case ND_CALLPTR:
        gen_call(node, dst, used);
        return;
    case ND_VA_START: {
        /* x0 becomes the va_list element (x8).  Its register part starts at
         * the slot of the first unnamed argument; its stack part starts
         * where the caller's stack arguments begin, right above the frame. */
        int ap = take_scratch(-1);
        int t = take_scratch(ap);
        gen_expr_r(node->lhs, ap, true);
        e_add_imm(t, R_X29, (int64_t)cur_fn->va_area_off + 8 * (int64_t)cur_fn->npargs);
        emit(0xF9000000u | ((uint32_t)ap << 5) | (uint32_t)t); /* next register slot */
        e_add_imm(t, R_X29, (int64_t)cur_fn->frame_size);
        emit(0xF9000000u | (1u << 10) | ((uint32_t)ap << 5) | (uint32_t)t); /* next stack slot */
        e_load_imm32(t, 8 - cur_fn->npargs);
        /* the register slots left, a byte */
        emit(0xB9000000u | (4u << 10) | ((uint32_t)ap << 5) | (uint32_t)t);
        give_scratch();
        give_scratch();
        return;
    }
    case ND_VA_ARG: {
        /* registers first, then the stack: whichever slot is read, the
         * list moves on to the next one before the value is returned */
        char *lstack = uniq_label((char *)".L.va.stack.");
        char *lend = uniq_label((char *)".L.va.end.");
        int ap = take_scratch(-1);
        int s = take_scratch(ap);
        int held[2];
        held[0] = s;
        held[1] = ap;
        int t = take_scratch_n(held, 2);
        gen_expr_r(node->lhs, ap, true);
        e_add_imm(s, ap, 16);
        emit(0xB9400000u | ((uint32_t)s << 5) | (uint32_t)t); /* register slots left */
        emit(0x7100001Fu | ((uint32_t)t << 5)); /* cmp wt, #0 */
        branch_to(lstack, true, 13, false); /* b.le */
        emit(0xF9400000u | ((uint32_t)ap << 5) | (uint32_t)s); /* the next register slot */
        emit(0xF9400000u | ((uint32_t)s << 5) | (uint32_t)t); /* the value */
        e_add_imm(s, s, 8);
        emit(0xF9000000u | ((uint32_t)ap << 5) | (uint32_t)s);
        e_add_imm(s, ap, 16);
        emit(0xB9400000u | ((uint32_t)s << 5) | (uint32_t)s); /* register slots left */
        e_add_imm(s, s, -1);
        emit(0xB9000000u | (4u << 10) | ((uint32_t)ap << 5) | (uint32_t)s);
        branch_to(lend, false, 0, false);
        define_label(lstack);
        e_add_imm(s, ap, 8);
        emit(0xF9400000u | ((uint32_t)s << 5) | (uint32_t)s); /* the next stack slot */
        emit(0xF9400000u | ((uint32_t)s << 5) | (uint32_t)t); /* the value */
        e_add_imm(s, s, 8);
        emit(0xF9000000u | (1u << 10) | ((uint32_t)ap << 5) | (uint32_t)s);
        define_label(lend);
        /* the value came from a slot of 8 bytes: of its type now */
        if (node->ty->size == 8) {
            e_mov_reg(dst, t);
        } else {
            emit(0x2A0003E0u | ((uint32_t)t << 16) | (uint32_t)dst); /* mov wd, wt */
            canon_narrow(node->ty, dst);
        }
        give_scratch();
        give_scratch();
        give_scratch();
        return;
    }
    case ND_VA_COPY: {
        /* *dst = *src: the 24 bytes of the va_list element (stdarg.h) */
        int d = take_scratch(-1);
        int s = take_scratch(d);
        gen_expr_r(node->lhs, d, true);
        gen_expr_r(node->rhs, s, true);
        gen_block_copy(d, s, 24, false);
        give_scratch();
        give_scratch();
        return;
    }
    case ND_VA_END:
        return;
    case ND_COMPOUND:
        if (!node->var) {
            gen_stmt(node->lhs);
            gen_expr_r(node->rhs, dst, true);
            return;
        }
        {
            Obj *sret = inline_ret;
            int sdst = inline_dst;
            inline_ret = node->var;
            inline_dst = dst;
            gen_stmt(node->lhs);
            inline_ret = sret;
            inline_dst = sdst;
            return;
        }
    default:
        error_tok(node->tok, "internal error: expr dispatch");
    }
}

/* ================= statements ================= */

static char *cur_return_label;

static void gen_if(Node *node) {
    char *lelse = uniq_label((char *)".L.else.");
    char *lend = uniq_label((char *)".L.endif.");
    gen_cond_jump(node->cond, lelse, false);
    gen_stmt(node->then_s);
    if (node->els) {
        branch_to(lend, false, 0, false);
        define_label(lelse);
        gen_stmt(node->els);
    } else {
        define_label(lelse);
    }
    define_label(lend);
}

static void gen_loop_inc(Node *node) {
    Node *inc = node->inc;
    /* continue-target label (parser stores it in case_next for FOR loops) */
    if (node->case_next && node->case_next->kind == ND_NOP &&
        node->case_next->label) {
        define_label(node->case_next->label);
    }
    if (!inc) {
        return;
    }
    if (inc->kind == ND_NOP) {
        if (inc->label) {
            define_label(inc->label);
        }
        return;
    }
    gen_stmt(inc);
}

static void gen_stmt(Node *node) {
    switch (node->kind) {
    case ND_BLOCK:
        for (Node *n = node->body; n; n = n->next) {
            gen_stmt(n);
        }
        return;
    case ND_EXPR_STMT:
        /* a call on its own has no value half made that a nested call would
         * have to leave alone: no register is kept for it */
        if (node->lhs->kind == ND_CALL || node->lhs->kind == ND_CALLPTR) {
            gen_call(node->lhs, R_X0, false);
            return;
        }
        {
            /* nothing is in the register before the expression writes to it */
            int d = take_scratch(-1);
            scratch_empty(d);
            gen_expr_r(node->lhs, d, false);
            give_scratch();
        }
        return;
    case ND_RETURN:
        if (node->lhs) {
            Type *rt = cur_fn->ty->ret;
            if (rt->kind == TY_STRUCT || rt->kind == TY_UNION) {
                /* the value's address is copied to the caller's buffer, and
                 * that address is what comes back in x0 */
                int s = take_scratch(-1);
                gen_expr_r(node->lhs, s, true);
                int d = take_scratch(s);
                gen_load_at(ty_long, R_X29, cur_fn->ret_slot->offset, d);
                gen_block_copy(d, s, rt->size, true);
                e_mov_reg(R_X0, d);
                give_scratch();
                give_scratch();
            } else {
                gen_expr_r(node->lhs, R_X0, true);
            }
        }
        branch_to(cur_return_label, false, 0, false);
        return;
    case ND_IF:
        gen_if(node);
        return;
    case ND_FOR: {
        char *loop_top = uniq_label((char *)".L.loop.");
        char *loop_end = node->els && node->els->label
                             ? node->els->label
                             : uniq_label((char *)".L.brk.");
        if (node->init) {
            gen_stmt(node->init);
        }
        if (node->cond) {
            /* the condition at the bottom: one branch a turn, not two */
            char *lcond = uniq_label((char *)".L.lcond.");
            branch_to(lcond, false, 0, false);
            define_label(loop_top);
            gen_stmt(node->body);
            gen_loop_inc(node);
            define_label(lcond);
            gen_cond_jump(node->cond, loop_top, true);
        } else {
            define_label(loop_top);
            gen_stmt(node->body);
            gen_loop_inc(node);
            branch_to(loop_top, false, 0, false);
        }
        define_label(loop_end);
        return;
    }
    case ND_DO: {
        char *body_top = uniq_label((char *)".L.dobody.");
        define_label(body_top);
        gen_stmt(node->body);
        /* continue lands at the condition */
        if (node->case_next && node->case_next->kind == ND_NOP &&
            node->case_next->label) {
            define_label(node->case_next->label);
        }
        if (node->inc && node->inc->kind == ND_NOP && node->inc->label) {
            define_label(node->inc->label);
        }
        gen_cond_jump(node->cond, body_top, true);
        if (node->els && node->els->label) {
            define_label(node->els->label);
        }
        return;
    }
    case ND_SWITCH: {
        char *lbrk = node->els && node->els->label
                         ? node->els->label
                         : uniq_label((char *)".L.brk.");
        int d = take_scratch(-1);
        scratch_empty(d);
        gen_expr_r(node->cond, d, true);
        for (Node *c = node->case_next; c; c = c->case_next) {
            if (!e_cmp_imm(node->cond->ty, d, c->case_val)) {
                int t = take_scratch(d);
                e_load_imm(t, c->case_val);
                gen_compare(node->cond->ty, d, t);
                give_scratch();
            }
            branch_to(c->label, true, 0, false); /* b.eq -> case */
        }
        give_scratch();
        /* no case matched: the default label, else the end of the switch */
        branch_to(node->default_case ? node->default_case->label : lbrk,
                  false, 0, false);
        gen_stmt(node->body);
        define_label(lbrk);
        return;
    }
    case ND_CASE:
        define_label(node->label);
        gen_stmt(node->lhs);
        return;
    case ND_LABEL:
        define_label(node->label);
        if (node->lhs) {
            gen_stmt(node->lhs);
        }
        return;
    case ND_GOTO:
        branch_to(node->label, false, 0, false);
        return;
    case ND_ASM:
        gen_asm(node);
        return;
    case ND_NOP:
        return;
    default:
        /* initializer assignments and the like: an expression statement */
        {
            int d = take_scratch(-1);
            scratch_empty(d);
            gen_expr_r(node, d, false);
            give_scratch();
        }
        return;
    }
}

/* ================= function frames ================= */

/* --- what lives in a register from one statement to the next --- */

/* x19..x28 are callee-saved: a value in one comes through a call, and a
 * function that keeps a local in any of them saves that register in its
 * frame and restores it on its way out. */
#define FIRST_LOCAL_REG 19
#define N_LOCAL_REGS    10

/* A function that calls nothing and has no __asm__ is a leaf.  Nothing it
 * does touches x9..x17 but its own expressions, so its locals live in the
 * top of those and the function saves none of them: x17 down, and as many
 * left below as an expression is likely to need. */
#define N_LEAF_REGS 4

static void count_uses(Node *n, int weight);
static bool body_has_asm; /* set while the uses are counted */

/* one node: its fields, and the arguments of a call, which are a list of
 * their own and are each visited alone */
static void count_uses_1(Node *n, int weight) {
    if (n->kind == ND_VAR && n->var->is_local) {
        n->var->nuses += weight;
    }
    if (n->kind == ND_ASM) {
        body_has_asm = true;
    }
    if (n->kind == ND_FOR || n->kind == ND_DO) {
        weight++; /* what is in a loop is come to as often as the loop turns */
    }
    count_uses(n->lhs, weight);
    count_uses(n->rhs, weight);
    count_uses(n->cond, weight);
    count_uses(n->then_s, weight);
    count_uses(n->els, weight);
    count_uses(n->init, weight);
    count_uses(n->inc, weight);
    count_uses(n->body, weight);
    for (Node *a = n->args; a; a = a->next) {
        count_uses_1(a, weight);
    }
}

/* a statement, and the ones after it */
static void count_uses(Node *n, int weight) {
    for (; n; n = n->next) {
        count_uses_1(n, weight);
    }
}

/* Which locals live in a register.  A scalar local that no address was ever
 * taken of, and that is not volatile, is seen of no one but this function:
 * in a register instead of in its slot.  A parameter is one from the moment
 * it arrives.  A leaf with few enough of them has them in x17 downward, and
 * any other function has the most come to of them in x19..x28, in loops
 * above all, ten at the most.  What the compiler made for itself, whose name
 * begins with ".L", is not among them.  A function whose __asm__ clobbers
 * x19..x28 keeps none of its locals there.
 *
 * It runs when the function is read whole and before its frame is laid out:
 * what goes to a register is why the layout skips. */
static void plan_registers(Obj *fn) {
    /* the count is made whatever comes of it: a parameter the function never
     * comes to is not stored to its slot */
    body_has_asm = false;
    count_uses(fn->fn_body, 1);
    if (fn->no_reg_vars) {
        return;
    }
    Obj **cand = NULL;
    int n = 0, cap = 0;
    for (Obj *v = fn->locals; v; v = v->next) {
        if (!is_register_type(v->ty) || v->addr_taken || v->is_volatile || v->nuses == 0 ||
            v->name[0] == '.') {
            continue;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            cand = (Obj **)xrealloc(cand, sizeof(Obj *) * (size_t)cap);
        }
        cand[n++] = v;
    }
    /* the most come to first, and among equals the first declared */
    for (int i = 1; i < n; i++) {
        Obj *v = cand[i];
        int j = i;
        while (j > 0 && cand[j - 1]->nuses < v->nuses) {
            cand[j] = cand[j - 1];
            j--;
        }
        cand[j] = v;
    }
    if (!node_has_call(fn->fn_body) && !body_has_asm && n <= N_LEAF_REGS) {
        /* a leaf, and small enough: nothing to save */
        for (int i = 0; i < n; i++) {
            cand[i]->reg = R_X17 - i;
        }
        free(cand);
        return;
    }
    if (n > N_LOCAL_REGS) {
        n = N_LOCAL_REGS;
    }
    for (int i = 0; i < n; i++) {
        cand[i]->reg = FIRST_LOCAL_REG + i;
    }
    free(cand);
}

/* The start of a function.  The frame is frame bytes, a multiple of 16 and at
 * least 16, with the fp/lr pair at its bottom: made with that pair stored in
 * one instruction where frame is no more than that instruction can say, else
 * with a sub and the store; the callee-saved registers in pairs above the
 * pair, x19 first, nregs of them, an odd one stored beside a zero; x29 to
 * the bottom of it all. */
static void gen_prologue(int64_t frame, int nregs) {
    if (frame <= 512) {
        /* stp x29, x30, [sp, #-frame]! */
        emit(0xA9800000u | ((uint32_t)((-(frame / 8)) & 0x7F) << 15) | ((uint32_t)R_X30 << 10) |
             ((uint32_t)R_SP << 5) | (uint32_t)R_X29);
    } else {
        e_sub_imm(R_SP, R_SP, frame);
        emit(0xA9000000u | ((uint32_t)R_X30 << 10) | ((uint32_t)R_SP << 5) |
             (uint32_t)R_X29);
    }
    for (int i = 0; i < nregs; i += 2) {
        int r2 = i + 1 < nregs ? FIRST_LOCAL_REG + i + 1 : R_XZR;
        e_pair(0, false, FIRST_LOCAL_REG + i, r2, R_SP, 2 + i);
    }
    e_mov_reg(R_X29, R_SP);
}

/* The end of a function, for the ret that follows it: what gen_prologue did,
 * undone, with sp where the caller had it.  A frame of 512 bytes is made with
 * the one instruction, whose count is signed and reaches 512 down; it does
 * not reach 512 up, so such a frame is taken down with a load and an add. */
static void gen_epilogue(int64_t frame, int64_t nregs) {
    for (int i = 0; i < nregs; i += 2) {
        int r2 = i + 1 < nregs ? FIRST_LOCAL_REG + i + 1 : R_XZR;
        e_pair(0, true, FIRST_LOCAL_REG + i, r2, R_SP, 2 + i);
    }
    if (frame <= 504) {
        /* ldp x29, x30, [sp], #frame */
        emit(0xA8C00000u | ((uint32_t)((frame / 8) & 0x7F) << 15) | ((uint32_t)R_X30 << 10) |
             ((uint32_t)R_SP << 5) | (uint32_t)R_X29);
    } else {
        emit(0xA9400000u | ((uint32_t)R_X30 << 10) | ((uint32_t)R_SP << 5) |
             (uint32_t)R_X29);
        e_add_imm(R_SP, R_SP, frame);
    }
}

/* How much of the frame the callee-saved registers of the function's locals
 * take, 16 bytes at a time: the frame has to be a multiple of 16 for the
 * stack arguments to stay where the caller put them */
static int64_t saved_locals_bytes(Obj *fn) {
    int n = 0;
    for (Obj *v = fn->locals; v; v = v->next) {
        if (v->reg >= FIRST_LOCAL_REG) {
            n++;
        }
    }
    return align_to(n * 8, 16);
}

/* The frame, from the bottom: the saved fp/lr, the callee-saved registers the
 * locals live in above them, and the slots of the other locals above those.
 * Made when the function is read whole, and made again when a call in it is
 * made inline after that. */
static void lay_out_frame(Obj *fn) {
    locals_total = 16 + saved_locals_bytes(fn);
    for (Obj *v = fn->locals; v; v = v->next) {
        if (v->reg < 0) {
            place_in_frame(v);
        }
    }
    if (fn->ty->is_varargs) {
        /* the unnamed arguments arrive in x0..x7: their slots, 8 bytes each,
         * sit at the top of the frame for va_arg */
        fn->va_area_off = align_to(locals_total, 8);
        locals_total = fn->va_area_off + 64;
    }
    fn->frame_size = align_to(locals_total, 16);
    if (fn->frame_size < 16) {
        fn->frame_size = 16;
    }
}

/* ---- what one call is left to ---- */

/* A function that one call is left to, once the small ones were made in
 * their callers, is made there, whatever it costs up to INLINE_ONCE_COST: the
 * body moves to the one place it came from, and the call, the way there and
 * back, and the frame of its own are what is saved.  A function that anything
 * else comes to (a second call, its address, a name in data) stays as it is,
 * and one that comes to itself.  A body that took another in costs what the
 * two make together, and past INLINE_ONCE_COST it is not moved. */
#define INLINE_ONCE_COST 80

/* how many calls of every function are left in the bodies of the file, and
 * in how many places its name otherwise is */
static void count_calls(Node *n) {
    for (; n; n = n->next) {
        if (n->kind == ND_VAR && n->var->is_function) {
            n->var->nrefs++;
        }
        if (n->kind == ND_CALL && n->lhs->kind == ND_VAR && n->lhs->var->is_function) {
            n->lhs->var->ncalls++;
        }
        count_calls(n->lhs);
        count_calls(n->rhs);
        count_calls(n->cond);
        count_calls(n->then_s);
        count_calls(n->els);
        count_calls(n->init);
        count_calls(n->inc);
        count_calls(n->body);
        count_calls(n->args);
    }
}

/* The body of a function read whole, the calls in it made where the function
 * called is made in its only caller; whether one was.  A function does not
 * come to be made in itself.  What was made is not gone into in this walk:
 * a call that came there is counted first, and made in the next one. */
static bool inline_singles_in(Obj *owner, Node *n) {
    bool made = false;
    for (; n; n = n->next) {
        if (n->kind == ND_CALL && n->lhs->kind == ND_VAR && n->lhs->var->make_once &&
            n->lhs->var != owner) {
            Obj *fn = n->lhs->var;
            Node *next = n->next;
            Node *inl = try_inline(fn, n);
            /* what was made stands where the call was: one expression in the
             * place of another, in whatever lists it is */
            *n = *inl;
            n->next = next;
            made = true;
            continue;
        }
        made = inline_singles_in(owner, n->lhs) || made;
        made = inline_singles_in(owner, n->rhs) || made;
        made = inline_singles_in(owner, n->cond) || made;
        made = inline_singles_in(owner, n->then_s) || made;
        made = inline_singles_in(owner, n->els) || made;
        made = inline_singles_in(owner, n->init) || made;
        made = inline_singles_in(owner, n->inc) || made;
        made = inline_singles_in(owner, n->body) || made;
        made = inline_singles_in(owner, n->args) || made;
    }
    return made;
}

/* a function read whole whose body took in another: which locals live in a
 * register and where the others are, are found again, the new among the old */
static void replan(Obj *fn) {
    for (Obj *v = fn->locals; v; v = v->next) {
        v->nuses = 0;
        v->reg = -1;
    }
    plan_registers(fn);
    lay_out_frame(fn);
}

/* In every function read whole, the calls of the functions one call is left
 * to.  Again while one was made: a function made in another may have brought
 * the one call left to a third, which is made where it is now. */
static void inline_singles(void) {
    for (;;) {
        for (Obj *g = all_globals; g; g = g->next) {
            g->ncalls = g->nrefs = 0;
            g->make_once = false;
        }
        for (Obj *g = all_globals; g; g = g->next) {
            if (g->is_function && g->is_definition) {
                count_calls(g->fn_body);
            }
        }
        for (Obj *g = all_globals; g; g = g->next) {
            if (g->is_function && g->is_definition && g->is_static && g->inline_shape &&
                !g->referenced && g->ncalls == 1 && g->nrefs == 1 &&
                g->inline_cost <= INLINE_ONCE_COST) {
                g->make_once = true;
            }
        }
        bool made = false;
        for (Obj *g = all_globals; g; g = g->next) {
            if (!g->is_function || !g->is_definition) {
                continue;
            }
            late_fn = g;
            late_tail = NULL;
            for (Obj *v = g->locals; v; v = v->next) {
                late_tail = v;
            }
            if (inline_singles_in(g, g->fn_body)) {
                replan(g);
                /* The body costs what it is now, with what it took in, and is
                 * not moved again in this pass: were every body to go on
                 * growing and moving, a chain of such functions would be
                 * walked whole for each of them. */
                g->inline_cost = cost_of(g->fn_body);
                g->make_once = false;
                made = true;
            }
        }
        late_fn = NULL;
        if (!made) {
            break;
        }
    }
}

/* The branches a function's code left open, now that its labels are all
 * known: each one's offset, in instructions from the branch */
static void resolve_jumps(void) {
    for (int i = 0; i < jfix_len; i++) {
        struct JumpFix *jf = &jfix_buf[i];
        int target = -1;
        for (int l = 0; l < nlabels; l++) {
            if (strcmp(label_names[l], jf->label) == 0) {
                target = label_pos[l];
                break;
            }
        }
        if (target < 0) {
            error_nof(strcat2("internal error: undefined label ",
                              strcat2(jf->label, "")));
        }
        int64_t rel = (int64_t)target - (int64_t)jf->insn_idx;
        if (jf->form == JF_CBZ || jf->form == JF_CBNZ) {
            codebuf[jf->insn_idx] = 0xB4000000u | (jf->form == JF_CBNZ ? 0x01000000u : 0u) |
                                    ((uint32_t)(rel & 0x7FFFF) << 5) | (uint32_t)jf->reg;
            continue;
        }
        if (jf->form) {
            /* a branch of inline assembly: the offset goes into the field
             * the form names */
            uint32_t w = codebuf[jf->insn_idx];
            if (jf->form == ASM_26) {
                w |= (uint32_t)(rel & 0x3FFFFFF);
            } else if (jf->form == ASM_21) {
                int64_t delta = rel * 4;
                w |= ((uint32_t)(delta & 3) << 29) | ((uint32_t)((delta >> 2) & 0x7FFFF) << 5);
            } else if (jf->form == ASM_14) {
                w |= (uint32_t)(rel & 0x3FFF) << 5;
            } else {
                w |= (uint32_t)(rel & 0x7FFFF) << 5;
            }
            codebuf[jf->insn_idx] = w;
            continue;
        }
        if (jf->conditional) {
            codebuf[jf->insn_idx] =
                0x54000000u | ((uint32_t)(rel & 0x7FFFF) << 5) |
                ((uint32_t)jf->cond_code & 0xFu);
        } else {
            codebuf[jf->insn_idx] = 0x14000000u | ((uint32_t)(rel & 0x3FFFFFFu));
        }
    }
}

static void gen_function(Obj *fn) {
    codelen = 0;
    fixup_len = 0;
    jfix_len = 0;
    nlabels = 0;
    scratch_top = 0;
    memset(slot_on_stack, 0, sizeof(slot_on_stack));
    memset(slot_holds, 0, sizeof(slot_holds));
    uniq_counter = 0; /* deterministic per-function label numbering */
    asm_stmt_id = 0;
    nalabdefs = 0;

    cur_fn = fn;
    cur_return_label = strcat2((char *)".L.ret.", i2s((long)cur_fn_uid));

    int nregs = 0;
    int nleaf = 0;
    for (Obj *v = fn->locals; v; v = v->next) {
        if (v->reg >= FIRST_LOCAL_REG) {
            nregs++;
        } else if (v->reg >= 0) {
            nleaf++; /* in a register that no expression of this function takes */
        }
    }
    n_scratch = N_SCRATCH - nleaf;

    /* The frame, from the bottom: the saved fp/lr at [x29], the callee-saved
     * registers in pairs at [x29, #16], and the locals above them at
     * [x29 + offset].  The stack arguments of the call are right above all
     * of it, at [x29 + frame]. */
    int64_t frame = fn->frame_size;
    gen_prologue(frame, nregs);

    if (fn->ret_slot) {
        /* x8: where the caller wants a returned struct */
        gen_store_at(ty_long, R_X29, fn->ret_slot->offset, R_X8);
    }

    /* the parameters in registers: into the register the parameter lives
     * in, or into its slot in the frame; one the function never comes to is
     * not stored at all */
    for (int i = 0; i < fn->npargs && i < 8; i++) {
        Obj *p = fn->pargs[i];
        if (is_struct_type(p->ty)) {
            /* the slot of a struct parameter holds the address of the caller's copy */
            gen_store_at(ty_long, R_X29, p->offset, i);
        } else if (p->reg >= 0) {
            e_mov_typed(p->ty, p->reg, i);
            canon_narrow(p->ty, p->reg);
        } else if (p->nuses > 0) {
            gen_store_at(p->ty, R_X29, p->offset, i);
        }
    }
    if (fn->va_area_off) {
        /* variadic: the unnamed arguments still in x0..x7 go to their slots,
         * x(nparams) at va_area_off + 8*nparams up to x7 at va_area_off + 56 */
        for (int i = fn->npargs; i < 8; i++) {
            gen_store_at(ty_long, R_X29, fn->va_area_off + 8 * i, i);
        }
    }
    /* The parameters past the eighth came on the stack, at [x29 + frame +
     * what stack_arg_layout says].  A struct stays where the caller put its
     * bytes, which are the caller's no longer: the parameter's place is that
     * one.  The rest are copied into their slots. */
    {
        Type *types[32];
        int64_t offs[32];
        for (int i = 0; i < fn->npargs && i < 32; i++) {
            types[i] = fn->pargs[i]->ty;
        }
        stack_arg_layout(types, fn->npargs < 32 ? fn->npargs : 32, offs);
        for (int i = 8; i < fn->npargs && i < 32; i++) {
            Obj *p = fn->pargs[i];
            if (is_struct_type(p->ty)) {
                p->offset = frame + offs[i];
            }
        }
        for (int i = 8; i < fn->npargs && i < 32; i++) {
            Obj *p = fn->pargs[i];
            if (is_struct_type(p->ty)) {
                continue;
            }
            if (p->reg >= 0) {
                gen_load_at(p->ty, R_X29, (int64_t)frame + offs[i], p->reg);
            } else if (p->nuses > 0) {
                int t = take_scratch(-1);
                gen_load_at(p->ty, R_X29, (int64_t)frame + offs[i], t);
                gen_store_at(p->ty, R_X29, p->offset, t);
                give_scratch();
            }
        }
    }
    /* the slots of struct parameters in registers hold the caller's copy
     * address: make the local a real copy of its own */
    for (int i = 0; i < fn->npargs && i < 8; i++) {
        Obj *p = fn->pargs[i];
        if (!is_struct_type(p->ty)) {
            continue;
        }
        int s = take_scratch(-1);
        int d = take_scratch(s);
        gen_load_at(ty_long, R_X29, p->offset, s);
        e_add_imm(d, R_X29, p->offset);
        gen_block_copy(d, s, p->ty->size, false);
        give_scratch();
        give_scratch();
    }

    gen_stmt(fn->fn_body);

    /* epilogue, and the return through it */
    define_label(cur_return_label);
    gen_epilogue(frame, nregs);
    emit(0xD65F03C0u); /* ret */
    n_scratch = N_SCRATCH;

    resolve_jumps();

    /* snapshot the emitted code + fixups into the function object */
    uint32_t *code_copy = (uint32_t *)xmalloc(sizeof(uint32_t) * (size_t)(codelen ? codelen : 1));
    for (int i = 0; i < codelen; i++) {
        code_copy[i] = codebuf[i];
    }
    struct Fixup *fx_copy = (struct Fixup *)xmalloc(sizeof(struct Fixup) * (size_t)(fixup_len ? fixup_len : 1));
    for (int i = 0; i < fixup_len; i++) {
        fx_copy[i] = fixup_buf[i];
    }
    fn->emit_code = code_copy;
    fn->emit_code_len = codelen;
    fn->emit_fixups = fx_copy;
    fn->emit_fixups_len = fixup_len;
}

/* ================= ELF relocatable object writer ================= */

static void write_object(char *path);


struct OutSymbol {
    char *name;
    int   st_bind;    /* LOCAL/GLOBAL */
    int   st_type;    /* NOTYPE/OBJECT/FUNC */
    int   shndx;      /* section index (1=text, 2=rodata, 3=data, 4=bss) */
    uint64_t value;
    uint64_t size;
};

struct OutSection {
    struct ByteBuf data;
    int align;
    int flags;
    int type;         /* SHT_PROGBITS / SHT_NOBITS */
    int sym_first;    /* reserved for .bss handling */
};

#define OSEC_TEXT   0
#define OSEC_RODATA 1
#define OSEC_DATA   2
#define OSEC_BSS    3
#define N_OUT_SECS  4

static struct OutSection out_secs[N_OUT_SECS];
static struct OutSymbol *out_syms;
static int out_syms_len;
static int out_syms_cap;

struct OutRela {
    int   sec;        /* which section the reloc is against */
    uint64_t off;
    int   sym_idx;    /* index into out_syms */
    int   rtype;
    int64_t addend;
};

static struct OutRela *out_relas;
static int out_relas_len;
static int out_relas_cap;

static void add_out_rela(int sec, uint64_t off, int sym_idx, int rtype,
                         int64_t addend) {
    if (out_relas_len >= out_relas_cap) {
        out_relas_cap = out_relas_cap ? out_relas_cap * 2 : 64;
        out_relas = (struct OutRela *)xrealloc(
            out_relas, sizeof(struct OutRela) * (size_t)out_relas_cap);
    }
    out_relas[out_relas_len].sec = sec;
    out_relas[out_relas_len].off = off;
    out_relas[out_relas_len].sym_idx = sym_idx;
    out_relas[out_relas_len].rtype = rtype;
    out_relas[out_relas_len].addend = addend;
    out_relas_len++;
}

static int add_out_symbol(char *name, int bind, int type, int shndx,
                          uint64_t value, uint64_t size) {
    if (out_syms_len >= out_syms_cap) {
        out_syms_cap = out_syms_cap ? out_syms_cap * 2 : 64;
        out_syms = (struct OutSymbol *)xrealloc(
            out_syms, sizeof(struct OutSymbol) * (size_t)out_syms_cap);
    }
    out_syms[out_syms_len].name = name;
    out_syms[out_syms_len].st_bind = bind;
    out_syms[out_syms_len].st_type = type;
    out_syms[out_syms_len].shndx = shndx;
    out_syms[out_syms_len].value = value;
    out_syms[out_syms_len].size = size;
    out_syms_len++;
    return out_syms_len - 1;
}

/* ---- compile: run parse + codegen for one translation unit ---- */

static void compile_unit(char *src_path, char *obj_path) {
    /* reset per-unit state */
    locals = NULL;
    locals_total = 0;
    all_globals = NULL;
    globals_tail = NULL;
    scope_chain = NULL;
    cur_fn = NULL;
    cur_switch = NULL;
    str_lit_count = 0;
    anon_count = 0;
    label_count = 0;
    fn_count = 0;
    uniq_counter = 0;
    out_syms_len = 0;
    out_relas_len = 0;
    /* symbol 0: the null symbol (rela entries use out_syms indices) */
    add_out_symbol((char *)"", STB_LOCAL, STT_NOTYPE, 0, 0, 0);
    for (int i = 0; i < N_OUT_SECS; i++) {
        bb_init(&out_secs[i].data);
        out_secs[i].align = 1;
        out_secs[i].flags = 0;
        out_secs[i].type = SHT_PROGBITS;
    }
    out_secs[OSEC_BSS].type = SHT_NOBITS;
    out_secs[OSEC_TEXT].flags = SHF_ALLOC | SHF_EXECINSTR;
    out_secs[OSEC_TEXT].align = 4;
    out_secs[OSEC_RODATA].flags = SHF_ALLOC;
    out_secs[OSEC_RODATA].align = 8;
    out_secs[OSEC_DATA].flags = SHF_ALLOC | SHF_WRITE;
    out_secs[OSEC_DATA].align = 8;
    out_secs[OSEC_BSS].flags = SHF_ALLOC | SHF_WRITE;
    out_secs[OSEC_BSS].align = 8;

    /* The preprocessor starts over with every translation unit.  A macro or
     * a #pragma once file left over from the previous file would skip a
     * header here: its include guard is still defined. */
    memset(macro_tab, 0, sizeof(macro_tab));
    n_once_files = 0;
    incl_depth = 0;

    enter_scope();
    seed_builtin_macros();
    for (int i = 0; i < n_cmdline_defs; i++) {
        add_cmdline_macro(cmdline_defs[i]);
    }
    Token *root = tokenize(src_path);
    root = preprocess(root);
    parse_program(root);

    /* What functions the initial values of data name: one of them stays,
     * whatever its calls came to. */
    for (Obj *g = all_globals; g; g = g->next) {
        for (Reloc *r = g->init_relocs; r; r = r->next) {
            if (r->target->is_function) {
                r->target->referenced = true;
            }
        }
    }

    /* the calls left, of the functions one call is left to */
    inline_singles();

    /* What functions are still come to: called, by their address, or named
     * in the initial values of data (an __asm__ cannot name one: a symbol
     * goes through an operand, which is an address taken).  A static function
     * whose every call was made in its callers is not made at all, main
     * excepted, for the start of the program comes to it. */
    for (Obj *g = all_globals; g; g = g->next) {
        if (g->is_function && g->is_definition) {
            mark_fn_refs(g->fn_body);
        }
    }
    for (Obj *g = all_globals; g; g = g->next) {
        if (g->is_function && g->is_definition && g->is_static && g->was_inlined &&
            !g->referenced && strcmp(g->name, "main") != 0) {
            g->inlined_away = true;
        }
    }

    /* codegen for every defined function */
    for (Obj *g = all_globals; g; g = g->next) {
        if (g->is_function && g->is_definition && !g->inlined_away) {
            gen_function(g);
        }
    }

    /* mark objects actually referenced by generated code */
    for (Obj *g = all_globals; g; g = g->next) {
        if (!(g->is_function && g->is_definition)) {
            continue;
        }
        for (int i = 0; i < g->emit_fixups_len; i++) {
            g->emit_fixups[i].sym->referenced = true;
        }
    }

    /* place data objects in their sections */
    for (Obj *g = all_globals; g; g = g->next) {
        if (g->is_function) {
            continue;
        }
        if (g->is_extern_proto && !g->is_definition) {
            continue;
        }
        int sec = g->sec == SEC_RODATA ? OSEC_RODATA
                : (g->sec == SEC_BSS ? OSEC_BSS : OSEC_DATA);
        long off = align_to((int)out_secs[sec].data.len, g->align);
        if (sec != OSEC_BSS) {
            while ((long)out_secs[sec].data.len < off) {
                bb_put8(&out_secs[sec].data, 0);
            }
            if (g->init_data) {
                bb_put(&out_secs[sec].data, g->init_data, (size_t)g->init_size);
            } else {
                for (int i = 0; i < g->ty->size; i++) {
                    bb_put8(&out_secs[sec].data, 0);
                }
            }
        } else {
            /* keep logical offset in the NOBITS section length */
            bb_reserve(&out_secs[sec].data, 0);
            out_secs[sec].data.len = (size_t)off + (size_t)g->ty->size;
        }
        if (g->align > out_secs[sec].align) {
            out_secs[sec].align = g->align;
        }
        g->sym_offset = off;
    }

    /* place functions in .text */
    for (Obj *g = all_globals; g; g = g->next) {
        if (!(g->is_function && g->is_definition)) {
            continue;
        }
        long off = align_to((int)out_secs[OSEC_TEXT].data.len, g->align);
        while ((long)out_secs[OSEC_TEXT].data.len < off) {
            bb_put8(&out_secs[OSEC_TEXT].data, 0);
        }
        g->text_off = off;
        for (int i = 0; i < g->emit_code_len; i++) {
            bb_put32(&out_secs[OSEC_TEXT].data, g->emit_code[i]);
        }
        /* an aligned function keeps its alignment wherever the section lands */
        if (g->align > out_secs[OSEC_TEXT].align) {
            out_secs[OSEC_TEXT].align = g->align;
        }
    }

    /* symbols: locals first, then globals */
    (void)0;

    /* 1. defined locals (static vars/functions, string literals) */
    for (Obj *g = all_globals; g; g = g->next) {
        if (!g->is_static && !g->is_string_lit) {
            continue;
        }
        if (g->is_function && (!g->is_definition || g->inlined_away)) {
            continue;
        }
        int shndx;
        uint64_t val;
        if (g->is_function) {
            shndx = 1;
            val = (uint64_t)g->text_off;
        } else {
            int sec = g->sec == SEC_RODATA ? OSEC_RODATA
                    : (g->sec == SEC_BSS ? OSEC_BSS : OSEC_DATA);
            shndx = sec + 1;
            val = (uint64_t)g->sym_offset;
        }
        g->sym_idx = add_out_symbol(g->name, STB_LOCAL,
                                    g->is_function ? STT_FUNC : STT_OBJECT,
                                    shndx, val, (uint64_t)g->ty->size);
    }

    /* 2. globals: defined ones plus referenced extern prototypes */
    for (Obj *g = all_globals; g; g = g->next) {
        if (g->is_static || g->is_string_lit) {
            continue;
        }
        if (!g->is_definition && !g->referenced) {
            continue; /* mere prototype: no symbol emitted */
        }
        if (g->is_function) {
            if (g->is_definition) {
                g->sym_idx = add_out_symbol(g->name, STB_GLOBAL, STT_FUNC, 1,
                                            (uint64_t)g->text_off,
                                            (uint64_t)g->ty->size);
            } else {
                g->sym_idx = add_out_symbol(g->name, STB_GLOBAL, STT_NOTYPE,
                                            SHN_UNDEF, 0, 0);
            }
        } else {
            if (g->is_extern_proto && !g->is_definition) {
                g->sym_idx = add_out_symbol(g->name, STB_GLOBAL, STT_OBJECT,
                                            SHN_UNDEF, 0, 0);
            } else {
                int sec = g->sec == SEC_RODATA ? OSEC_RODATA
                        : (g->sec == SEC_BSS ? OSEC_BSS : OSEC_DATA);
                g->sym_idx = add_out_symbol(g->name, STB_GLOBAL, STT_OBJECT,
                                            sec + 1,
                                            (uint64_t)g->sym_offset,
                                            (uint64_t)g->ty->size);
            }
        }
    }

    /* fixups -> relocations */
    for (Obj *g = all_globals; g; g = g->next) {
        if (!(g->is_function && g->is_definition)) {
            continue;
        }
        for (int i = 0; i < g->emit_fixups_len; i++) {
            struct Fixup *fx = &g->emit_fixups[i];
            int sym = fx->sym->sym_idx;
            if (sym < 0) {
                error_nof(strcat2("internal error: no symbol for '",
                                  strcat2(fx->sym->name, "'")));
            }
            uint64_t place = (uint64_t)g->text_off + (uint64_t)fx->insn_idx * 4;
            int rtype;
            if (fx->kind == FX_ADRPG) {
                rtype = fx->rtype;
            } else if (fx->kind == FX_LO12_ADD) {
                rtype = R_AARCH64_ADD_ABS_LO12_NC;
            } else if (fx->kind == FX_LO12_LD) {
                rtype = fx->rtype;
            } else {
                rtype = R_AARCH64_CALL26;
            }
            add_out_rela(OSEC_TEXT, place, sym, rtype, fx->addend);
        }
    }

    /* data initializers' relocations */
    for (Obj *g = all_globals; g; g = g->next) {
        if (g->is_function || !g->init_relocs) {
            continue;
        }
        int sec = g->sec == SEC_RODATA ? OSEC_RODATA : OSEC_DATA;
        uint64_t base = (uint64_t)g->sym_offset;
        for (Reloc *r = g->init_relocs; r; r = r->next) {
            add_out_rela(sec, base + (uint64_t)r->offset, r->target->sym_idx,
                         r->rtype, r->addend);
        }
    }

    write_object(obj_path);
    leave_scope();
}

/* ---- ELF relocatable object serialization ---- */

static size_t shstr_add(struct ByteBuf *strtab, char *s) {
    size_t off = strtab->len;
    bb_put(strtab, s, strlen(s) + 1);
    return off;
}

static void symtab_add(struct ByteBuf *symtab, struct ByteBuf *strtab,
                       char *name, uint8_t bind, uint8_t type, uint16_t shndx,
                       uint64_t value, uint64_t size) {
    size_t name_off = strtab->len;
    bb_put(strtab, name, strlen(name) + 1);
    bb_put32(symtab, (uint32_t)name_off);
    bb_put8(symtab, (uint8_t)((bind << 4) | (type & 0xF)));
    bb_put8(symtab, 0); /* st_other */
    bb_put16(symtab, shndx);
    bb_put64(symtab, value);
    bb_put64(symtab, size);
}

static void write_object(char *path) {
    struct ByteBuf out;
    bb_init(&out);

    /* section data already built; now build symtab/strtab/relas/shstrtab */
    struct ByteBuf symtab;
    struct ByteBuf strtab;
    struct ByteBuf rela_text;
    struct ByteBuf rela_data;
    struct ByteBuf rela_rodata;
    struct ByteBuf shstrtab;
    bb_init(&symtab);
    bb_init(&strtab);
    bb_init(&rela_text);
    bb_init(&rela_data);
    bb_init(&rela_rodata);
    bb_init(&shstrtab);

    for (int i = 0; i < out_syms_len; i++) {
        struct OutSymbol *s = &out_syms[i];
        symtab_add(&symtab, &strtab, s->name, (uint8_t)s->st_bind,
                   (uint8_t)s->st_type, (uint16_t)s->shndx, s->value, s->size);
    }

    for (int i = 0; i < out_relas_len; i++) {
        struct OutRela *r = &out_relas[i];
        struct ByteBuf *rb = r->sec == OSEC_TEXT   ? &rela_text
                            : r->sec == OSEC_DATA  ? &rela_data
                                                   : &rela_rodata;
        bb_put64(rb, r->off);
        bb_put64(rb, ((uint64_t)(uint32_t)r->sym_idx << 32) |
                         (uint64_t)(uint32_t)r->rtype);
        bb_put64(rb, (uint64_t)((int64_t)r->addend));
    }

    /* section header string table */
    size_t n_shstr = shstr_add(&shstrtab, (char *)"");
    size_t t_text = shstr_add(&shstrtab, (char *)".text");
    size_t t_rodata = shstr_add(&shstrtab, (char *)".rodata");
    size_t t_data = shstr_add(&shstrtab, (char *)".data");
    size_t t_bss = shstr_add(&shstrtab, (char *)".bss");
    size_t t_symtab = shstr_add(&shstrtab, (char *)".symtab");
    size_t t_strtab = shstr_add(&shstrtab, (char *)".strtab");
    size_t t_shstrtab = shstr_add(&shstrtab, (char *)".shstrtab");
    size_t t_rela_text = shstr_add(&shstrtab, (char *)".rela.text");
    size_t t_rela_data = shstr_add(&shstrtab, (char *)".rela.data");
    size_t t_rela_rodata = shstr_add(&shstrtab, (char *)".rela.rodata");

    /* layout: ehdr | text | rodata | data | rela_text | rela_rodata |
     * rela_data | symtab | strtab | shstrtab | shdrs */
    size_t off = 64; /* ehdr size */
    long off_text = (long)off;
    off += out_secs[OSEC_TEXT].data.len;
    off = align_to((int)off, 8);
    long off_rodata = (long)off;
    off += out_secs[OSEC_RODATA].data.len;
    off = align_to((int)off, 8);
    long off_data = (long)off;
    off += out_secs[OSEC_DATA].data.len;
    off = align_to((int)off, 8);
    long off_rela_text = (long)off;
    off += rela_text.len;
    long off_rela_rodata = (long)off;
    off += rela_rodata.len;
    long off_rela_data = (long)off;
    off += rela_data.len;
    off = align_to((int)off, 8);
    long off_symtab = (long)off;
    off += symtab.len;
    long off_strtab = (long)off;
    off += strtab.len;
    long off_shstrtab = (long)off;
    off += shstrtab.len;
    off = align_to((int)off, 8);
    long off_shdr = (long)off;

    int nsections = 5; /* NULL + text + rodata + data + bss */
    bool has_rela_text = rela_text.len > 0;
    bool has_rela_rodata = rela_rodata.len > 0;
    bool has_rela_data = rela_data.len > 0;
    if (has_rela_text) {
        nsections++;
    }
    if (has_rela_rodata) {
        nsections++;
    }
    if (has_rela_data) {
        nsections++;
    }
    nsections += 3; /* symtab, strtab, shstrtab */

    /* header */
    uint8_t ehdr[64];
    memset(ehdr, 0, sizeof(ehdr));
    ehdr[0] = 0x7F;
    ehdr[1] = 'E';
    ehdr[2] = 'L';
    ehdr[3] = 'F';
    ehdr[4] = ELFCLASS64;
    ehdr[5] = ELFDATA2LSB;
    ehdr[6] = EV_CURRENT;
    ehdr[7] = 0; /* ELFOSABI_NONE */
    bb_write_le(ehdr + 16, 2, ET_REL);
    bb_write_le(ehdr + 18, 2, EM_AARCH64);
    bb_write_le(ehdr + 20, 4, EV_CURRENT);
    bb_write_le(ehdr + 24, 8, 0);               /* e_entry */
    bb_write_le(ehdr + 32, 8, 0);               /* e_phoff = 0 */
    bb_write_le(ehdr + 40, 8, (uint64_t)off_shdr); /* e_shoff */
    bb_write_le(ehdr + 48, 4, 0);               /* e_flags */
    bb_write_le(ehdr + 52, 2, 64);              /* e_ehsize */
    bb_write_le(ehdr + 54, 2, 0);               /* e_phentsize */
    bb_write_le(ehdr + 56, 2, 0);               /* e_phnum */
    bb_write_le(ehdr + 58, 2, 64);              /* e_shentsize */
    bb_write_le(ehdr + 60, 2, (uint64_t)nsections);
    bb_write_le(ehdr + 62, 2, (uint64_t)(nsections - 1)); /* shstrndx */
    bb_put(&out, ehdr, 64);

    bb_put(&out, out_secs[OSEC_TEXT].data.data, out_secs[OSEC_TEXT].data.len);
    while (out.len < (size_t)off_rodata) {
        bb_put8(&out, 0);
    }
    bb_put(&out, out_secs[OSEC_RODATA].data.data, out_secs[OSEC_RODATA].data.len);
    while (out.len < (size_t)off_data) {
        bb_put8(&out, 0);
    }
    bb_put(&out, out_secs[OSEC_DATA].data.data, out_secs[OSEC_DATA].data.len);
    while (out.len < (size_t)off_rela_text) {
        bb_put8(&out, 0);
    }
    bb_put(&out, rela_text.data, rela_text.len);
    bb_put(&out, rela_rodata.data, rela_rodata.len);
    bb_put(&out, rela_data.data, rela_data.len);
    while (out.len < (size_t)off_symtab) {
        bb_put8(&out, 0);
    }
    bb_put(&out, symtab.data, symtab.len);
    bb_put(&out, strtab.data, strtab.len);
    bb_put(&out, shstrtab.data, shstrtab.len);
    while (out.len < (size_t)off_shdr) {
        bb_put8(&out, 0);
    }

    /* section headers */
    struct ByteBuf shdrs;
    bb_init(&shdrs);

    /* first .symtab locals count for sh_info (null symbol included) */
    int nlocals = 0;
    for (int i = 0; i < out_syms_len; i++) {
        if (out_syms[i].st_bind == STB_LOCAL) {
            nlocals++;
        }
    }

#define PUT_SHDR(nameoff, type, flags, addr, offset, size, link, info, align, entsize) \
    do { \
        bb_put32(&shdrs, (uint32_t)(nameoff)); \
        bb_put32(&shdrs, (uint32_t)(type)); \
        bb_put64(&shdrs, (uint64_t)(flags)); \
        bb_put64(&shdrs, (uint64_t)(addr)); \
        bb_put64(&shdrs, (uint64_t)(offset)); \
        bb_put64(&shdrs, (uint64_t)(size)); \
        bb_put32(&shdrs, (uint32_t)(link)); \
        bb_put32(&shdrs, (uint32_t)(info)); \
        bb_put64(&shdrs, (uint64_t)(align)); \
        bb_put64(&shdrs, (uint64_t)(entsize)); \
    } while (0)

    int symtab_idx = 1 + 4 + (has_rela_text ? 1 : 0) + (has_rela_rodata ? 1 : 0) +
                     (has_rela_data ? 1 : 0);

    PUT_SHDR(n_shstr, SHT_NULL, 0, 0, 0, 0, 0, 0, 0, 0);
    PUT_SHDR(t_text, SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, 0, (uint64_t)off_text,
             out_secs[OSEC_TEXT].data.len, 0, 0, out_secs[OSEC_TEXT].align, 0);
    PUT_SHDR(t_rodata, SHT_PROGBITS, SHF_ALLOC, 0, (uint64_t)off_rodata,
             out_secs[OSEC_RODATA].data.len, 0, 0, out_secs[OSEC_RODATA].align, 0);
    PUT_SHDR(t_data, SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, 0, (uint64_t)off_data,
             out_secs[OSEC_DATA].data.len, 0, 0, out_secs[OSEC_DATA].align, 0);
    PUT_SHDR(t_bss, SHT_NOBITS, SHF_ALLOC | SHF_WRITE, 0, (uint64_t)off_data,
             out_secs[OSEC_BSS].data.len, 0, 0, out_secs[OSEC_BSS].align, 0);
    if (has_rela_text) {
        PUT_SHDR(t_rela_text, SHT_RELA, 0, 0, (uint64_t)off_rela_text,
                 rela_text.len, symtab_idx, 1, 8, 24);
    }
    if (has_rela_rodata) {
        PUT_SHDR(t_rela_rodata, SHT_RELA, 0, 0, (uint64_t)off_rela_rodata,
                 rela_rodata.len, symtab_idx, 2, 8, 24);
    }
    if (has_rela_data) {
        PUT_SHDR(t_rela_data, SHT_RELA, 0, 0, (uint64_t)off_rela_data,
                 rela_data.len, symtab_idx, 3, 8, 24);
    }
    PUT_SHDR(t_symtab, SHT_SYMTAB, 0, 0, (uint64_t)off_symtab, symtab.len,
             symtab_idx + 1, nlocals, 8, 24);
    PUT_SHDR(t_strtab, SHT_STRTAB, 0, 0, (uint64_t)off_strtab, strtab.len, 0, 0, 1, 0);
    PUT_SHDR(t_shstrtab, SHT_STRTAB, 0, 0, (uint64_t)off_shstrtab, shstrtab.len,
             0, 0, 1, 0);

    bb_put(&out, shdrs.data, shdrs.len);

    /* an object is 0644, an executable 0755: said here, and not left to
     * whatever a mode that is not passed comes to.  The bits go into the
     * archive an image is built from, and an image built on Malix must be
     * the one built on the host */
    int fd = open_output(path, 0644);
    if (fd < 0) {
        error_nof(strcat2("cannot create '", strcat2(path, "'")));
    }
    ssize_t wn = write(fd, out.data, out.len);
    if (wn != (ssize_t)out.len) {
        close(fd);
        error_nof("write failed");
    }
    close(fd);
}

/* ================= integrated linker ================= */

/* an output section of a link: where it lives and its bytes.  The last
 * one is the section of the boot page tables and stacks, in the kernel
 * alone */
#define LD_TEXT     0
#define LD_RODATA   1
#define LD_DATA     2
#define LD_BSS      3
#define LD_PGTABLES 4

struct LdOutSec {
    char *name;
    uint32_t type;    /* SHT_PROGBITS or SHT_NOBITS */
    uint64_t flags;   /* SHF_* */
    uint64_t va;
    uint64_t size;
    uint64_t align;
    struct ByteBuf buf;
};

struct LdInSec {
    uint8_t *data;
    uint64_t size;
    uint64_t align;
    int out_sec;      /* LD_*, -1 discard */
    uint64_t out_va;  /* final VA (assigned during layout) */
    char name[16];
    bool is_text_start;
    struct LdOutSec *out; /* where the layout put it */
};

static struct LdOutSec ldouts[5];
static int nldouts;

static bool ld_kernel;           /* -kernel: the layout of kernel/linker.ld */
static uint64_t ld_kernel_base;  /* where the loader puts the kernel, physical */

struct LdIn {
    char *path;
    uint8_t *img;
    size_t img_len;
    struct LdInSec secs[32];
    int nsecs;
    int orig_to_compact[32];
    /* raw ELF info */
    uint64_t shoff;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
    uint8_t *shstr;
    /* symtab */
    uint8_t *symtab;
    int nsyms;
    uint8_t *symstr;
    /* relas (dynamic) */
    struct LdRela {
        uint32_t sec;
        uint64_t off;
        uint32_t sym;
        uint32_t rtype;
        int64_t addend;
    } *relas;
    int nrelas;
};

static struct LdIn *ldins;
static int nldins;

/* global symbol table (GLOBALS only; locals resolved per-object) */
struct LdSym {
    char *name;
    bool defined;
    uint64_t value;
    uint64_t size;
    bool is_common;
    uint64_t common_size;
    uint64_t common_align;
    uint8_t type;     /* STT_*, as the object says; NOTYPE for one the link defines */
    int sec;          /* output section of the definition, LD_*; -1 none */
    bool absolute;    /* SHN_ABS: a constant of the assembly or of the link */
    bool by_link;     /* kernel/linker.ld defines it, not an object */
};

static struct LdSym *ldsyms;
static int ldsyms_len;
static int ldsyms_cap;

static struct ByteBuf ld_text, ld_rodata, ld_data;
static uint64_t va_text, va_rodata, va_data, va_bss;
static uint64_t sz_bss;
static uint64_t text_start_len; /* bytes of .text.start at the very front */

static int ld_find_sym(char *name) {
    for (int i = 0; i < ldsyms_len; i++) {
        if (strcmp(ldsyms[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

/* the index of the symbol of that name, a new one at the end of the table.
 * An index comes back and not a pointer into the table: the table moves
 * each time it grows, and a pointer taken from it in the same expression
 * as the call, as "ld_add_sym(n) - ldsyms", reads the base from either
 * side of the move, as the compiler likes */
static int ld_add_sym(char *name) {
    if (ldsyms_len >= ldsyms_cap) {
        ldsyms_cap = ldsyms_cap ? ldsyms_cap * 2 : 128;
        ldsyms = (struct LdSym *)xrealloc(ldsyms,
                                          sizeof(struct LdSym) * (size_t)ldsyms_cap);
    }
    struct LdSym *s = &ldsyms[ldsyms_len];
    memset(s, 0, sizeof(*s));
    s->name = name;
    s->sec = -1;
    return ldsyms_len++;
}

/* the bytes of the output at the address P of an input section that the
 * layout placed; NULL where the section occupies memory and no file bytes */
static uint8_t *ld_place(struct LdInSec *sec, uint64_t P) {
    if (sec->out->type == SHT_NOBITS || !sec->out->buf.data) {
        return NULL;
    }
    return sec->out->buf.data + (P - sec->out->va);
}

static int out_sec_for_name(char *name) {
    if (strcmp(name, ".text.start") == 0) {
        return 0; /* merged into text, but ordered first */
    }
    if (str_starts(name, ".text")) {
        return 0;
    }
    if (str_starts(name, ".rodata")) {
        return 1;
    }
    if (str_starts(name, ".data") || str_starts(name, ".data.rel")) {
        return 2;
    }
    if (str_starts(name, ".bss") || str_starts(name, ".sbss")) {
        return 3;
    }
    return -1;
}

/* the kernel's output section an input section goes to, as
 * kernel/linker.ld names them.  Everything the script has no place for is
 * an error rather than a section dropped on the way, save what its
 * /DISCARD/ throws away */
static int ld_kernel_out_sec(char *name, uint64_t flags, char *path) {
    if (str_starts(name, ".comment") || str_starts(name, ".eh_frame") ||
        str_starts(name, ".note")) {
        return -1;
    }
    if (strcmp(name, ".boot.pgtables") == 0) {
        return LD_PGTABLES;
    }
    if (str_starts(name, ".text")) {
        return LD_TEXT;
    }
    if (str_starts(name, ".rodata")) {
        return LD_RODATA;
    }
    if (str_starts(name, ".data")) {
        return LD_DATA;
    }
    if (str_starts(name, ".bss")) {
        return LD_BSS;
    }
    if (flags & SHF_ALLOC) {
        error_nof(strcat2("the kernel has no place for section '", strcat2(
                              name, strcat2("' of '", strcat2(path, "'")))));
    }
    return -1;
}

static void ld_load(char *path) {
    ldins = (struct LdIn *)xrealloc(ldins, sizeof(struct LdIn) * (size_t)(nldins + 1));
    struct LdIn *o = &ldins[nldins];
    memset(o, 0, sizeof(*o));
    o->path = path;
    o->img = (uint8_t *)read_file(path);
    if (!o->img) {
        error_nof(strcat2("cannot read object '", strcat2(path, "'")));
    }
    o->img_len = last_read_len;
    for (int i = 0; i < 32; i++) {
        o->orig_to_compact[i] = -1;
    }
    nldins++;
}

static void ld_parse(struct LdIn *o) {
    uint8_t *img = o->img;
    if (img[0] != 0x7F || img[1] != 'E' || img[2] != 'L' || img[3] != 'F') {
        error_nof(strcat2("not an ELF object: '", strcat2(o->path, "'")));
    }
    if (bb_read_le(img + 16, 2) != ET_REL) {
        error_nof(strcat2("not a relocatable object: '", strcat2(o->path, "'")));
    }
    o->shoff = bb_read_le(img + 40, 8);
    o->shentsize = (uint16_t)bb_read_le(img + 58, 2);
    o->shnum = (uint16_t)bb_read_le(img + 60, 2);
    o->shstrndx = (uint16_t)bb_read_le(img + 62, 2);
    if (o->shnum > 32) {
        error_nof(strcat2("too many sections in '", strcat2(o->path, "'")));
    }

    /* section headers */
    uint64_t str_off = 0;
    for (int i = 0; i < o->shnum; i++) {
        uint8_t *sh = img + o->shoff + (uint64_t)i * o->shentsize;
        if ((int)i == (int)o->shstrndx) {
            str_off = bb_read_le(sh + 24, 8);
        }
    }
    o->shstr = img + str_off;

    for (int i = 0; i < o->shnum; i++) {
        uint8_t *sh = img + o->shoff + (uint64_t)i * o->shentsize;
        uint32_t name_off = (uint32_t)bb_read_le(sh + 0, 4);
        uint64_t type = bb_read_le(sh + 4, 4);
        uint64_t flags = bb_read_le(sh + 8, 8);
        uint64_t offset = bb_read_le(sh + 24, 8);
        uint64_t size = bb_read_le(sh + 32, 8);
        uint64_t align = bb_read_le(sh + 48, 8); /* sh_addralign */

        if (type == SHT_SYMTAB) {
            o->symtab = img + offset;
            o->nsyms = (int)(size / 24);
            uint32_t link = (uint32_t)bb_read_le(sh + 40, 4);
            uint8_t *lsh = img + o->shoff + (uint64_t)link * o->shentsize;
            o->symstr = img + bb_read_le(lsh + 24, 8);
            continue;
        }
        if (type == SHT_RELA) {
            int n = (int)(size / 24);
            o->relas = (struct LdRela *)xrealloc(
                o->relas, sizeof(struct LdRela) * (size_t)(o->nrelas + n));
            for (int k = 0; k < n; k++) {
                uint8_t *r = img + offset + (uint64_t)k * 24;
                uint64_t rinfo = bb_read_le(r + 8, 8);
                o->relas[o->nrelas].sec = (uint32_t)bb_read_le(sh + 44, 4); /* sh_info */
                o->relas[o->nrelas].off = bb_read_le(r + 0, 8);
                o->relas[o->nrelas].sym = (uint32_t)(rinfo >> 32);
                o->relas[o->nrelas].rtype = (uint32_t)(rinfo & 0xFFFFFFFFu);
                o->relas[o->nrelas].addend = (int64_t)bb_read_le(r + 16, 8);
                o->nrelas++;
            }
            continue;
        }
        if (type != SHT_PROGBITS && type != SHT_NOBITS) {
            continue;
        }
        char *nm = (char *)(o->shstr + name_off);
        int os = ld_kernel ? ld_kernel_out_sec(nm, flags, o->path)
                           : out_sec_for_name(nm);
        if (os < 0) {
            continue;
        }
        if (o->nsecs >= 32) {
            error_nof(strcat2("too many allocatable sections in '",
                              strcat2(o->path, "'")));
        }
        o->orig_to_compact[i] = o->nsecs;
        struct LdInSec *s = &o->secs[o->nsecs++];
        memset(s, 0, sizeof(*s));
        s->data = type == SHT_NOBITS ? NULL : img + offset;
        s->size = size;
        s->align = align ? align : 1;
        s->out_sec = os;
        s->is_text_start = strcmp(nm, ".text.start") == 0;
        strncpy(s->name, nm, sizeof(s->name) - 1);
        s->name[sizeof(s->name) - 1] = '\0';
    }
}

/* resolve a relocation symbol to a VA */
static uint64_t ld_sym_va(struct LdIn *o, uint32_t sym_idx) {
    if ((int)sym_idx >= o->nsyms) {
        error_nof(strcat2("bad symbol index in '", strcat2(o->path, "'")));
    }
    uint8_t *sym = o->symtab + (uint64_t)sym_idx * 24;
    uint32_t shndx = (uint32_t)bb_read_le(sym + 6, 2);
    uint64_t value = bb_read_le(sym + 8, 8);
    uint8_t bind = (uint8_t)(bb_read_le(sym + 4, 1) >> 4);
    char *name = (char *)(o->symstr + bb_read_le(sym + 0, 4));

    if (bind == STB_LOCAL) {
        /* section-relative */
        if (shndx == 0 || shndx == SHN_ABS) {
            return value;
        }
        if (shndx >= (uint32_t)o->shnum) {
            error_nof(strcat2("bad section index in '", strcat2(o->path, "'")));
        }
        int compact = o->orig_to_compact[shndx];
        if (compact < 0) {
            error_nof(strcat2("local symbol in discarded section: '",
                              strcat2(name, "'")));
        }
        return o->secs[compact].out_va + value;
    }

    /* global */
    int gi = ld_find_sym(name);
    if (gi < 0) {
        error_nof(strcat2("undefined symbol '", strcat2(name, "'")));
    }
    return ldsyms[gi].value;
}

/* ---- link: symbol collection, layout, relocation, output ---- */

static void ld_collect_symbols(void) {
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 1; k < o->nsyms; k++) {
            uint8_t *sym = o->symtab + (uint64_t)k * 24;
            uint8_t bind = (uint8_t)(bb_read_le(sym + 4, 1) >> 4);
            if (bind != STB_GLOBAL && bind != STB_WEAK) {
                continue;
            }
            char *name = (char *)(o->symstr + bb_read_le(sym + 0, 4));
            if (!name[0]) {
                continue;
            }
            uint32_t shndx = (uint32_t)bb_read_le(sym + 6, 2);
            uint64_t size = bb_read_le(sym + 16, 8);
            int gi = ld_find_sym(name);
            if (gi < 0) {
                gi = ld_add_sym(name);
            }
            struct LdSym *s = &ldsyms[gi];
            if (shndx == SHN_COMMON) {
                uint64_t align = bb_read_le(sym + 8, 8); /* value field = align */
                if (!s->defined && !s->is_common) {
                    s->is_common = true;
                    s->common_size = size;
                    s->common_align = align ? align : 1;
                } else if (s->is_common && size > s->common_size) {
                    s->common_size = size;
                }
                continue;
            }
            if (shndx == SHN_UNDEF) {
                /* a reference gives its type to a definition that has none,
                 * as GNU ld takes it: an object declared "extern char x[]"
                 * in one file is an object though its own file says nothing */
                if (s->type == STT_NOTYPE) {
                    s->type = (uint8_t)(bb_read_le(sym + 4, 1) & 0xF);
                }
                continue;
            }
            if (s->defined) {
                error_nof(strcat2("duplicate symbol '", strcat2(name, "'")));
            }
            s->defined = true;
            s->size = size;
            if (s->type == STT_NOTYPE) {
                s->type = (uint8_t)(bb_read_le(sym + 4, 1) & 0xF);
            }
            s->is_common = false;
        }
    }
}

static uint64_t align_up64(uint64_t v, uint64_t a) {
    return (v + a - 1) / a * a;
}

/* the COMMON symbols at the end of .bss, each aligned as it asks; the
 * address after the last one is left in *at */
static void ld_place_common(uint64_t *at) {
    for (int i = 0; i < ldsyms_len; i++) {
        struct LdSym *s = &ldsyms[i];
        if (s->is_common) {
            *at = align_up64(*at, s->common_align);
            s->value = *at;
            s->defined = true;
            s->sec = LD_BSS;
            *at += s->common_size;
        }
    }
}

static void ld_layout(void) {
    bb_init(&ld_text);
    bb_init(&ld_rodata);
    bb_init(&ld_data);

    /* VA plan: VA == IMAGE_BASE + file offset; the ld_text buffer starts at
     * file offset 0x1000 (headers live in the first page of the file). */
    va_text = IMAGE_BASE;
    uint64_t off = 0x1000; /* file offset cursor */

    /* .text.start of every object first, then .text */
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < nldins; i++) {
            struct LdIn *o = &ldins[i];
            for (int k = 0; k < o->nsecs; k++) {
                struct LdInSec *s = &o->secs[k];
                bool want = pass == 0 ? s->is_text_start
                                      : (s->out_sec == 0 && !s->is_text_start);
                if (!want) {
                    continue;
                }
                uint64_t aligned_va = align_up64(va_text + off, s->align);
                off = aligned_va - va_text;
                while ((uint64_t)ld_text.len < off - 0x1000) {
                    bb_put8(&ld_text, 0);
                }
                s->out_va = va_text + off;
                if (s->data) {
                    bb_put(&ld_text, s->data, s->size);
                } else {
                    for (uint64_t b = 0; b < s->size; b++) {
                        bb_put8(&ld_text, 0);
                    }
                }
                off += s->size;
            }
        }
    }
    text_start_len = 0;
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 0; k < o->nsecs; k++) {
            if (o->secs[k].is_text_start) {
                text_start_len += o->secs[k].size;
            }
        }
    }

    /* rodata */
    uint64_t ro_va = align_up64(va_text + off, 4096);
    uint64_t ro_off = ro_va - va_text;
    while ((uint64_t)ld_text.len < ro_off - 0x1000) {
        bb_put8(&ld_text, 0);
    }
    va_rodata = ro_va;
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 0; k < o->nsecs; k++) {
            struct LdInSec *s = &o->secs[k];
            if (s->out_sec != 1) {
                continue;
            }
            uint64_t aligned = align_up64(va_rodata + ld_rodata.len, s->align);
            while ((uint64_t)ld_rodata.len < aligned - va_rodata) {
                bb_put8(&ld_rodata, 0);
            }
            s->out_va = va_rodata + ld_rodata.len;
            if (s->data) {
                bb_put(&ld_rodata, s->data, s->size);
            }
        }
    }

    /* data */
    uint64_t da_va = align_up64(va_rodata + ld_rodata.len, 4096);
    va_data = da_va;
    uint64_t da_off = da_va - va_text;
    va_bss = align_up64(da_va + 0, 4096);
    sz_bss = 0;
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 0; k < o->nsecs; k++) {
            struct LdInSec *s = &o->secs[k];
            if (s->out_sec != 2) {
                continue;
            }
            uint64_t aligned = align_up64(va_data + ld_data.len, s->align);
            while ((uint64_t)ld_data.len < aligned - va_data) {
                bb_put8(&ld_data, 0);
            }
            s->out_va = va_data + ld_data.len;
            if (s->data) {
                bb_put(&ld_data, s->data, s->size);
            }
        }
    }
    uint64_t da_end = va_data + ld_data.len;
    va_bss = align_up64(da_end, 4096);
    sz_bss = 0;
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 0; k < o->nsecs; k++) {
            struct LdInSec *s = &o->secs[k];
            if (s->out_sec != 3) {
                continue;
            }
            uint64_t aligned = align_up64(va_bss + sz_bss, s->align);
            sz_bss = aligned - va_bss;
            s->out_va = va_bss + sz_bss;
            sz_bss += s->size;
        }
    }

    /* COMMON symbols get bss space */
    uint64_t common_at = va_bss + sz_bss;
    ld_place_common(&common_at);
    sz_bss = common_at - va_bss;

    /* the four output sections as they came out, for the relocations */
    nldouts = 4;
    for (int i = 0; i < nldouts; i++) {
        ldouts[i].type = SHT_PROGBITS;
        ldouts[i].flags = 0;
        ldouts[i].buf.data = NULL;
        ldouts[i].buf.len = 0;
    }
    ldouts[LD_TEXT].va = va_text + 0x1000;
    ldouts[LD_TEXT].buf = ld_text;
    ldouts[LD_RODATA].va = va_rodata;
    ldouts[LD_RODATA].buf = ld_rodata;
    ldouts[LD_DATA].va = va_data;
    ldouts[LD_DATA].buf = ld_data;
    ldouts[LD_BSS].type = SHT_NOBITS;
    ldouts[LD_BSS].va = va_bss;
    ldouts[LD_BSS].size = sz_bss;
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 0; k < o->nsecs; k++) {
            o->secs[k].out = &ldouts[o->secs[k].out_sec];
        }
    }

    (void)da_off;
}

static void ld_assign_global_values(void) {
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 1; k < o->nsyms; k++) {
            uint8_t *sym = o->symtab + (uint64_t)k * 24;
            uint8_t bind = (uint8_t)(bb_read_le(sym + 4, 1) >> 4);
            if (bind != STB_GLOBAL && bind != STB_WEAK) {
                continue;
            }
            char *name = (char *)(o->symstr + bb_read_le(sym + 0, 4));
            if (!name[0]) {
                continue;
            }
            uint32_t shndx = (uint32_t)bb_read_le(sym + 6, 2);
            if (shndx == SHN_UNDEF || shndx == SHN_COMMON) {
                continue;
            }
            int gi = ld_find_sym(name);
            if (gi < 0 || !ldsyms[gi].defined) {
                continue;
            }
            struct LdSym *s = &ldsyms[gi];
            if (ld_kernel && s->by_link) {
                error_nof(strcat2("'", strcat2(name, strcat2("' is defined both by an object and by the kernel's layout (",
                                                                  strcat2(o->path, ")")))));
            }
            if (s->value != 0) {
                continue; /* already assigned */
            }
            if (shndx == SHN_ABS) {
                /* ".globl name" on a constant of the assembly */
                s->value = bb_read_le(sym + 8, 8);
                s->absolute = true;
                continue;
            }
            if (shndx >= o->shnum) {
                continue;
            }
            int compact = o->orig_to_compact[shndx];
            if (compact < 0) {
                continue;
            }
            s->sec = o->secs[compact].out_sec;
            s->value = o->secs[compact].out_va + bb_read_le(sym + 8, 8);
        }
    }
}

/* the name of the symbol a relocation names: a section's own has none */
static char *ld_sym_name(struct LdIn *o, uint32_t sym_idx) {
    uint8_t *sym = o->symtab + (uint64_t)sym_idx * 24;
    return (char *)(o->symstr + bb_read_le(sym + 0, 4));
}

/* an instruction of the assembly whose target is farther than it reaches */
static void ld_rel_out_of_reach(struct LdIn *o, struct LdRela *r, uint64_t P) {
    char *name = ld_sym_name(o, r->sym);
    error_nof(strcat2("0x", strcat2(x2s(P), strcat2(" in '", strcat2(
                          o->path, name[0] ? strcat2("' cannot reach '", strcat2(name, "'"))
                                           : (char *)"' cannot reach its target")))));
}

static void ld_apply_relas(void) {
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 0; k < o->nrelas; k++) {
            struct LdRela *r = &o->relas[k];
            if (r->sec >= (uint32_t)o->shnum) {
                error_nof(strcat2("bad section index in '", strcat2(o->path, "'")));
            }
            int compact = o->orig_to_compact[r->sec];
            if (compact < 0) {
                continue; /* reloc into a discarded section */
            }
            struct LdInSec *sec = &o->secs[compact];
            uint64_t P = sec->out_va + r->off;
            uint64_t S = ld_sym_va(o, r->sym);
            int64_t A = r->addend;
            uint8_t *where = ld_place(sec, P);
            if (!where) {
                continue; /* bss and the boot page tables: no bytes */
            }
            switch (r->rtype) {
            case R_AARCH64_ADR_PREL_PG_HI21:
            case R_AARCH64_ADR_PREL_LO21: {
                /* adrp counts pages from the page of its own address and adr
                 * counts bytes from the address itself; 21 bits, signed */
                bool pages = r->rtype == R_AARCH64_ADR_PREL_PG_HI21;
                uint64_t from = pages ? (P & ~0xFFFUL) : P;
                int64_t imm = ((int64_t)(S + (uint64_t)A) - (int64_t)from) >> (pages ? 12 : 0);
                if (imm < -(1LL << 20) || imm >= (1LL << 20)) {
                    ld_rel_out_of_reach(o, r, P);
                }
                uint64_t enc = (uint64_t)((imm & 0x1FFFFC) << 3) | (uint64_t)((imm & 3) << 29);
                uint64_t w = bb_read_le(where, 4);
                w = (w & ~((0x1FFFFC << 3) | (3u << 29))) | enc;
                bb_write_le(where, 4, w);
                break;
            }
            case R_AARCH64_ADD_ABS_LO12_NC:
            case R_AARCH64_LDST8_ABS_LO12_NC:
            case R_AARCH64_LDST16_ABS_LO12_NC:
            case R_AARCH64_LDST32_ABS_LO12_NC:
            case R_AARCH64_LDST64_ABS_LO12_NC:
            case R_AARCH64_LDST128_ABS_LO12_NC: {
                /* lo12 relocation; scaled per access size for LDST forms */
                int rightshift = 0;
                if (r->rtype == R_AARCH64_LDST16_ABS_LO12_NC) {
                    rightshift = 1;
                } else if (r->rtype == R_AARCH64_LDST32_ABS_LO12_NC) {
                    rightshift = 2;
                } else if (r->rtype == R_AARCH64_LDST64_ABS_LO12_NC) {
                    rightshift = 3;
                } else if (r->rtype == R_AARCH64_LDST128_ABS_LO12_NC) {
                    rightshift = 4;
                }
                uint64_t imm = ((S + (uint64_t)A) & 0xFFFUL) >> rightshift;
                uint64_t w = bb_read_le(where, 4);
                w = (w & ~(0xFFFUL << 10)) | (imm << 10);
                bb_write_le(where, 4, w);
                break;
            }
            case R_AARCH64_JUMP26:
            case R_AARCH64_CALL26: {
                int64_t imm = ((int64_t)(S + (uint64_t)A) - (int64_t)P) >> 2;
                if (imm < -(1LL << 25) || imm >= (1LL << 25)) {
                    ld_rel_out_of_reach(o, r, P);
                }
                uint64_t w = bb_read_le(where, 4);
                w = (w & ~0x03FFFFFFu) | ((uint64_t)imm & 0x03FFFFFFu);
                bb_write_le(where, 4, w);
                break;
            }
            case R_AARCH64_CONDBR19:
            case R_AARCH64_TSTBR14: {
                /* a conditional branch and a test-and-branch, of the
                 * assembly: their reach is small, and is checked */
                int bits = r->rtype == R_AARCH64_CONDBR19 ? 19 : 14;
                int64_t imm = ((int64_t)(S + (uint64_t)A) - (int64_t)P) >> 2;
                if (imm < -(1LL << (bits - 1)) || imm >= (1LL << (bits - 1))) {
                    ld_rel_out_of_reach(o, r, P);
                }
                uint64_t mask = (uint64_t)((1u << bits) - 1) << 5;
                uint64_t w = bb_read_le(where, 4);
                w = (w & ~mask) | (((uint64_t)imm << 5) & mask);
                bb_write_le(where, 4, w);
                break;
            }
            case R_AARCH64_LD_PREL_LO19: {
                /* a literal pool's entry, loaded PC-relative */
                int64_t imm = ((int64_t)(S + (uint64_t)A) - (int64_t)P) >> 2;
                if (imm < -(1LL << 18) || imm >= (1LL << 18)) {
                    ld_rel_out_of_reach(o, r, P);
                }
                uint64_t w = bb_read_le(where, 4);
                w = (w & ~(0x7FFFFu << 5)) | (((uint64_t)imm << 5) & (0x7FFFFu << 5));
                bb_write_le(where, 4, w);
                break;
            }
            case R_AARCH64_ABS64:
                bb_write_le(where, 8, S + (uint64_t)A);
                break;
            case R_AARCH64_ABS32:
            case R_AARCH64_ABS16: {
                /* an address in a word or a halfword of the assembly */
                uint64_t v = S + (uint64_t)A;
                int size = r->rtype == R_AARCH64_ABS32 ? 4 : 2;
                if (v >> (size * 8)) {
                    char *place = strcat2(size == 4 ? "a word" : "a halfword",
                                          strcat2(" in '", strcat2(o->path, "'")));
                    error_nof(strcat2("the address of '", strcat2(ld_sym_name(o, r->sym),
                                      strcat2("' does not fit in ", place))));
                }
                bb_write_le(where, size, v);
                break;
            }
            case R_AARCH64_PREL64:
                bb_write_le(where, 8, (uint64_t)((int64_t)(S + (uint64_t)A) - (int64_t)P));
                break;
            case R_AARCH64_PREL32:
            case R_AARCH64_PREL16: {
                /* the distance from the word to the symbol, in a word or a
                 * halfword of the assembly */
                int size = r->rtype == R_AARCH64_PREL32 ? 4 : 2;
                uint64_t d = (uint64_t)((int64_t)(S + (uint64_t)A) - (int64_t)P);
                if ((int64_t)d < -(1LL << (size * 8 - 1)) || (int64_t)d >= (1LL << (size * 8 - 1))) {
                    error_nof(strcat2("the distance from 0x", strcat2(x2s(P), strcat2(" to '", strcat2(
                                          ld_sym_name(o, r->sym), strcat2("' does not fit in ", size == 4
                                              ? "a word" : "a halfword"))))));
                }
                bb_write_le(where, size, d);
                break;
            }
            case R_AARCH64_NONE:
            case R_AARCH64_GLOB_DAT:
                break;
            default:
                error_nof(strcat2("unsupported relocation type ",
                                  strcat2(i2s((long)r->rtype),
                                          strcat2(" in '", strcat2(o->path, "'")))));
            }
        }
    }
}

static void ld_write_exec(char *path) {
    /* entry */
    int gi = ld_find_sym((char *)"_start");
    if (gi < 0 || !ldsyms[gi].defined) {
        error_nof("undefined reference to _start");
    }
    uint64_t entry = ldsyms[gi].value;

    struct ByteBuf out;
    bb_init(&out);

    uint64_t text_off = 0x1000;
    uint64_t ro_off = va_rodata - va_text;
    uint64_t da_off = va_data - va_text;
    uint64_t text_filesz = ro_off - text_off;
    uint64_t ro_filesz = da_off - ro_off;
    uint64_t da_filesz = va_bss - va_data;
    uint64_t da_memsz = da_filesz + sz_bss;

    /* phdrs: 1 = RX headers+text, 2 = R rodata, 3 = RW data+bss */
    int phnum = 3;

    uint8_t ehdr[64];
    memset(ehdr, 0, sizeof(ehdr));
    ehdr[0] = 0x7F;
    ehdr[1] = 'E';
    ehdr[2] = 'L';
    ehdr[3] = 'F';
    ehdr[4] = ELFCLASS64;
    ehdr[5] = ELFDATA2LSB;
    ehdr[6] = EV_CURRENT;
    ehdr[7] = ELFOSABI_MALIX;
    bb_write_le(ehdr + 16, 2, ET_EXEC);
    bb_write_le(ehdr + 18, 2, EM_AARCH64);
    bb_write_le(ehdr + 20, 4, EV_CURRENT);
    bb_write_le(ehdr + 24, 8, entry);
    bb_write_le(ehdr + 32, 8, 64); /* e_phoff */
    bb_write_le(ehdr + 40, 8, 0);  /* e_shoff = 0 */
    bb_write_le(ehdr + 48, 4, 0);  /* e_flags */
    bb_write_le(ehdr + 52, 2, 64); /* e_ehsize */
    bb_write_le(ehdr + 54, 2, 56); /* e_phentsize */
    bb_write_le(ehdr + 56, 2, (uint64_t)phnum);
    bb_write_le(ehdr + 58, 2, 64); /* e_shentsize */
    bb_write_le(ehdr + 60, 2, 0);  /* e_shnum */
    bb_write_le(ehdr + 62, 2, 0);  /* e_shstrndx */
    bb_put(&out, ehdr, 64);

    uint8_t ph[56];
    /* RX: headers + text */
    memset(ph, 0, sizeof(ph));
    bb_write_le(ph + 0, 4, PT_LOAD);
    bb_write_le(ph + 4, 4, PF_R | PF_X);
    bb_write_le(ph + 8, 8, 0);
    bb_write_le(ph + 16, 8, va_text);
    bb_write_le(ph + 24, 8, va_text);
    bb_write_le(ph + 32, 8, text_off + text_filesz);
    bb_write_le(ph + 40, 8, text_off + text_filesz);
    bb_write_le(ph + 48, 8, 4096);
    bb_put(&out, ph, 56);
    /* R: rodata */
    memset(ph, 0, sizeof(ph));
    bb_write_le(ph + 0, 4, PT_LOAD);
    bb_write_le(ph + 4, 4, PF_R);
    bb_write_le(ph + 8, 8, ro_off);
    bb_write_le(ph + 16, 8, va_rodata);
    bb_write_le(ph + 24, 8, va_rodata);
    bb_write_le(ph + 32, 8, ro_filesz);
    bb_write_le(ph + 40, 8, ro_filesz);
    bb_write_le(ph + 48, 8, 4096);
    bb_put(&out, ph, 56);
    /* RW: data + bss */
    memset(ph, 0, sizeof(ph));
    bb_write_le(ph + 0, 4, PT_LOAD);
    bb_write_le(ph + 4, 4, PF_R | PF_W);
    bb_write_le(ph + 8, 8, da_off);
    bb_write_le(ph + 16, 8, va_data);
    bb_write_le(ph + 24, 8, va_data);
    bb_write_le(ph + 32, 8, da_filesz);
    bb_write_le(ph + 40, 8, da_memsz);
    bb_write_le(ph + 48, 8, 4096);
    bb_put(&out, ph, 56);

    /* pad to 0x1000, then text */
    while (out.len < text_off) {
        bb_put8(&out, 0);
    }
    bb_put(&out, ld_text.data, ro_off - text_off);
    /* rodata */
    while (out.len < ro_off) {
        bb_put8(&out, 0);
    }
    bb_put(&out, ld_rodata.data, ld_rodata.len);
    /* data (+ zero padding up to the bss start, as claimed by p_filesz) */
    while (out.len < da_off) {
        bb_put8(&out, 0);
    }
    bb_put(&out, ld_data.data, ld_data.len);
    while (out.len < da_off + da_filesz) {
        bb_put8(&out, 0);
    }

    /* ---- symbol + section tables (not allocated; for tooling/debugging) ---- */
    struct ByteBuf symtab, strtab, shstrtab;
    bb_init(&symtab);
    bb_init(&strtab);
    bb_init(&shstrtab);
    bb_put8(&strtab, 0);
    /* null symbol */
    for (int i = 0; i < 24; i++) {
        bb_put8(&symtab, 0);
    }

    uint64_t symcount = 1;
    uint64_t first_nonlocal = 1;

    /* local symbols per object, in argv order */
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 1; k < o->nsyms; k++) {
            uint8_t *sym = o->symtab + (uint64_t)k * 24;
            uint8_t info = bb_read_le(sym + 4, 1);
            uint8_t bind = (uint8_t)(info >> 4);
            uint8_t type = (uint8_t)(info & 0xF);
            uint32_t shndx = (uint32_t)bb_read_le(sym + 6, 2);
            if (bind != STB_LOCAL || type == STT_FILE || type == STT_SECTION) {
                continue;
            }
            if (shndx == 0 || shndx >= SHN_LORESERVE) {
                continue;
            }
            int compact = o->orig_to_compact[(int)shndx & 0xFFFF];
            if (compact < 0) {
                continue;
            }
            uint64_t va = o->secs[compact].out_va + bb_read_le(sym + 8, 8);
            uint64_t soff;
            if (va < va_rodata) {
                soff = 1;
            } else if (va < va_data) {
                soff = 2;
            } else if (va < va_bss) {
                soff = 3;
            } else {
                soff = 4;
            }
            uint64_t off = strtab.len;
            char *nm = (char *)(o->symstr + bb_read_le(sym + 0, 4));
            bb_put(&strtab, nm, strlen(nm) + 1);
            uint8_t ent[24];
            memset(ent, 0, sizeof(ent));
            bb_write_le(ent + 0, 4, off);
            bb_write_le(ent + 4, 1, (uint64_t)((STB_LOCAL << 4) | type));
            bb_write_le(ent + 6, 2, soff);
            bb_write_le(ent + 8, 8, va);
            bb_write_le(ent + 16, 8, bb_read_le(sym + 16, 8));
            bb_put(&symtab, ent, 24);
            symcount++;
        }
    }
    first_nonlocal = symcount;
    /* defined globals */
    for (int i = 0; i < ldsyms_len; i++) {
        if (!ldsyms[i].defined) {
            continue;
        }
        uint64_t va = ldsyms[i].value;
        uint64_t soff;
        if (va < va_rodata) {
            soff = 1;
        } else if (va < va_data) {
            soff = 2;
        } else if (va < va_bss) {
            soff = 3;
        } else {
            soff = 4;
        }
        uint64_t off = strtab.len;
        bb_put(&strtab, ldsyms[i].name, strlen(ldsyms[i].name) + 1);
        uint8_t ent[24];
        memset(ent, 0, sizeof(ent));
        bb_write_le(ent + 0, 4, off);
        bb_write_le(ent + 4, 1, (uint64_t)((STB_GLOBAL << 4) | STT_NOTYPE));
        bb_write_le(ent + 6, 2, soff);
        bb_write_le(ent + 8, 8, va);
        bb_write_le(ent + 16, 8, ldsyms[i].size);
        bb_put(&symtab, ent, 24);
        symcount++;
    }

    uint64_t symtab_off = out.len;
    bb_put(&out, symtab.data, symtab.len);
    uint64_t strtab_off = out.len;
    bb_put(&out, strtab.data, strtab.len);
    uint64_t shstr_off_in = 0;
    bb_put8(&shstrtab, 0);
#define LD_SHNAME(s) do { shstr_off_in = shstrtab.len; bb_put(&shstrtab, s, strlen(s) + 1); } while (0)

    /* section headers: null, .text, .rodata, .data, .bss, .symtab, .strtab,
     * .shstrtab */
    uint8_t shdrs[8 * 64];
    memset(shdrs, 0, sizeof(shdrs));
    uint64_t da_end_va = va_data + da_filesz;

    LD_SHNAME(".text");
    bb_write_le(shdrs + 64 + 0, 4, (uint64_t)shstr_off_in);
    bb_write_le(shdrs + 64 + 4, 4, SHT_PROGBITS);
    bb_write_le(shdrs + 64 + 8, 8, SHF_ALLOC | SHF_EXECINSTR);
    /* the first page of the segment holds the headers, not code */
    bb_write_le(shdrs + 64 + 16, 8, va_text + text_off);
    bb_write_le(shdrs + 64 + 24, 8, text_off);
    bb_write_le(shdrs + 64 + 32, 8, text_filesz);
    bb_write_le(shdrs + 64 + 40, 4, 0);
    bb_write_le(shdrs + 64 + 44, 4, 0);
    bb_write_le(shdrs + 64 + 48, 8, 4);

    LD_SHNAME(".rodata");
    bb_write_le(shdrs + 128 + 0, 4, (uint64_t)shstr_off_in);
    bb_write_le(shdrs + 128 + 4, 4, SHT_PROGBITS);
    bb_write_le(shdrs + 128 + 8, 8, SHF_ALLOC);
    bb_write_le(shdrs + 128 + 16, 8, va_rodata);
    bb_write_le(shdrs + 128 + 24, 8, ro_off);
    bb_write_le(shdrs + 128 + 32, 8, ro_filesz);
    bb_write_le(shdrs + 128 + 48, 8, 8);

    LD_SHNAME(".data");
    bb_write_le(shdrs + 192 + 0, 4, (uint64_t)shstr_off_in);
    bb_write_le(shdrs + 192 + 4, 4, SHT_PROGBITS);
    bb_write_le(shdrs + 192 + 8, 8, SHF_ALLOC | SHF_WRITE);
    bb_write_le(shdrs + 192 + 16, 8, va_data);
    bb_write_le(shdrs + 192 + 24, 8, da_off);
    bb_write_le(shdrs + 192 + 32, 8, va_bss > da_end_va ? da_end_va - va_data
                                                        : da_filesz);
    bb_write_le(shdrs + 192 + 48, 8, 8);

    LD_SHNAME(".bss");
    bb_write_le(shdrs + 256 + 0, 4, (uint64_t)shstr_off_in);
    bb_write_le(shdrs + 256 + 4, 4, SHT_NOBITS);
    bb_write_le(shdrs + 256 + 8, 8, SHF_ALLOC | SHF_WRITE);
    bb_write_le(shdrs + 256 + 16, 8, va_bss);
    bb_write_le(shdrs + 256 + 24, 8, da_off);
    bb_write_le(shdrs + 256 + 32, 8, sz_bss);
    bb_write_le(shdrs + 256 + 48, 8, 8);

    LD_SHNAME(".symtab");
    bb_write_le(shdrs + 320 + 0, 4, (uint64_t)shstr_off_in);
    bb_write_le(shdrs + 320 + 4, 4, SHT_SYMTAB);
    bb_write_le(shdrs + 320 + 16, 8, 0);
    bb_write_le(shdrs + 320 + 24, 8, symtab_off);
    bb_write_le(shdrs + 320 + 32, 8, symtab.len);
    bb_write_le(shdrs + 320 + 40, 4, 6); /* sh_link -> strtab */
    bb_write_le(shdrs + 320 + 44, 4, first_nonlocal);
    bb_write_le(shdrs + 320 + 48, 8, 8);
    bb_write_le(shdrs + 320 + 56, 8, 24);

    LD_SHNAME(".strtab");
    bb_write_le(shdrs + 384 + 0, 4, (uint64_t)shstr_off_in);
    bb_write_le(shdrs + 384 + 4, 4, SHT_STRTAB);
    bb_write_le(shdrs + 384 + 24, 8, strtab_off);
    bb_write_le(shdrs + 384 + 32, 8, strtab.len);

    uint64_t shstrtab_off = out.len;
    bb_put(&out, shstrtab.data, shstrtab.len);
    LD_SHNAME(".shstrtab");
    bb_write_le(shdrs + 448 + 0, 4, (uint64_t)shstr_off_in);
    bb_write_le(shdrs + 448 + 4, 4, SHT_STRTAB);
    bb_write_le(shdrs + 448 + 24, 8, shstrtab_off);
    bb_write_le(shdrs + 448 + 32, 8, shstrtab.len);
    bb_write_le(shdrs + 448 + 48, 8, 1);

    uint64_t shoff = out.len;
    bb_put(&out, shdrs, sizeof(shdrs));

    /* patch the ELF header with section info */
    bb_write_le(ehdr + 40, 8, shoff);
    bb_write_le(ehdr + 58, 2, 64);
    bb_write_le(ehdr + 60, 2, 8);
    bb_write_le(ehdr + 62, 2, 7); /* e_shstrndx -> .shstrtab */
    for (int i = 0; i < 64; i++) {
        out.data[i] = ehdr[i];
    }

    int fd = open_output(path, 0755);
    if (fd < 0) {
        error_nof(strcat2("cannot create '", strcat2(path, "'")));
    }
    ssize_t wn = write(fd, out.data, out.len);
    if (wn != (ssize_t)out.len) {
        close(fd);
        error_nof("write failed");
    }
    close(fd);
}

static void link_objects(char **inputs, int ninputs, char *out_path) {
    nldins = 0;
    ldins = NULL;
    ldsyms_len = 0;
    for (int i = 0; i < ninputs; i++) {
        ld_load(inputs[i]);
    }
    for (int i = 0; i < nldins; i++) {
        ld_parse(&ldins[i]);
    }
    ld_collect_symbols();
    /* undefined / common-only check */
    for (int i = 0; i < ldsyms_len; i++) {
        if (!ldsyms[i].defined && !ldsyms[i].is_common) {
            error_nof(strcat2("undefined reference to '", strcat2(ldsyms[i].name, "'")));
        }
    }
    ld_layout();
    ld_assign_global_values();
    ld_apply_relas();
    ld_write_exec(out_path);
}

/* ---- the kernel ----
 *
 * What kernel/linker.ld says is built in here, and `mcc -kernel BASE` links
 * by it: the loader puts the image at BASE, physical, and it runs at
 * 0xffffff8000000000 + BASE, where every address in it is written for.  Five
 * sections, each on a page of its own: .text, with the boot code of
 * .text.boot before all other code; .rodata; .data; .bss; and the boot page
 * tables, behind which the script lays the boot stack and the four stacks
 * the secondary CPUs start on.  The image is the bytes from the first
 * address to the end of .data.
 *
 * scripts/test_ld.py links the same objects with GNU ld and the script, and
 * wants the same image, the same sections and the same symbols. */

#define KERNEL_VA_OFFSET 0xFFFFFF8000000000ULL
#define PT_GNU_STACK  0x6474E551u

/* the symbols kernel/linker.ld defines; their values come from the layout */
static const char *const ld_kernel_syms[] = {
    "__kernel_start", "_start_phys", "__progbits_end", "__bss_start", "__bss_end",
    "__boot_stack_bottom", "__boot_stack_top", "__sec_stacks", "__sec_stacks_end",
    "__kernel_end", "__progbits_size", "__image_size", "__kernel_end_phys",
    "KERNEL_VA_OFFSET", "KERNEL_PHYS_BASE",
};

static struct LdSym *ld_kernel_define(char *name, uint64_t value, int sec) {
    struct LdSym *s = &ldsyms[ld_find_sym(name)];
    s->value = value;
    s->sec = sec;
    s->absolute = sec < 0;
    return s;
}

/* the input sections of one output section at the location counter, in the
 * order of the files; in .text those of .text.boot come before the rest,
 * whatever file they are in */
static uint64_t ld_kernel_place(int out_sec, bool boot_only, uint64_t dot) {
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 0; k < o->nsecs; k++) {
            struct LdInSec *s = &o->secs[k];
            bool boot = strcmp(s->name, ".text.boot") == 0;
            if (s->out_sec != out_sec || boot != boot_only) {
                continue;
            }
            struct LdOutSec *out = &ldouts[out_sec];
            uint64_t at = align_up64(dot, s->align);
            if (out->type != SHT_NOBITS) {
                while (out->buf.len < at - out->va) {
                    bb_put8(&out->buf, 0);
                }
                for (uint64_t b = 0; b < s->size; b++) {
                    bb_put8(&out->buf, s->data ? s->data[b] : 0);
                }
            }
            s->out = out;
            s->out_va = at;
            dot = at + s->size;
        }
    }
    return dot;
}

/* the alignment of an output section: a page, or what one of its sections
 * asks for when that is more */
static uint64_t ld_kernel_align(int out_sec) {
    uint64_t align = 4096;
    for (int i = 0; i < nldins; i++) {
        for (int k = 0; k < ldins[i].nsecs; k++) {
            if (ldins[i].secs[k].out_sec == out_sec && ldins[i].secs[k].align > align) {
                align = ldins[i].secs[k].align;
            }
        }
    }
    return align;
}

/* an output section that begins on a page, or further on when one of its
 * sections is aligned further: its address, and the counter after what it
 * holds */
static uint64_t ld_kernel_section(int out_sec, uint64_t dot) {
    ldouts[out_sec].align = ld_kernel_align(out_sec);
    ldouts[out_sec].va = align_up64(dot, ldouts[out_sec].align);
    return ld_kernel_place(out_sec, false, ldouts[out_sec].va);
}

static void ld_kernel_layout(void) {
    static const char *const names[5] = {".text", ".rodata", ".data", ".bss", ".boot.pgtables"};
    nldouts = 5;
    for (int i = 0; i < 5; i++) {
        struct LdOutSec *out = &ldouts[i];
        out->name = (char *)names[i];
        out->type = i == LD_BSS || i == LD_PGTABLES ? SHT_NOBITS : SHT_PROGBITS;
        out->flags = SHF_ALLOC | (i == LD_TEXT ? SHF_EXECINSTR : 0) |
                     (i >= LD_DATA ? SHF_WRITE : 0);
        bb_init(&out->buf);
    }
    uint64_t base = KERNEL_VA_OFFSET + ld_kernel_base;

    ldouts[LD_TEXT].align = ld_kernel_align(LD_TEXT);
    ldouts[LD_TEXT].va = align_up64(base, ldouts[LD_TEXT].align);
    uint64_t dot = ld_kernel_place(LD_TEXT, true, ldouts[LD_TEXT].va);
    dot = ld_kernel_place(LD_TEXT, false, dot);
    ldouts[LD_TEXT].size = dot - ldouts[LD_TEXT].va;
    ld_kernel_define("__kernel_start", base, LD_TEXT);

    dot = ld_kernel_section(LD_RODATA, dot);
    ldouts[LD_RODATA].size = dot - ldouts[LD_RODATA].va;

    /* the script ends .data on an 8-byte boundary, inside the section */
    struct LdOutSec *data = &ldouts[LD_DATA];
    dot = ld_kernel_section(LD_DATA, dot);
    uint64_t data_end = align_up64(dot, 8);
    while (data->buf.len < data_end - data->va) {
        bb_put8(&data->buf, 0);
    }
    data->size = data_end - data->va;
    dot = data_end;
    ld_kernel_define("__progbits_end", dot, LD_DATA);

    dot = ld_kernel_section(LD_BSS, dot);
    ld_kernel_define("__bss_start", ldouts[LD_BSS].va, LD_BSS);
    uint64_t common_at = dot;
    ld_place_common(&common_at);
    /* and .bss on 16 bytes, for the loop that zeroes it */
    dot = align_up64(common_at, 16);
    ldouts[LD_BSS].size = dot - ldouts[LD_BSS].va;
    ld_kernel_define("__bss_end", dot, LD_BSS);

    /* the boot page tables, then the stacks behind them */
    dot = ld_kernel_section(LD_PGTABLES, dot);
    dot = align_up64(dot, 4096);
    ld_kernel_define("__boot_stack_bottom", dot, LD_PGTABLES);
    dot += 16384;
    ld_kernel_define("__boot_stack_top", dot, LD_PGTABLES);
    dot = align_up64(dot, 4096);
    ld_kernel_define("__sec_stacks", dot, LD_PGTABLES);
    dot += 4 * 16384;
    ld_kernel_define("__sec_stacks_end", dot, LD_PGTABLES);
    dot = align_up64(dot, 4096);
    ldouts[LD_PGTABLES].size = dot - ldouts[LD_PGTABLES].va;
    ld_kernel_define("__kernel_end", dot, LD_PGTABLES);

    /* three of them are what the boot code compares with what it finds: the
     * size of the image, physical */
    ld_kernel_define("__progbits_size", data_end - base, -1);
    ld_kernel_define("__image_size", dot - base, -1);
    ld_kernel_define("__kernel_end_phys", dot - KERNEL_VA_OFFSET, -1);
    /* and the two the script is written in */
    ld_kernel_define("KERNEL_VA_OFFSET", KERNEL_VA_OFFSET, -1);
    ld_kernel_define("KERNEL_PHYS_BASE", ld_kernel_base, -1);
}

/* the two symbols that need an object's: where execution begins, and the
 * check the script makes on the boot code */
static void ld_kernel_finish(void) {
    int gi = ld_find_sym("_start");
    if (gi < 0 || !ldsyms[gi].defined || ldsyms[gi].by_link) {
        error_nof("undefined reference to _start");
    }
    ld_kernel_define("_start_phys", ldsyms[gi].value - KERNEL_VA_OFFSET, -1);

    gi = ld_find_sym("__reloc_code_end");
    if (gi >= 0 && ldsyms[gi].defined && !ldsyms[gi].by_link &&
        ldsyms[gi].value - ldouts[LD_TEXT].va > 4096) {
        error_nof("boot: the relocation code does not fit in the first page of the image");
    }
}

/* a symbol of the kernel's map, which is sorted by address */
struct LdMapSym {
    uint64_t va;
    uint64_t size;
    int sec;
    bool global;
    char *name;
};

static struct LdMapSym *ld_map;
static int nldmap, ldmap_cap;

static void ld_map_add(char *name, uint64_t va, uint64_t size, int sec, bool global) {
    if (nldmap >= ldmap_cap) {
        ldmap_cap = ldmap_cap ? ldmap_cap * 2 : 256;
        ld_map = (struct LdMapSym *)xrealloc(ld_map, sizeof(struct LdMapSym) * (size_t)ldmap_cap);
    }
    struct LdMapSym *m = &ld_map[nldmap++];
    m->va = va;
    m->size = size;
    m->sec = sec;
    m->global = global;
    m->name = name;
}

static bool ld_map_before(struct LdMapSym *a, struct LdMapSym *b) {
    if (a->va != b->va) {
        return a->va < b->va;
    }
    return strcmp(a->name, b->name) < 0;
}

/* one symbol of an output table */
static void ld_emit_sym(struct ByteBuf *symtab, struct ByteBuf *strtab, char *name,
                        uint64_t value, uint64_t size, uint8_t bind, uint8_t type,
                        uint16_t shndx) {
    uint64_t off = strtab->len;
    bb_put(strtab, (uint8_t *)name, strlen(name) + 1);
    uint8_t ent[24];
    memset(ent, 0, sizeof(ent));
    bb_write_le(ent + 0, 4, off);
    bb_write_le(ent + 4, 1, (uint64_t)((bind << 4) | type));
    bb_write_le(ent + 6, 2, shndx);
    bb_write_le(ent + 8, 8, value);
    bb_write_le(ent + 16, 8, size);
    bb_put(symtab, ent, 24);
}

static void ld_put(struct ByteBuf *out, uint8_t *data, size_t len) {
    if (len) {
        bb_put(out, data, len);
    }
}

static void ld_pad(struct ByteBuf *out, size_t to) {
    while (out->len < to) {
        bb_put8(out, 0);
    }
}

static void ld_write_file(char *path, uint8_t *data, size_t len, uint32_t mode) {
    int fd = open_output(path, mode);
    if (fd < 0) {
        error_nof(strcat2("cannot create '", strcat2(path, "'")));
    }
    ssize_t wn = write(fd, data, len);
    if (wn != (ssize_t)len) {
        close(fd);
        error_nof(strcat2("writing '", strcat2(path, "' failed")));
    }
    close(fd);
}

/* the name of a file that belongs to the output: its suffix in place of
 * the output's, or added to it */
static char *ld_kernel_sibling(char *out_path, char *suffix) {
    char *dot = NULL;
    for (char *p = out_path; *p; p++) {
        if (*p == '.') {
            dot = p;
        } else if (*p == '/') {
            dot = NULL;
        }
    }
    if (dot) {
        return strcat2(xstrndup(out_path, (size_t)(dot - out_path)), suffix);
    }
    return strcat2(out_path, suffix);
}

/* the ELF, with the symbols; the image, the bytes the loader wants; and the
 * map, the symbols by address */
static void ld_kernel_write(char *elf_path) {
    struct LdOutSec *text = &ldouts[LD_TEXT];
    struct LdOutSec *ro = &ldouts[LD_RODATA];
    struct LdOutSec *data = &ldouts[LD_DATA];
    uint64_t base = ld_kernel_base + KERNEL_VA_OFFSET;
    uint64_t entry = ldsyms[ld_find_sym("_start_phys")].value;

    /* a local symbol of the kernel's table: each object keeps its own, but a
     * file's name and a section's do not count, and neither does one in a
     * section that was dropped.  `sec` gets the output section, -1 for an
     * absolute symbol, and `va` its address */
    struct LdLocal {
        char *name;
        uint64_t va;
        uint64_t size;
        int sec;
        uint8_t type;
    };
    struct LdLocal *locals = NULL;
    int nlocals = 0, locals_cap = 0;
    /* a section with no byte and no symbol in it is not written, as GNU ld
     * does not write it */
    bool written[5];
    for (int i = 0; i < 5; i++) {
        written[i] = ldouts[i].size > 0;
    }
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 1; k < o->nsyms; k++) {
            uint8_t *sym = o->symtab + (uint64_t)k * 24;
            uint8_t info = bb_read_le(sym + 4, 1);
            uint8_t type = (uint8_t)(info & 0xF);
            uint32_t shndx = (uint32_t)bb_read_le(sym + 6, 2);
            char *nm = (char *)(o->symstr + bb_read_le(sym + 0, 4));
            if ((info >> 4) != STB_LOCAL || type == STT_FILE || type == STT_SECTION ||
                shndx == SHN_UNDEF) {
                continue;
            }
            int compact = shndx < o->shnum ? o->orig_to_compact[shndx] : -1;
            uint64_t va = bb_read_le(sym + 8, 8);
            int sec = -1;
            if (shndx != SHN_ABS) {
                if (compact < 0) {
                    continue;
                }
                va += o->secs[compact].out_va;
                sec = o->secs[compact].out_sec;
                written[sec] = true;
            }
            if (nlocals >= locals_cap) {
                locals_cap = locals_cap ? locals_cap * 2 : 256;
                locals = (struct LdLocal *)xrealloc(locals, sizeof(struct LdLocal) * (size_t)locals_cap);
            }
            locals[nlocals].name = nm;
            locals[nlocals].va = va;
            locals[nlocals].size = bb_read_le(sym + 16, 8);
            locals[nlocals].sec = sec;
            locals[nlocals].type = type;
            nlocals++;
        }
    }
    for (int i = 0; i < ldsyms_len; i++) {
        if (ldsyms[i].defined && ldsyms[i].sec >= 0) {
            written[ldsyms[i].sec] = true;
        }
    }
    /* the index of each section in the table of sections: 1 for the first
     * one written, after the null entry */
    int shndx_of[5];
    int nsections = 1;
    for (int i = 0; i < 5; i++) {
        shndx_of[i] = written[i] ? nsections++ : 0;
    }
    int symtab_ndx = nsections, strtab_ndx = nsections + 1, shstrtab_ndx = nsections + 2;
    nsections += 3;

    /* the symbols: each object's locals in the order of the files, then the
     * globals.  $x and $d, which tell a disassembler code from data, stay in
     * the table and out of the map */
    struct ByteBuf symtab, strtab;
    bb_init(&symtab);
    bb_init(&strtab);
    for (int i = 0; i < 24; i++) {
        bb_put8(&symtab, 0);
    }
    bb_put8(&strtab, 0);
    for (int i = 0; i < nlocals; i++) {
        struct LdLocal *l = &locals[i];
        ld_emit_sym(&symtab, &strtab, l->name, l->va, l->size, STB_LOCAL, l->type,
                    (uint16_t)(l->sec < 0 ? SHN_ABS : shndx_of[l->sec]));
        if (l->name[0] != '$') {
            ld_map_add(l->name, l->va, l->size, l->sec, false);
        }
    }
    uint64_t first_nonlocal = symtab.len / 24;
    for (int i = 0; i < ldsyms_len; i++) {
        struct LdSym *s = &ldsyms[i];
        if (!s->defined) {
            continue;
        }
        ld_emit_sym(&symtab, &strtab, s->name, s->value, s->size, STB_GLOBAL, s->type,
                    (uint16_t)(s->absolute || s->sec < 0 ? SHN_ABS : shndx_of[s->sec]));
        ld_map_add(s->name, s->value, s->size, s->absolute ? -1 : s->sec, true);
    }

    /* the segments, as GNU ld makes them of the script's sections: a section
     * joins the segment of the one before it when it begins no later than
     * the end of that one's page and is written like it.  In the file, a
     * segment goes where its address lies from the kernel's first byte, when
     * that is past what the file holds already, and on the page after it
     * otherwise */
    struct LdLoad {
        uint64_t va, off, filesz, memsz, flags, align, end;
        bool writable;
    };
    struct LdLoad loads[5];
    int nloads = 0;
    uint64_t sec_off[5];
    uint64_t cur = 64;
    for (int i = 0; i < 5; i++) {
        if (!written[i]) {
            continue;
        }
        struct LdOutSec *s = &ldouts[i];
        bool writable = (s->flags & SHF_WRITE) != 0;
        struct LdLoad *l = nloads ? &loads[nloads - 1] : NULL;
        if (l && l->writable == writable && s->va <= align_up64(l->end, 4096)) {
            sec_off[i] = l->off + (s->va - l->va);
        } else {
            l = &loads[nloads++];
            l->va = s->va;
            l->off = align_up64(cur, 4096) > s->va - base ? align_up64(cur, 4096) : s->va - base;
            l->filesz = 0;
            l->flags = PF_R | (writable ? PF_W : 0);
            l->writable = writable;
            l->align = s->align;
            sec_off[i] = l->off;
        }
        l->end = s->va + s->size;
        l->memsz = l->end - l->va;
        if (s->type != SHT_NOBITS) {
            l->filesz = l->end - l->va;
            l->flags |= (s->flags & SHF_EXECINSTR) ? PF_X : 0;
            cur = l->off + l->filesz;
        }
        if (s->align > l->align) {
            l->align = s->align;
        }
    }
    /* where the bytes in the file end */
    uint64_t data_end = cur;

    struct ByteBuf out;
    bb_init(&out);
    uint8_t ehdr[64];
    memset(ehdr, 0, sizeof(ehdr));
    ehdr[0] = 0x7F;
    ehdr[1] = 'E';
    ehdr[2] = 'L';
    ehdr[3] = 'F';
    ehdr[4] = ELFCLASS64;
    ehdr[5] = ELFDATA2LSB;
    ehdr[6] = EV_CURRENT;
    bb_write_le(ehdr + 16, 2, ET_EXEC);
    bb_write_le(ehdr + 18, 2, EM_AARCH64);
    bb_write_le(ehdr + 20, 4, EV_CURRENT);
    bb_write_le(ehdr + 24, 8, entry);
    bb_write_le(ehdr + 32, 8, 64);
    bb_write_le(ehdr + 52, 2, 64);
    bb_write_le(ehdr + 54, 2, 56);
    bb_write_le(ehdr + 56, 2, (uint64_t)(nloads + 1));
    bb_write_le(ehdr + 58, 2, 64);
    bb_write_le(ehdr + 60, 2, (uint64_t)nsections);
    bb_write_le(ehdr + 62, 2, (uint64_t)shstrtab_ndx);
    bb_put(&out, ehdr, 64);

    uint8_t ph[56];
    for (int i = 0; i < nloads; i++) {
        /* a segment loads at its physical address, which is its address
         * less the kernel's offset from the physical one */
        memset(ph, 0, sizeof(ph));
        bb_write_le(ph + 0, 4, PT_LOAD);
        bb_write_le(ph + 4, 4, loads[i].flags);
        bb_write_le(ph + 8, 8, loads[i].off);
        bb_write_le(ph + 16, 8, loads[i].va);
        bb_write_le(ph + 24, 8, loads[i].va - KERNEL_VA_OFFSET);
        bb_write_le(ph + 32, 8, loads[i].filesz);
        bb_write_le(ph + 40, 8, loads[i].memsz);
        bb_write_le(ph + 48, 8, loads[i].align);
        bb_put(&out, ph, 56);
    }
    /* no executable stack */
    memset(ph, 0, sizeof(ph));
    bb_write_le(ph + 0, 4, PT_GNU_STACK);
    bb_write_le(ph + 4, 4, PF_R | PF_W);
    bb_write_le(ph + 48, 8, 16);
    bb_put(&out, ph, 56);

    for (int i = 0; i < 5; i++) {
        if (written[i] && ldouts[i].type != SHT_NOBITS) {
            ld_pad(&out, sec_off[i]);
            ld_put(&out, ldouts[i].buf.data, ldouts[i].buf.len);
        }
    }

    uint64_t symtab_off = out.len;
    ld_put(&out, symtab.data, symtab.len);
    uint64_t strtab_off = out.len;
    ld_put(&out, strtab.data, strtab.len);

    /* the names of the sections, in the order of their headers */
    struct ByteBuf shstr;
    bb_init(&shstr);
    bb_put8(&shstr, 0);
    uint64_t shname[9];
    shname[0] = 0;
    for (int i = 1; i < nsections; i++) {
        shname[i] = shstr.len;
        char *nm = i == symtab_ndx ? (char *)".symtab" : i == strtab_ndx ? (char *)".strtab"
                                                                  : (char *)".shstrtab";
        for (int k = 0; k < 5; k++) {
            if (shndx_of[k] == i) {
                nm = ldouts[k].name;
            }
        }
        bb_put(&shstr, (uint8_t *)nm, strlen(nm) + 1);
    }
    uint64_t shstr_off = out.len;
    ld_put(&out, shstr.data, shstr.len);
    ld_pad(&out, align_up64(out.len, 8));
    uint64_t shoff = out.len;

    /* the null entry, the sections written, .symtab, .strtab and .shstrtab */
    uint8_t *shdrs = (uint8_t *)xcalloc((size_t)nsections, 64);
    for (int k = 0; k < 5; k++) {
        struct LdOutSec *s = &ldouts[k];
        uint8_t *sh = shdrs + (uint64_t)shndx_of[k] * 64;
        if (!written[k]) {
            continue;
        }
        bb_write_le(sh + 0, 4, (uint64_t)shname[shndx_of[k]]);
        bb_write_le(sh + 4, 4, s->type);
        bb_write_le(sh + 8, 8, s->flags);
        bb_write_le(sh + 16, 8, s->va);
        /* a section with no bytes in the file is placed where the bytes end */
        bb_write_le(sh + 24, 8, s->type == SHT_NOBITS ? data_end : sec_off[k]);
        bb_write_le(sh + 32, 8, s->size);
        bb_write_le(sh + 48, 8, s->align);
    }
    uint8_t *sh = shdrs + (uint64_t)symtab_ndx * 64;
    bb_write_le(sh + 0, 4, (uint64_t)shname[symtab_ndx]);
    bb_write_le(sh + 4, 4, SHT_SYMTAB);
    bb_write_le(sh + 24, 8, symtab_off);
    bb_write_le(sh + 32, 8, symtab.len);
    bb_write_le(sh + 40, 4, (uint64_t)strtab_ndx);
    bb_write_le(sh + 44, 4, first_nonlocal);
    bb_write_le(sh + 48, 8, 8);
    bb_write_le(sh + 56, 8, 24);
    sh = shdrs + (uint64_t)strtab_ndx * 64;
    bb_write_le(sh + 0, 4, (uint64_t)shname[strtab_ndx]);
    bb_write_le(sh + 4, 4, SHT_STRTAB);
    bb_write_le(sh + 24, 8, strtab_off);
    bb_write_le(sh + 32, 8, strtab.len);
    bb_write_le(sh + 48, 8, 1);
    sh = shdrs + (uint64_t)shstrtab_ndx * 64;
    bb_write_le(sh + 0, 4, (uint64_t)shname[shstrtab_ndx]);
    bb_write_le(sh + 4, 4, SHT_STRTAB);
    bb_write_le(sh + 24, 8, shstr_off);
    bb_write_le(sh + 32, 8, shstr.len);
    bb_write_le(sh + 48, 8, 1);
    bb_put(&out, shdrs, (size_t)nsections * 64);
    bb_write_le(out.data + 40, 8, shoff);
    ld_write_file(elf_path, out.data, out.len, 0755);

    /* the image: from the first byte of the kernel to the end of the last
     * section that has bytes, the gaps zero */
    struct ByteBuf img;
    bb_init(&img);
    ld_put(&img, text->buf.data, text->buf.len);
    if (written[LD_RODATA]) {
        ld_pad(&img, ro->va - base);
        ld_put(&img, ro->buf.data, ro->buf.len);
    }
    if (data->size) {
        ld_pad(&img, data->va - base);
        ld_put(&img, data->buf.data, data->buf.len);
    }
    ld_write_file(ld_kernel_sibling(elf_path, (char *)".img"), img.data, img.len, 0755);

    /* the map, by address */
    for (int i = 1; i < nldmap; i++) {
        struct LdMapSym key = ld_map[i];
        int j = i - 1;
        while (j >= 0 && ld_map_before(&key, &ld_map[j])) {
            ld_map[j + 1] = ld_map[j];
            j--;
        }
        ld_map[j + 1] = key;
    }
    struct ByteBuf map;
    bb_init(&map);
    for (int i = 0; i < nldmap; i++) {
        struct LdMapSym *m = &ld_map[i];
        char *where = m->sec < 0 ? (char *)"abs" : ldouts[m->sec].name;
        char *size = i2s((long)m->size);
        bb_put(&map, (uint8_t *)x2s(m->va), 16);
        bb_put(&map, (uint8_t *)" ", 1);
        for (int k = (int)strlen(size); k < 10; k++) {
            bb_put8(&map, ' ');
        }
        bb_put(&map, (uint8_t *)size, strlen(size));
        bb_put(&map, (uint8_t *)(m->global ? " g " : " l "), 3);
        bb_put(&map, (uint8_t *)where, strlen(where));
        for (int k = (int)strlen(where); k < 15; k++) {
            bb_put8(&map, ' ');
        }
        bb_put(&map, (uint8_t *)m->name, strlen(m->name));
        bb_put8(&map, '\n');
    }
    ld_write_file(ld_kernel_sibling(elf_path, (char *)".map"), map.data, map.len, 0644);
}

static void link_kernel(char **inputs, int ninputs, char *out_path) {
    nldins = 0;
    ldins = NULL;
    ldsyms_len = 0;
    for (int i = 0; i < ninputs; i++) {
        ld_load(inputs[i]);
    }
    for (int i = 0; i < nldins; i++) {
        ld_parse(&ldins[i]);
    }
    ld_collect_symbols();
    /* what the layout defines is defined; the values come with it */
    for (int i = 0; i < (int)(sizeof(ld_kernel_syms) / sizeof(ld_kernel_syms[0])); i++) {
        int gi = ld_find_sym((char *)ld_kernel_syms[i]);
        if (gi < 0) {
            gi = ld_add_sym((char *)ld_kernel_syms[i]);
        }
        struct LdSym *s = &ldsyms[gi];
        s->defined = true;
        s->by_link = true;
    }
    for (int i = 0; i < ldsyms_len; i++) {
        if (!ldsyms[i].defined && !ldsyms[i].is_common) {
            error_nof(strcat2("undefined reference to '", strcat2(ldsyms[i].name, "'")));
        }
    }
    ld_kernel_layout();
    ld_assign_global_values();
    ld_kernel_finish();
    ld_apply_relas();
    ld_kernel_write(out_path);
}

/* ================= assembler =================
 *
 * The AArch64 assembly Malix is written in: the boot, vector and context
 * switch files of the kernel, the initrd, the runtime stubs of the
 * userland, and the statements of __asm__ in C, which go through the same
 * instruction encoder.  A .S file meets the preprocessor first, so that
 * #include and #if work as in C; the first token of every line keeps its
 * at_bol through that, and that is what the assembler splits by.
 *
 * Where GNU as has a choice, the choice is GNU as's, and the object is laid
 * out as GNU as lays it: a branch to a global symbol gets a relocation even
 * when the symbol is defined in the same file, a branch to a local label
 * gets none; a relocation against a local symbol names its section and
 * carries the offset; a literal pool is dumped by .ltorg and, at the end of
 * the file, behind what its section holds, the pool begun last first, 8-byte
 * aligned; $x and $d mark where code and data begin.  scripts/test_as.py
 * assembles the same files both ways and compares the bytes.
 *
 * Outside the repertoire below, every construct is an error, never a
 * guess. */

#define SHT_NOTE                    7

/* what a section holds here, which decides where the mapping symbols go.
 * A data section that begins with data gets no $d for it until code or an
 * alignment follows; an executable section gets one at once */
#define MAP_NONE    0   /* nothing yet, or data that no symbol marks */
#define MAP_CODE    1   /* code, marked $x */
#define MAP_DATA    2   /* data, marked $d */
#define MAP_ALIGNED 3   /* an alignment in a data section that has marked nothing */

struct AsmSec {
    char *name;
    int type;          /* SHT_PROGBITS, SHT_NOBITS or SHT_NOTE */
    uint64_t flags;
    int align;
    struct ByteBuf data;
    int mapping;       /* MAP_* */
    int64_t data_from; /* where data that no symbol marks began; -1 none */
    int sym;           /* the section's own symbol */
    bool pad_lazy;     /* padding that began between words came last: its
                        * mapping symbols wait in alazy */
    bool just_aligned; /* an alignment with padding came last: an instruction
                        * is placed where it stands, as GNU as places it */
    int pool_order;    /* when the section's literal pool began, counted from
                        * 0 over the file; -1 for a section with none */
};

/* the mapping symbols GNU as writes after every other: those of padding
 * that began between words in an executable section, and of the zero bytes
 * it puts before an instruction that follows data */
struct AsmLazy {
    int sec;
    int64_t off;
    char *name;
};

struct AsmSym {
    char *name;
    int sec;           /* section index; -1 undefined, -2 absolute */
    int64_t value;     /* offset in the section, or the absolute value */
    bool global;
    bool is_section;   /* the section's own symbol, which has no name */
    uint8_t type;      /* STT_*, of .type; NOTYPE when there was none */
    bool has_size;     /* .size said one */
    int64_t size;      /* its constant part */
    int size_a, size_b; /* the symbols it adds and subtracts; -1 for none */
};

/* a word that names something whose place is not known when it is emitted:
 * a symbol, a numeric label, an entry of a literal pool.  At the end of the
 * file each one is either written into its word or becomes a relocation. */
struct AsmRef {
    int sec;
    int64_t off;
    int rtype;         /* R_AARCH64_* of the relocation it would be */
    int sym;           /* symbol; -1 when `ssec` names the section symbol */
    int ssec;
    int64_t addend;
    int num, dir;      /* numeric label N, searched backwards ('b') or
                          forwards ('f'); 0 and 0 when none */
    int lit;           /* literal pool entry the word points at; -1 none */
    int sym2;          /* "sym - sym2" in data; -1 when the word is not that */
    bool nullsym;      /* the relocation names no symbol at all, as GNU as
                        * writes "constant - ." in data */
};

struct AsmLit {        /* an entry of a literal pool */
    int sec;
    bool is_const;
    int64_t val;       /* the constant, or the addend of the symbol */
    int sym;
    int64_t off;       /* place in the section; -1 until the pool is dumped */
};

struct AsmNum {        /* a numeric label, "1:" */
    int num;
    int sec;
    int64_t off;
};

static struct AsmSec *asecs;
static int nasecs, asecs_cap;
static struct AsmSym *asyms;
static int nasyms, asyms_cap;
static struct AsmRef *arefs;
static int narefs, arefs_cap;
static struct AsmLit *alits;
static int nalits, alits_cap;
static int npool_order;     /* literal pools begun so far, over the file */
static struct AsmNum *anums;
static int nanums, anums_cap;
static struct AsmLazy *alazy;
static int nlazy, alazy_cap;
static int acur;            /* the current section */
static bool asm_inline;     /* the encoder writes into a C function's code */
static Token *asm_eof;      /* the end of the token stream being assembled */

static void asm_code(void);
static void asm_lines(Token *tok);
static void asm_define_mapping(char *name, int sec, int64_t value);
static void asm_lazy_add(char *name, int64_t off);
static void add_cmdline_macro(char *def);

/* room for one more element */
static void *asm_grow(void *buf, int *cap, int len, size_t size) {
    if (len < *cap) {
        return buf;
    }
    *cap = *cap ? *cap * 2 : 64;
    return xrealloc(buf, size * (size_t)*cap);
}

static void asm_error(Token *t, char *msg) {
    error(t->file, t->line, msg);
}

static int64_t asm_pos(void) {
    return (int64_t)asecs[acur].data.len;
}

static void asm_set_align(int align) {
    if (align > asecs[acur].align) {
        asecs[acur].align = align;
    }
}

static void asm_out(uint32_t w) {
    if (asm_inline) {
        emit(w);
        return;
    }
    struct AsmSec *s = &asecs[acur];
    if (s->type != SHT_NOBITS) {
        bb_put32(&s->data, w);
    } else {
        bb_reserve(&s->data, 0);
        s->data.len += 4;
    }
}

static void asm_out_bytes(uint8_t *p, int n) {
    struct AsmSec *s = &asecs[acur];
    if (s->type != SHT_NOBITS) {
        bb_put(&s->data, p, (size_t)n);
    } else {
        bb_reserve(&s->data, 0);
        s->data.len += (size_t)n;
    }
}

/* n bytes of a value */
static void asm_out_fill(int64_t n, uint32_t v, int size) {
    if (n < 0) {
        error_nof("negative size in the assembly");
    }
    struct AsmSec *s = &asecs[acur];
    if (s->type != SHT_NOBITS && v == 0 && s->data.data) {
        bb_reserve(&s->data, (size_t)n);
        memset(s->data.data + s->data.len, 0, (size_t)n);
        s->data.len += (size_t)n;
        return;
    }
    uint8_t bytes[4];
    bb_write_le(bytes, size, v);
    for (int64_t i = 0; i < n; i++) {
        asm_out_bytes(bytes, size);
    }
}

static void asm_pad(int64_t align, uint32_t fill) {
    if (asm_inline) {
        error_nof("inline assembly cannot align");
    }
    if (align > 0x40000000) {
        error_nof("alignment too large in the assembly");
    }
    asm_set_align((int)align);
    struct AsmSec *s = &asecs[acur];
    int64_t n = (int64_t)align_up64((uint64_t)asm_pos(), (uint64_t)align) - asm_pos();
    if ((s->flags & SHF_EXECINSTR) == 0) {
        /* the padding is data, and it is where data that nothing has marked
         * gets its $d */
        if (s->mapping == MAP_CODE && n > 0) {
            s->mapping = MAP_DATA;
            asm_define_mapping("$d", acur, asm_pos());
        } else if (s->mapping == MAP_NONE && s->data_from >= 0) {
            s->mapping = MAP_DATA;
            s->data_from = -1;
            asm_define_mapping("$d", acur, asm_pos());
        } else if (s->mapping == MAP_NONE && n == 0) {
            s->mapping = MAP_ALIGNED;
        }
        asm_out_fill(n, fill == 0x100 ? 0 : fill, 1);
        return;
    }
    /* an alignment to 2 bytes or more counts as code, and the instruction
     * after it is placed where it stands */
    bool code_align = fill == 0x100 && align >= 2;
    if (code_align || n > 0) {
        s->just_aligned = true;
    }
    if (n <= 0) {
        if (code_align) {
            if (s->pad_lazy) {
                asm_lazy_add((char *)"$x", asm_pos());
            } else if (s->mapping != MAP_CODE) {
                asm_define_mapping("$x", acur, asm_pos());
            }
            s->mapping = MAP_CODE;
        }
        return;
    }
    if (fill == 0x100 && (asm_pos() % 4 != 0 || s->pad_lazy)) {
        /* padding that begins between words: the zero bytes before the
         * first whole NOP hold no instruction, and what comes next is
         * marked anew; the symbols of both wait in alazy */
        int64_t z = asm_pos() % 4 == 0 ? 0 : 4 - asm_pos() % 4;
        if (z > n) {
            z = n;
        }
        s->pad_lazy = true;
        s->mapping = MAP_NONE;
        s->data_from = -1;
        if (z > 0) {
            asm_lazy_add((char *)"$d", asm_pos());
            asm_out_fill(z, 0, 1);
            n -= z;
        }
        if (n > 0) {
            asm_lazy_add((char *)"$x", asm_pos());
            asm_out_fill(n / 4, 0xD503201Fu, 4);
            s->mapping = MAP_CODE;
        }
        return;
    }
    if (s->mapping != MAP_CODE) {
        /* the padding is code, whatever fills it */
        s->mapping = MAP_CODE;
        asm_define_mapping("$x", acur, asm_pos());
    }
    s->pad_lazy = false;
    if (fill == 0x100) {
        asm_out_fill(n / 4, 0xD503201Fu, 4);
    } else {
        asm_out_fill(n, fill, 1);
    }
}

/* ---- symbols ---- */

/* the symbol's index; named here for the first time, it is created, in the
 * order GNU as creates them */
static void asm_lazy_add(char *name, int64_t off) {
    alazy = (struct AsmLazy *)asm_grow(alazy, &alazy_cap, nlazy, sizeof(struct AsmLazy));
    alazy[nlazy].sec = acur;
    alazy[nlazy].off = off;
    alazy[nlazy].name = name;
    nlazy++;
}

/* the waiting symbols, each defined now in the order it was put there */
static void asm_lazy_flush(void) {
    for (int i = 0; i < nlazy; i++) {
        asm_define_mapping(alazy[i].name, alazy[i].sec, alazy[i].off);
    }
}

static int asm_sym(char *name) {
    for (int i = 0; i < nasyms; i++) {
        if (!asyms[i].is_section && strcmp(asyms[i].name, name) == 0) {
            return i;
        }
    }
    asyms = (struct AsmSym *)asm_grow(asyms, &asyms_cap, nasyms, sizeof(struct AsmSym));
    struct AsmSym *s = &asyms[nasyms];
    memset(s, 0, sizeof(*s));
    s->name = name;
    s->sec = -1;
    return nasyms++;
}

static void asm_define(char *name, int sec, int64_t value) {
    int i = asm_sym(name);
    if (asyms[i].sec != -1) {
        error_nof(strcat2("symbol '", strcat2(name, "' is already defined")));
    }
    asyms[i].sec = sec;
    asyms[i].value = value;
}

/* $x and $d come again at every change between code and data: each is a
 * symbol of its own */
static void asm_define_mapping(char *name, int sec, int64_t value) {
    asyms = (struct AsmSym *)asm_grow(asyms, &asyms_cap, nasyms, sizeof(struct AsmSym));
    struct AsmSym *s = &asyms[nasyms];
    memset(s, 0, sizeof(*s));
    s->name = name;
    s->sec = sec;
    s->value = value;
    nasyms++;
}

/* ---- sections ---- */

static int asm_find_section(char *name) {
    for (int i = 0; i < nasecs; i++) {
        if (strcmp(asecs[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

/* a section named like a well-known one has the well-known one's
 * attributes when the directive names none */
static void asm_default_attrs(char *name, uint64_t *flags, int *type) {
    *flags = 0;
    *type = SHT_PROGBITS;
    if (str_starts(name, ".text")) {
        *flags = SHF_ALLOC | SHF_EXECINSTR;
    } else if (str_starts(name, ".data")) {
        *flags = SHF_ALLOC | SHF_WRITE;
    } else if (str_starts(name, ".bss")) {
        *flags = SHF_ALLOC | SHF_WRITE;
        *type = SHT_NOBITS;
    } else if (str_starts(name, ".rodata")) {
        *flags = SHF_ALLOC;
    } else if (str_starts(name, ".note")) {
        *flags = SHF_ALLOC;
        *type = SHT_NOTE;
    }
}

static int asm_new_section(char *name, uint64_t flags, int type) {
    int i = asm_find_section(name);
    if (i >= 0) {
        return i;
    }
    asecs = (struct AsmSec *)asm_grow(asecs, &asecs_cap, nasecs, sizeof(struct AsmSec));
    struct AsmSec *s = &asecs[nasecs];
    memset(s, 0, sizeof(*s));
    s->name = name;
    s->flags = flags;
    s->type = type;
    s->align = 1;
    s->data_from = -1;
    s->pool_order = -1;
    /* the section symbol comes into being with the section */
    asyms = (struct AsmSym *)asm_grow(asyms, &asyms_cap, nasyms, sizeof(struct AsmSym));
    struct AsmSym *sym = &asyms[nasyms];
    memset(sym, 0, sizeof(*sym));
    sym->name = name;
    sym->sec = nasecs;
    sym->is_section = true;
    s->sym = nasyms;
    nasyms++;
    return nasecs++;
}

/* ---- code and data ---- */

/* code from here on in this section */
static void asm_code(void) {
    if (asm_inline) {
        return;
    }
    struct AsmSec *s = &asecs[acur];
    bool exec = (s->flags & SHF_EXECINSTR) != 0;
    if (exec && asm_pos() % 4 != 0) {
        /* an instruction is aligned to 4, and the zero bytes before it are
         * data, whoever wrote what came before; GNU as writes the symbols
         * of both with the other deferred ones.  Right after an alignment
         * it places the instruction where it stands */
        if (s->just_aligned) {
            if (s->mapping != MAP_CODE) {
                s->mapping = MAP_CODE;
                asm_lazy_add((char *)"$x", asm_pos());
            }
        } else {
            asm_lazy_add((char *)"$d", asm_pos());
            asm_out_fill(4 - asm_pos() % 4, 0, 1);
            s->mapping = MAP_CODE;
            asm_lazy_add((char *)"$x", asm_pos());
        }
        s->pad_lazy = false;
        asm_set_align(4);
        return;
    }
    s->pad_lazy = false;
    if (s->mapping != MAP_CODE) {
        if (s->data_from >= 0) {
            asm_define_mapping("$d", acur, s->data_from);
            s->data_from = -1;
        }
        s->mapping = MAP_CODE;
        if (s->just_aligned) {
            asm_lazy_add((char *)"$x", asm_pos());
        } else {
            asm_define_mapping("$x", acur, asm_pos());
        }
    }
    s->just_aligned = false;
    asm_set_align(4);
}

/* data from here on in this section */
static void asm_data(void) {
    if (asm_inline) {
        error_nof("inline assembly can hold instructions only");
    }
    struct AsmSec *s = &asecs[acur];
    s->just_aligned = false;
    s->pad_lazy = false;
    if (s->mapping == MAP_DATA) {
        return;
    }
    if (s->mapping == MAP_NONE && (s->flags & SHF_EXECINSTR) == 0) {
        if (s->data_from < 0) {
            s->data_from = asm_pos();
        }
        return;
    }
    s->mapping = MAP_DATA;
    s->data_from = -1;
    asm_define_mapping("$d", acur, asm_pos());
}

/* data that GNU as marks where it stands, whoever wrote what came before
 * and whichever section it is: .space is the one */
static void asm_data_here(void) {
    struct AsmSec *s = &asecs[acur];
    s->just_aligned = false;
    s->pad_lazy = false;
    if (s->mapping == MAP_DATA) {
        return;
    }
    s->mapping = MAP_DATA;
    s->data_from = -1;
    asm_define_mapping("$d", acur, asm_pos());
}

/* a data directive that emitted nothing, as ".space 0" does: code that
 * follows is marked anew, data that follows is not */
static void asm_data_none(void) {
    struct AsmSec *s = &asecs[acur];
    s->just_aligned = false;
    if (s->mapping == MAP_CODE) {
        s->mapping = MAP_NONE;
    }
    if (s->mapping == MAP_NONE) {
        s->data_from = -1;
    }
}

/* ---- reading operands ---- */

#define REG_X 1        /* x0..x30, xzr = 31 */
#define REG_W 2        /* w0..w30, wzr = 31 */
#define REG_Q 3        /* q0..q31, v0..v31 */
#define REG_SP 4       /* sp */

struct AsmReg {
    int cls;
    int num;
};

/* ":lo12:" and ":hi21:" before a symbol */
#define SPEC_NONE  0
#define SPEC_LO12  1
#define SPEC_HI21  2

/* what an operand says: a constant, a symbol with an addend, or a numeric
 * label */
struct AsmVal {
    int sym;          /* -1: a constant or a numeric label */
    int64_t val;      /* the constant, or the addend of the symbol */
    int num, dir;     /* numeric label; 0 when none */
    int spec;
};

static bool asm_is_const(struct AsmVal *v) {
    return v->sym < 0 && v->num == 0;
}

static void asm_val_const(struct AsmVal *v, int64_t c) {
    v->sym = -1;
    v->val = c;
    v->num = 0;
    v->dir = 0;
    v->spec = SPEC_NONE;
}

static void asm_expect(Token **rest, Token *t, char *s) {
    if (!equal_tok(t, s)) {
        asm_error(t, strcat2("expected '", strcat2(s, "' in the assembly")));
    }
    *rest = t->next;
}

static void asm_expect_end(Token *t, Token *end) {
    if (t != end) {
        asm_error(t, strcat2("unexpected '",
                             strcat2(xstrndup(t->loc, (size_t)t->slen), "' after the operands")));
    }
}

/* a register name */
static bool asm_reg(Token **rest, Token *t, struct AsmReg *r) {
    if (t->kind != TK_IDENT) {
        return false;
    }
    char *s = t->str;
    if (strcmp(s, "sp") == 0) {
        r->cls = REG_SP;
        r->num = 31;
        *rest = t->next;
        return true;
    }
    int cls = s[0] == 'x' ? REG_X : s[0] == 'w' ? REG_W
            : (s[0] == 'q' || s[0] == 'v') ? REG_Q : 0;
    if (!cls || !s[1]) {
        return false;
    }
    if (strcmp(s + 1, "zr") == 0 && cls != REG_Q) {
        r->cls = cls;
        r->num = 31;
        *rest = t->next;
        return true;
    }
    if (!is_digit(s[1])) {
        return false;
    }
    int n = 0;
    for (char *p = s + 1; *p; p++) {
        if (!is_digit(*p)) {
            return false;
        }
        n = n * 10 + (*p - '0');
    }
    if (n > (cls == REG_Q ? 31 : 30)) {
        return false;
    }
    r->cls = cls;
    r->num = n;
    *rest = t->next;
    return true;
}

/* a register of class `cls`: sp stands for x31 where the instruction has
 * room for it, the zero register where it has not */
static Token *asm_reg_of(Token *t, int cls, bool sp_ok, bool zr_ok, struct AsmReg *r) {
    Token *next = t;
    if (!asm_reg(&next, t, r) || r->cls != cls) {
        asm_error(t, cls == REG_Q ? "expected a q register" : cls == REG_W ? "expected a w register"
                                                                           : "expected an x register");
    }
    if (r->cls == REG_SP) {
        if (!sp_ok) {
            asm_error(t, "sp is not allowed here");
        }
        r->cls = REG_X;
    }
    if (r->num == 31 && !zr_ok) {
        asm_error(t, "the zero register is not allowed here");
    }
    return next;
}

/* condition codes */
static int asm_cond(char *s) {
    static char *const conds[] = {
        "eq", "ne", "cs", "cc", "mi", "pl", "vs", "vc",
        "hi", "ls", "ge", "lt", "gt", "le", "al", "nv", NULL
    };
    for (int i = 0; conds[i]; i++) {
        if (strcmp(s, conds[i]) == 0) {
            return i;
        }
    }
    if (strcmp(s, "hs") == 0) {
        return 2;
    }
    if (strcmp(s, "lo") == 0) {
        return 3;
    }
    return -1;
}

/* a symbol's name: it starts as a C identifier or with a dot and goes on
 * as long as tokens touch -- ".L" is one spelling, "vec_unhandled_" + "0"
 * are two tokens of one name */
/* a "." that is the current position, not the start of a name such as
 * .Lloop: no identifier follows it on the same line, right after it */
static bool asm_is_dot(Token *t) {
    return equal_tok(t, ".") &&
           (t->next->at_bol || t->next->has_space || t->next->kind != TK_IDENT);
}

static char *asm_symbol_name(Token **rest, Token *t, bool dash) {
    bool first = t->kind == TK_IDENT || (t->kind == TK_PUNCT && equal_tok(t, "."));
    if (!first || asm_is_dot(t)) {
        return NULL;
    }
    size_t cap = 64;
    size_t n = 0;
    char *buf = (char *)xmalloc(cap);
    Token *cur = t;
    for (;;) {
        bool ok = cur->kind == TK_IDENT || cur->kind == TK_NUM ||
                  (cur->kind == TK_PUNCT &&
                   (equal_tok(cur, ".") || equal_tok(cur, "$") ||
                    (dash && equal_tok(cur, "-"))));
        if (!ok || (cur != t && (cur->has_space || cur->at_bol))) {
            break;
        }
        if (n + (size_t)cur->slen + 1 > cap) {
            while (n + (size_t)cur->slen + 1 > cap) {
                cap *= 2;
            }
            buf = (char *)xrealloc(buf, cap);
        }
        memcpy(buf + n, cur->loc, (size_t)cur->slen);
        n += (size_t)cur->slen;
        cur = cur->next;
    }
    buf[n] = '\0';
    *rest = cur;
    return buf;
}

/* ---- expressions ---- */

static void asm_expr(Token **rest, Token *t, struct AsmVal *v);

/* that an expression read ".", the current position, and a shift its
 * reading adds to it: a data directive reads its expression a second time
 * with "." a thousand bytes on, to see how the position enters it */
static bool asm_dot_seen;
static int64_t asm_dot_bias;

static int64_t asm_primary(Token **rest, Token *t, struct AsmVal *v) {
    if (t->kind == TK_NUM) {
        /* "1b" and "1f" name a numeric label */
        if (!t->next->has_space && t->next->kind == TK_IDENT && t->val > 0) {
            if (strcmp(t->next->str, "b") == 0 || strcmp(t->next->str, "f") == 0) {
                v->sym = -1;
                v->val = 0;
                v->num = (int)t->val;
                v->dir = t->next->str[0];
                v->spec = SPEC_NONE;
                *rest = t->next->next;
                return 0;
            }
        }
        asm_val_const(v, t->val);
        *rest = t->next;
        return 0;
    }
    if (equal_tok(t, "(")) {
        asm_expr(rest, t->next, v);
        asm_expect(rest, *rest, ")");
        return 0;
    }
    if (equal_tok(t, ":")) {
        if (!equal_ident(t->next, "lo12") && !equal_ident(t->next, "hi21")) {
            asm_error(t, "unknown ':...:' before the symbol; ':lo12:' and ':hi21:' are known");
        }
        int spec = equal_ident(t->next, "lo12") ? SPEC_LO12 : SPEC_HI21;
        asm_expect(rest, t->next->next, ":");
        asm_primary(rest, *rest, v);
        if (v->sym < 0) {
            asm_error(t, "':lo12:' and ':hi21:' need a symbol");
        }
        v->spec = spec;
        return 0;
    }
    if (asm_is_dot(t)) {
        /* the current position */
        if (asm_inline) {
            asm_error(t, "inline assembly cannot name its own address");
        }
        asm_dot_seen = true;
        asm_val_const(v, asm_pos() + asm_dot_bias);
        *rest = t->next;
        return 0;
    }
    if (asm_inline) {
        asm_error(t, "inline assembly names a numeric label (\"1b\", \"1f\") only; "
                     "a symbol goes through an \"r\" operand");
    }
    char *name = asm_symbol_name(&t, t, false);
    if (!name) {
        asm_error(t, "expected an expression in the assembly");
    }
    v->sym = asm_sym(name);
    if (asyms[v->sym].sec == -2) {
        /* .equ and "name = value" made it a constant */
        asm_val_const(v, asyms[v->sym].value);
    } else {
        v->val = 0;
        v->num = 0;
        v->dir = 0;
        v->spec = SPEC_NONE;
    }
    *rest = t;
    return 0;
}

static int64_t asm_unary(Token **rest, Token *t, struct AsmVal *v) {
    if (equal_tok(t, "-")) {
        asm_unary(&t, t->next, v);
        if (!asm_is_const(v)) {
            asm_error(t, "a symbol needs a constant here");
        }
        v->val = (int64_t)(0UL - (uint64_t)v->val);
        *rest = t;
        return 0;
    }
    if (equal_tok(t, "~") || equal_tok(t, "!")) {
        bool log = equal_tok(t, "!");
        asm_unary(&t, t->next, v);
        if (!asm_is_const(v)) {
            asm_error(t, "a symbol needs a constant here");
        }
        v->val = log ? (v->val == 0) : (int64_t)~(uint64_t)v->val;
        *rest = t;
        return 0;
    }
    if (equal_tok(t, "+")) {
        asm_unary(rest, t->next, v);
        return 0;
    }
    return asm_primary(rest, t, v);
}

/* an immediate: "#" and an expression */
static void asm_imm(Token **rest, Token *t, struct AsmVal *v) {
    if (equal_tok(t, "#")) {
        asm_expr(rest, t->next, v);
        return;
    }
    asm_expr(rest, t, v);
}

static int64_t asm_imm_const(Token **rest, Token *t) {
    struct AsmVal v;
    asm_imm(&t, t, &v);
    if (!asm_is_const(&v)) {
        asm_error(t, "the immediate must be a constant");
    }
    *rest = t;
    return v.val;
}

/* set while data reads its expression: "a - b" of symbols not defined yet
 * is handed to asm_diff_a and asm_diff_b (-1 for none) instead of an error;
 * set while .size reads its expression, where "constant - b" may wait too */
static bool asm_diff_ok;
static bool asm_size_expr;
static int asm_diff_a, asm_diff_b;

/* binding power of a binary operator, 0 when the token is none; larger
 * binds tighter */
static int asm_prec(Token *t) {
    static char *const ops[] = {
        "||", "&&", "|", "^", "&", "==", "!=", "<=", ">=", "<", ">",
        "<<", ">>", "+", "-", "*", "/", "%", NULL
    };
    static const int prec[] = { 1, 2, 3, 4, 5, 6, 6, 7, 7, 7, 7, 8, 8, 9, 9, 10, 10, 10 };
    for (int i = 0; ops[i]; i++) {
        if (equal_tok(t, ops[i])) {
            return prec[i];
        }
    }
    return 0;
}

static void asm_apply(struct AsmVal *v, struct AsmVal *rhs, Token *op) {
    if (equal_tok(op, "+") || equal_tok(op, "-")) {
        int sign = equal_tok(op, "+") ? 1 : -1;
        if (asm_is_const(v) && asm_is_const(rhs)) {
            v->val += sign * rhs->val;
            return;
        }
        if (v->num || rhs->num) {
            asm_error(op, "a numeric label cannot be part of an expression");
        }
        if (asm_is_const(rhs)) {
            /* symbol +/- constant */
            v->val += sign * rhs->val;
            return;
        }
        if (asm_is_const(v)) {
            /* constant + symbol */
            if (sign < 0) {
                if (asm_size_expr && !rhs->num) {
                    /* ".size name, . - label": known by the end of the file */
                    asm_diff_a = -1;
                    asm_diff_b = rhs->sym;
                    asm_val_const(v, v->val - rhs->val);
                    return;
                }
                asm_error(op, "a symbol cannot be subtracted from a constant");
            }
            struct AsmVal sym = *rhs;
            sym.val += v->val;
            *v = sym;
            return;
        }
        /* symbol - symbol: a constant once both are defined */
        if (sign > 0) {
            asm_error(op, "two symbols cannot be added");
        }
        struct AsmSym *a = &asyms[v->sym];
        struct AsmSym *b = &asyms[rhs->sym];
        if (a->sec == -1 || b->sec == -1) {
            if (!asm_diff_ok) {
                asm_error(op, "symbol minus symbol needs both defined");
            }
            /* in data the value can wait for the definitions */
            asm_diff_a = v->sym;
            asm_diff_b = rhs->sym;
            asm_val_const(v, v->val - rhs->val);
            return;
        }
        if (a->sec >= 0 && b->sec >= 0 && a->sec != b->sec) {
            asm_error(op, "the two symbols lie in different sections");
        }
        asm_val_const(v, (a->value + v->val) - (b->value + rhs->val));
        return;
    }

    /* the rest needs constants on both sides */
    if (!asm_is_const(v) || !asm_is_const(rhs)) {
        asm_error(op, "this operator needs constants");
    }
    int64_t a = v->val, b = rhs->val;
    if (equal_tok(op, "*")) {
        v->val = (int64_t)((uint64_t)a * (uint64_t)b);
    } else if (equal_tok(op, "/") || equal_tok(op, "%")) {
        if (b == 0) {
            asm_error(op, "division by zero in the assembly");
        }
        v->val = equal_tok(op, "/") ? a / b : a % b;
    } else if (equal_tok(op, "<<")) {
        if (b < 0 || b > 63) {
            asm_error(op, "shift amount out of range");
        }
        v->val = (int64_t)((uint64_t)a << b);
    } else if (equal_tok(op, ">>")) {
        if (b < 0 || b > 63) {
            asm_error(op, "shift amount out of range");
        }
        v->val = a >> b;
    } else if (equal_tok(op, "&")) {
        v->val = a & b;
    } else if (equal_tok(op, "|")) {
        v->val = a | b;
    } else if (equal_tok(op, "^")) {
        v->val = a ^ b;
    } else if (equal_tok(op, "==")) {
        v->val = a == b;
    } else if (equal_tok(op, "!=")) {
        v->val = a != b;
    } else if (equal_tok(op, "<")) {
        v->val = a < b;
    } else if (equal_tok(op, ">")) {
        v->val = a > b;
    } else if (equal_tok(op, "<=")) {
        v->val = a <= b;
    } else if (equal_tok(op, ">=")) {
        v->val = a >= b;
    } else if (equal_tok(op, "&&")) {
        v->val = a && b;
    } else if (equal_tok(op, "||")) {
        v->val = a || b;
    }
}

static void asm_binop(Token **rest, Token *t, struct AsmVal *v, int min_prec) {
    asm_unary(&t, t, v);
    for (;;) {
        int prec = asm_prec(t);
        if (prec == 0 || prec < min_prec) {
            break;
        }
        Token *op = t;
        struct AsmVal rhs;
        asm_binop(&t, t->next, &rhs, prec + 1);
        asm_apply(v, &rhs, op);
    }
    *rest = t;
}

static void asm_expr(Token **rest, Token *t, struct AsmVal *v) {
    asm_binop(rest, t, v, 1);
}

/* an expression that must be a constant */
static int64_t asm_const_expr(Token **rest, Token *t) {
    struct AsmVal v;
    asm_expr(&t, t, &v);
    if (!asm_is_const(&v)) {
        asm_error(t, "the expression must be a constant");
    }
    *rest = t;
    return v.val;
}

/* a value of `size` bytes with a constant in it */
static void asm_out_value(int64_t val, int size) {
    uint8_t bytes[8];
    bb_write_le(bytes, size, (uint64_t)val);
    asm_out_bytes(bytes, size);
}
/* system registers by name: op0, op1, CRn, CRm, op2; the names match
 * without regard to case, and S<op0>_<op1>_C<CRn>_C<CRm>_<op2> is read
 * as well.  scripts/test_as.py holds every entry to GNU as. */
static const struct AsmSysReg {
    char *name;
    int op0, op1, crn, crm, op2;
} sysregs[] = {
    {"actlr_el1", 3, 0,  1,  0, 1},
    {"amair_el1", 3, 0, 10,  3, 0},
    {"ccsidr_el1", 3, 1,  0,  0, 0},
    {"clidr_el1", 3, 1,  0,  0, 1},
    {"cntfrq_el0", 3, 3, 14,  0, 0},
    {"cnthctl_el2", 3, 4, 14,  1, 0},
    {"cntkctl_el1", 3, 0, 14,  1, 0},
    {"cntp_ctl_el0", 3, 3, 14,  2, 1},
    {"cntp_cval_el0", 3, 3, 14,  2, 2},
    {"cntp_tval_el0", 3, 3, 14,  2, 0},
    {"cntpct_el0", 3, 3, 14,  0, 1},
    {"cntv_ctl_el0", 3, 3, 14,  3, 1},
    {"cntv_cval_el0", 3, 3, 14,  3, 2},
    {"cntv_tval_el0", 3, 3, 14,  3, 0},
    {"cntvct_el0", 3, 3, 14,  0, 2},
    {"cntvoff_el2", 3, 4, 14,  0, 3},
    {"contextidr_el1", 3, 0, 13,  0, 1},
    {"cpacr_el1", 3, 0,  1,  0, 2},
    {"cptr_el2", 3, 4,  1,  1, 2},
    {"csselr_el1", 3, 2,  0,  0, 0},
    {"ctr_el0", 3, 3,  0,  0, 1},
    {"currentel", 3, 0,  4,  2, 2},
    {"daif", 3, 3,  4,  2, 1},
    {"dczid_el0", 3, 3,  0,  0, 7},
    {"elr_el1", 3, 0,  4,  0, 1},
    {"elr_el2", 3, 4,  4,  0, 1},
    {"elr_el3", 3, 6,  4,  0, 1},
    {"esr_el1", 3, 0,  5,  2, 0},
    {"esr_el2", 3, 4,  5,  2, 0},
    {"far_el1", 3, 0,  6,  0, 0},
    {"fpcr", 3, 3,  4,  4, 0},
    {"fpsr", 3, 3,  4,  4, 1},
    {"hcr_el2", 3, 4,  1,  1, 0},
    {"id_aa64mmfr0_el1", 3, 0,  0,  7, 0},
    {"id_aa64pfr0_el1", 3, 0,  0,  4, 0},
    {"mair_el1", 3, 0, 10,  2, 0},
    {"midr_el1", 3, 0,  0,  0, 0},
    {"mpidr_el1", 3, 0,  0,  0, 5},
    {"nzcv", 3, 3,  4,  2, 0},
    {"par_el1", 3, 0,  7,  4, 0},
    {"s3_0_c12_c11_5", 3, 0, 12, 11, 5},
    {"s3_0_c12_c12_0", 3, 0, 12, 12, 0},
    {"s3_0_c12_c12_5", 3, 0, 12, 12, 5},
    {"s3_0_c4_c6_0", 3, 0,  4,  6, 0},
    {"scr_el3", 3, 6,  1,  1, 0},
    {"sctlr_el1", 3, 0,  1,  0, 0},
    {"sctlr_el2", 3, 4,  1,  0, 0},
    {"sp_el0", 3, 0,  4,  1, 0},
    {"spsel", 3, 0,  4,  2, 0},
    {"spsr_el1", 3, 0,  4,  0, 0},
    {"spsr_el2", 3, 4,  4,  0, 0},
    {"spsr_el3", 3, 6,  4,  0, 0},
    {"spsr_fiq", 3, 4,  4,  3, 3},
    {"spsr_irq", 3, 4,  4,  3, 0},
    {"tcr_el1", 3, 0,  2,  0, 2},
    {"tpidr_el0", 3, 3, 13,  0, 2},
    {"tpidr_el1", 3, 0, 13,  0, 4},
    {"tpidr_el2", 3, 4, 13,  0, 2},
    {"tpidr_el3", 3, 6, 13,  0, 2},
    {"tpidrro_el0", 3, 3, 13,  0, 3},
    {"ttbr0_el1", 3, 0,  2,  0, 0},
    {"ttbr1_el1", 3, 0,  2,  0, 1},
    {"vbar_el1", 3, 0, 12,  0, 0},
    {"vmpidr_el2", 3, 4,  0,  0, 5},
    {"vpidr_el2", 3, 4,  0,  0, 0},
    {NULL, 0, 0, 0, 0, 0},
};

/* ---- words that name something ---- */

static int asm_form(int rtype) {
    switch (rtype) {
    case R_AARCH64_JUMP26:
    case R_AARCH64_CALL26:
        return ASM_26;
    case R_AARCH64_TSTBR14:
        return ASM_14;
    case R_AARCH64_ADR_PREL_LO21:
        return ASM_21;
    default:
        return ASM_19;
    }
}

/* the bits a PC-relative displacement of `delta` bytes puts into a word;
 * false when the target is out of the instruction's reach */
static bool asm_disp(int form, int64_t delta, uint32_t *out) {
    int64_t words = delta >= 0 ? delta / 4 : -((-delta + 3) / 4);
    switch (form) {
    case ASM_26:
        if (words < -(1LL << 25) || words >= (1LL << 25)) {
            return false;
        }
        *out = (uint32_t)(words & 0x3FFFFFF);
        return true;
    case ASM_19:
        if (words < -(1LL << 18) || words >= (1LL << 18)) {
            return false;
        }
        *out = (uint32_t)(words & 0x7FFFF) << 5;
        return true;
    case ASM_14:
        if (words < -(1LL << 13) || words >= (1LL << 13)) {
            return false;
        }
        *out = (uint32_t)(words & 0x3FFF) << 5;
        return true;
    default:
        if (delta < -(1LL << 20) || delta >= (1LL << 20)) {
            return false;
        }
        *out = ((uint32_t)(delta & 3) << 29) | ((uint32_t)(words & 0x7FFFF) << 5);
        return true;
    }
}

/* the numeric labels of the inline statement being assembled: those it
 * defined, and the forward references that must find one */
static struct AsmLabDef {
    int num;
    int count;
} *alabdefs, *alabfwd;
static int alabdefs_cap;
static int nalabfwd, alabfwd_cap;

static char *asm_inline_label_name(int num, int count) {
    return strcat2(strcat2(strcat2(strcat2((char *)".L.asm.", i2s((long)asm_stmt_id)),
                                   (char *)"."), i2s((long)num)),
                        strcat2((char *)".", i2s((long)count)));
}

/* "1:" inside a C function: every definition is a label of its own */
static char *asm_inline_define(int num) {
    int count = 0;
    for (int i = 0; i < nalabdefs; i++) {
        if (alabdefs[i].num == num) {
            count = alabdefs[i].count + 1;
        }
    }
    alabdefs = (struct AsmLabDef *)asm_grow(alabdefs, &alabdefs_cap, nalabdefs,
                                             sizeof(struct AsmLabDef));
    alabdefs[nalabdefs].num = num;
    alabdefs[nalabdefs].count = count;
    nalabdefs++;
    return asm_inline_label_name(num, count);
}

/* "1b" is the last definition so far, "1f" the next one */
static char *asm_inline_label(int num, int dir, Token *tok) {
    int count = -1;
    for (int i = 0; i < nalabdefs; i++) {
        if (alabdefs[i].num == num) {
            count = alabdefs[i].count;
        }
    }
    if (dir == 'b') {
        if (count < 0) {
            asm_error(tok, strcat2("numeric label ", strcat2(i2s((long)num), " is not defined above")));
        }
    } else {
        count = count + 1;
        alabfwd = (struct AsmLabDef *)asm_grow(alabfwd, &alabfwd_cap, nalabfwd,
                                               sizeof(struct AsmLabDef));
        alabfwd[nalabfwd].num = num;
        alabfwd[nalabfwd].count = count;
        nalabfwd++;
    }
    return asm_inline_label_name(num, count);
}

/* the instruction word at this place points PC-relative at `v`: a constant
 * is written at once, anything else is a word to complete later */
static void asm_pcrel(uint32_t word, int rtype, struct AsmVal *v, Token *tok) {
    if (asm_inline) {
        int idx = emit(word);
        if (v->num == 0) {
            asm_error(tok, "inline assembly can only name a numeric label (\"1b\", \"1f\"); "
                           "a symbol goes through an \"r\" operand");
        }
        char *label = asm_inline_label(v->num, v->dir, tok);
        jfix_buf = (struct JumpFix *)asm_grow(jfix_buf, &jfix_cap, jfix_len, sizeof(struct JumpFix));
        jfix_buf[jfix_len].insn_idx = idx;
        jfix_buf[jfix_len].label = label;
        jfix_buf[jfix_len].conditional = false;
        jfix_buf[jfix_len].cond_code = 0;
        jfix_buf[jfix_len].invert = false;
        jfix_buf[jfix_len].form = asm_form(rtype);
        jfix_len++;
        return;
    }
    asm_code();
    int64_t pos = asm_pos();
    if (asm_is_const(v)) {
        uint32_t bits;
        if (!asm_disp(asm_form(rtype), v->val - pos, &bits)) {
            asm_error(tok, "the target is too far away for this instruction");
        }
        asm_out(word | bits);
        return;
    }
    arefs = (struct AsmRef *)asm_grow(arefs, &arefs_cap, narefs, sizeof(struct AsmRef));
    struct AsmRef *r = &arefs[narefs];
    memset(r, 0, sizeof(*r));
    r->sec = acur;
    r->off = pos;
    r->rtype = rtype;
    r->sym = v->sym;
    r->ssec = -1;
    r->addend = v->val;
    r->num = v->num;
    r->dir = v->dir;
    r->lit = -1;
    r->sym2 = -1;
    narefs++;
    asm_out(word);
}

/* a word whose field is completed by a relocation against a symbol: the
 * page of it, its low 12 bits, its address */
static void asm_reloc_word(uint32_t word, int rtype, struct AsmVal *v, Token *tok) {
    if (asm_inline || asm_is_const(v) || v->num) {
        asm_error(tok, "this operand needs a symbol, and the file kind of assembly");
    }
    asm_code();
    arefs = (struct AsmRef *)asm_grow(arefs, &arefs_cap, narefs, sizeof(struct AsmRef));
    struct AsmRef *r = &arefs[narefs];
    memset(r, 0, sizeof(*r));
    r->sec = acur;
    r->off = asm_pos();
    r->rtype = rtype;
    r->sym = v->sym;
    r->ssec = -1;
    r->addend = v->val;
    r->lit = -1;
    r->sym2 = -1;
    narefs++;
    asm_out(word);
}

static void asm_add_ref(int rtype, struct AsmVal *v) {
    arefs = (struct AsmRef *)asm_grow(arefs, &arefs_cap, narefs, sizeof(struct AsmRef));
    struct AsmRef *r = &arefs[narefs];
    memset(r, 0, sizeof(*r));
    r->sec = acur;
    r->off = asm_pos();
    r->rtype = rtype;
    r->sym = v->sym;
    r->ssec = -1;
    r->addend = v->val;
    r->num = v->num;
    r->dir = v->dir;
    r->lit = -1;
    r->sym2 = -1;
    narefs++;
}

/* ---- literal pools ---- */

/* the entry of the current section's literal pool that holds `v`; a second
 * load of the same value shares the entry */
static int asm_pool_add(struct AsmVal *v, Token *tok) {
    if (asm_inline) {
        asm_error(tok, "inline assembly cannot load a literal; the value goes through an \"r\" operand");
    }
    if (v->num) {
        asm_error(tok, "a numeric label cannot be loaded as a literal");
    }
    bool is_const = asm_is_const(v);
    for (int i = 0; i < nalits; i++) {
        struct AsmLit *l = &alits[i];
        if (l->sec == acur && l->off < 0 && l->is_const == is_const &&
            l->sym == v->sym && l->val == v->val) {
            return i;
        }
    }
    alits = (struct AsmLit *)asm_grow(alits, &alits_cap, nalits, sizeof(struct AsmLit));
    struct AsmLit *l = &alits[nalits];
    l->sec = acur;
    l->is_const = is_const;
    l->val = v->val;
    l->sym = v->sym;
    l->off = -1;
    if (asecs[acur].pool_order < 0) {
        asecs[acur].pool_order = npool_order++;
    }
    return nalits++;
}

/* put the literal pool of a section behind what is in it so far */
static void asm_pool_dump(int sec) {
    int saved = acur;
    acur = sec;
    int first = -1;
    for (int i = 0; i < nalits; i++) {
        if (alits[i].sec == sec && alits[i].off < 0) {
            first = i;
            break;
        }
    }
    if (first < 0) {
        acur = saved;
        return;
    }
    struct AsmSec *s = &asecs[sec];
    /* the pool is 8-byte aligned; its padding is zero, and in code it
     * counts as code */
    int64_t pad = 8 - asm_pos() % 8;
    if (pad != 8) {
        if (s->flags & SHF_EXECINSTR) {
            asm_code();
        }
        asm_out_fill((int64_t)align_up64((uint64_t)asm_pos(), 8) - asm_pos(), 0, 1);
    }
    asm_data();
    for (int i = first; i < nalits; i++) {
        struct AsmLit *l = &alits[i];
        if (l->sec != sec || l->off >= 0) {
            continue;
        }
        l->off = asm_pos();
        if (l->is_const) {
            asm_out_value(l->val, 8);
        } else {
            struct AsmVal v;
            v.sym = l->sym;
            v.val = l->val;
            v.num = 0;
            v.dir = 0;
            v.spec = SPEC_NONE;
            asm_add_ref(R_AARCH64_ABS64, &v);
            asm_out_value(0, 8);
        }
    }
    asm_set_align(8);
    acur = saved;
}

/* ---- instructions ---- */

/* ---- data processing ---- */

/* encode a logical immediate (AND, ORR, EOR, ANDS with #imm): a run of
 * ones, rotated, repeated to fill the register */
static bool asm_logimm(uint64_t imm, bool is64, uint32_t *enc) {
    if (!is64) {
        if (imm >> 32) {
            return false;
        }
        imm |= imm << 32;
    }
    for (int esize = 2; esize <= 64; esize *= 2) {
        if (!is64 && esize > 32) {
            return false;
        }
        uint64_t mask = esize == 64 ? ~0ULL : ((1ULL << esize) - 1);
        uint64_t chunk = imm & mask;
        uint64_t rep = chunk;
        for (int b = esize; b < 64; b += esize) {
            if (!is64 && b >= 64) {
                break;
            }
            rep |= chunk << b;
        }
        if (rep != imm) {
            continue;
        }
        /* a run of ones rotated inside the element; a run as long as the
         * element itself is a pattern of a wider element, not this one */
        int maxlen = esize == 64 ? 64 : esize - 1;
        for (int len = 1; len <= maxlen; len++) {
            uint64_t ones = len == 64 ? ~0ULL : (1ULL << len) - 1;
            for (int r = 0; r < esize; r++) {
                uint64_t rot = r == 0 ? ones : ((ones >> r) | (ones << (esize - r)));
                rot &= mask;
                if (rot == chunk) {
                    int n = esize == 64 ? 1 : 0;
                    int levels = 0;
                    while ((1 << levels) < esize) {
                        levels++;
                    }
                    uint32_t imms = (uint32_t)(((0x3F << (levels + 1)) & 0x3F) | (uint32_t)(len - 1));
                    *enc = ((uint32_t)n << 22) | ((uint32_t)r << 16) | (imms << 10);
                    return true;
                }
            }
        }
    }
    return false;
}

/* ---- data processing ---- */

/* x or w register, as written */
static Token *asm_reg_xw(Token *t, struct AsmReg *r) {
    Token *next = t;
    if (!asm_reg(&next, t, r) || (r->cls != REG_X && r->cls != REG_W)) {
        asm_error(t, "expected an x or w register");
    }
    return next;
}

/* the first register of an instruction: x or w; sp where there is room */
static Token *asm_dest(Token *t, struct AsmReg *rd, bool sp_ok) {
    Token *next = t;
    if (!asm_reg(&next, t, rd) || rd->cls == REG_Q || (rd->cls == REG_SP && !sp_ok)) {
        asm_error(t, sp_ok ? "expected a register or sp" : "expected an x or w register");
    }
    return next;
}

static void asm_same_size(struct AsmReg *a, struct AsmReg *b, Token *t) {
    bool ok = (a->cls == REG_X || a->cls == REG_SP) == (b->cls == REG_X || b->cls == REG_SP);
    if (!ok) {
        asm_error(t, "the register sizes do not match");
    }
}

/* the register after the operand register of add, sub, and, orr...: it may
 * be shifted, and for a 64-bit destination of add and sub it may be a
 * 32-bit register that widens */
struct AsmSource {
    struct AsmReg rm;
    bool extended;
    int shift;        /* 0 lsl, 1 lsr, 2 asr, 3 ror */
    int amount;
    int option;       /* the extension: uxtb uxth uxtw uxtx sxtb sxth sxtw sxtx */
};

static bool asm_source(Token **rest, Token *t, bool sf, struct AsmSource *src) {
    static char *const shifts[] = { "lsl", "lsr", "asr", "ror", NULL };
    static char *const extends[] = {
        "uxtb", "uxth", "uxtw", "uxtx", "sxtb", "sxth", "sxtw", "sxtx", NULL
    };
    Token *next = t;
    if (!asm_reg(&next, t, &src->rm) || src->rm.cls == REG_SP || src->rm.cls == REG_Q) {
        return false;
    }
    src->extended = false;
    src->shift = 0;
    src->amount = 0;
    src->option = 0;
    if (!equal_tok(next, ",")) {
        *rest = next;
        return true;
    }
    Token *mod = next->next;
    for (int i = 0; shifts[i]; i++) {
        if (equal_ident(mod, shifts[i])) {
            /* a shifted register has the destination's size */
            if ((src->rm.cls == REG_X) != sf) {
                asm_error(t, "the register sizes do not match");
            }
            src->shift = i;
            src->amount = (int)asm_imm_const(&next, mod->next);
            if (src->amount >= (sf ? 64 : 32) || (i == 3 && src->amount == 0)) {
                asm_error(mod, "shift amount out of range");
            }
            *rest = next;
            return true;
        }
    }
    for (int i = 0; extends[i]; i++) {
        if (equal_ident(mod, extends[i])) {
            if (!sf) {
                asm_error(mod, "an extended register needs a 64-bit destination");
            }
            /* only uxtx and sxtx take a 64-bit register */
            bool wide = i == 3 || i == 7;
            if ((src->rm.cls == REG_X) != wide) {
                asm_error(t, "the register size does not fit this extension");
            }
            src->extended = true;
            src->option = i;
            next = mod->next;
            if (equal_tok(next, "#") || next->kind == TK_NUM) {
                src->amount = (int)asm_imm_const(&next, next);
                if (src->amount > (wide ? 8 : 4)) {
                    asm_error(mod, "extension amount out of range");
                }
            }
            *rest = next;
            return true;
        }
    }
    asm_error(mod, "expected a shift or an extension of the register");
    return false;
}

/* add, adds, sub, subs; without a destination (cmp, cmn) it is the zero
 * register */
/* arg: 1 subtract, 2 set the flags, 4 no destination (cmp, cmn) */
static void asm_add_sub(Token **rest, Token *t, Token *stop, int arg) {
    bool sub = arg & 1, flags = arg & 2, no_dest = arg & 4;
    Token *tok = t;
    struct AsmReg rd, rn;
    (void)stop;
    rd.cls = REG_X;
    rd.num = 31;
    Token *next = t;
    if (!no_dest) {
        next = asm_dest(t, &rd, true);
        asm_expect(&next, next, ",");
    }
    next = asm_dest(next, &rn, true);
    asm_expect(&next, next, ",");
    if (no_dest) {
        rd.cls = rn.cls;
    }
    asm_same_size(&rd, &rn, t);
    bool sf = rd.cls == REG_X || rd.cls == REG_SP;
    bool sp = rd.cls == REG_SP || rn.cls == REG_SP;
    int rdn = rd.cls == REG_SP ? 31 : rd.num;
    int rnn = rn.cls == REG_SP ? 31 : rn.num;
    uint32_t head = ((uint32_t)sf << 31) | ((uint32_t)sub << 30) | ((uint32_t)flags << 29);

    struct AsmSource src;
    if (asm_source(&next, next, sf, &src)) {
        /* sp is a register of the extended form, and is not compared */
        if (flags && sp) {
            asm_error(t, "sp is not compared");
        }
        if (!no_dest && rdn == 31 && !sp) {
            asm_error(t, "the destination cannot be the zero register");
        }
        if (sp && !src.extended) {
            /* "add xd, sp, xm": the extended form with uxtx, a plain x register
             * or one shifted by lsl */
            if (src.shift != 0 || src.amount > 8) {
                asm_error(t, "sp is added to a register as it is or shifted by lsl");
            }
            src.extended = true;
            src.option = 3;
        }
        uint32_t w = 0x0B000000u | head | ((uint32_t)src.rm.num << 16) |
                     ((uint32_t)rnn << 5) | (uint32_t)rdn;
        if (src.extended) {
            w |= (1u << 21) | ((uint32_t)src.option << 13) | ((uint32_t)src.amount << 10);
        } else {
            w |= ((uint32_t)src.shift << 22) | ((uint32_t)src.amount << 10);
        }
        asm_code();
        asm_out(w);
        *rest = next;
        return;
    }

    /* the immediate form */
    struct AsmVal v;
    asm_imm(&next, next, &v);
    bool sh = false;
    if (equal_tok(next, ",")) {
        Token *mod = next->next;
        if (!equal_ident(mod, "lsl") || asm_imm_const(&next, mod->next) != 12) {
            asm_error(mod, "an immediate shifts by 12 or not at all");
        }
        sh = true;
    }
    if (!asm_is_const(&v)) {
        /* add xd, xn, :lo12:symbol */
        if (sh || sub || flags || no_dest || v.spec != SPEC_LO12) {
            asm_error(tok, "a symbol is named by \"add xd, xn, :lo12:symbol\" only");
        }
        asm_reloc_word(0x11000000u | head | ((uint32_t)rnn << 5) | (uint32_t)rdn,
                       R_AARCH64_ADD_ABS_LO12_NC, &v, tok);
    } else {
        int64_t imm = v.val;
        if (imm > 4095 && imm % 4096 == 0 && imm / 4096 <= 4095) {
            /* a multiple of 4096 up to 4095 of them is #n, lsl #12 */
            sh = true;
            imm /= 4096;
        }
        if (imm < 0 || imm > 4095) {
            asm_error(t, "the immediate does not fit in 12 bits");
        }
        asm_code();
        asm_out(0x11000000u | head | ((uint32_t)sh << 22) | ((uint32_t)imm << 10) |
                ((uint32_t)rnn << 5) | (uint32_t)rdn);
    }
    *rest = next;
}

/* and, orr, eor, ands; bic, eon and bics invert the operand; without a
 * destination (tst) it is the zero register */
/* arg: the operation (and, orr, eor, ands), 4 inverted (bic, eon, bics),
 * 8 no destination (tst) */
static void asm_logical(Token **rest, Token *t, Token *stop, int arg) {
    int opc = arg & 3;
    bool invert = arg & 4, no_dest = arg & 8;
    Token *tok = t;
    struct AsmReg rd, rn;
    (void)stop;
    rd.cls = REG_X;
    rd.num = 31;
    Token *next = t;
    if (!no_dest) {
        next = asm_dest(t, &rd, false);
        asm_expect(&next, next, ",");
    }
    next = asm_dest(next, &rn, false);
    if (no_dest) {
        /* tst, bic and the other two-operand forms: the register decides */
        rd.cls = rn.cls;
    }
    asm_expect(&next, next, ",");
    asm_same_size(&rd, &rn, t);
    bool sf = rd.cls == REG_X;
    struct AsmSource src;
    if (asm_source(&next, next, sf, &src)) {
        if (src.extended) {
            asm_error(t, "a logical operation takes a shifted register");
        }
        asm_code();
        asm_out(0x0A000000u | ((uint32_t)sf << 31) | ((uint32_t)opc << 29) |
                ((uint32_t)src.shift << 22) | ((uint32_t)invert << 21) |
                ((uint32_t)src.rm.num << 16) | ((uint32_t)src.amount << 10) |
                ((uint32_t)rn.num << 5) | (uint32_t)rd.num);
        *rest = next;
        return;
    }
    struct AsmVal v;
    asm_imm(&next, next, &v);
    if (!asm_is_const(&v)) {
        asm_error(tok, "a logical immediate must be a constant");
    }
    uint64_t all = sf ? ~0ULL : 0xFFFFFFFFu;
    uint64_t imm = (uint64_t)v.val & all;
    if (invert) {
        imm = (~imm) & all;
    }
    uint32_t enc;
    if (!asm_logimm(imm, sf, &enc)) {
        asm_error(t, strcat2(i2s((long)v.val), " is not a logical immediate"));
    }
    asm_code();
    asm_out(0x12000000u | ((uint32_t)sf << 31) | ((uint32_t)opc << 29) | enc |
            ((uint32_t)rn.num << 5) | (uint32_t)rd.num);
    *rest = next;
}

/* movz, movn, movk: opc 2, 0, 3 */
static void asm_mov_wide(Token **rest, Token *t, Token *stop, int opc) {
    (void)stop;
    struct AsmReg rd;
    Token *next = asm_dest(t, &rd, false);
    bool sf = rd.cls == REG_X;
    asm_expect(&next, next, ",");
    int64_t imm = asm_imm_const(&next, next);
    if (imm < 0 || imm > 0xFFFF) {
        asm_error(t, "the immediate does not fit in 16 bits");
    }
    int64_t shift = 0;
    if (equal_tok(next, ",")) {
        Token *mod = next->next;
        if (!equal_ident(mod, "lsl")) {
            asm_error(mod, "expected 'lsl #n'");
        }
        shift = asm_imm_const(&next, mod->next);
        if (shift % 16 != 0 || shift < 0 || shift > (sf ? 48 : 16)) {
            asm_error(mod, "the shift is not 0, 16, 32 or 48");
        }
    }
    asm_code();
    asm_out(0x12800000u | ((uint32_t)sf << 31) | ((uint32_t)opc << 29) |
            ((uint32_t)(shift / 16) << 21) | ((uint32_t)imm << 5) | (uint32_t)rd.num);
    *rest = next;
}

/* mov of an immediate: GNU as takes movz when the value is one 16-bit
 * part, then movn, then an ORR immediate */
static void asm_mov_imm(bool sf, int rd, int64_t value, Token *tok) {
    uint64_t all = sf ? ~0ULL : 0xFFFFFFFFu;
    uint64_t v = (uint64_t)value & all;
    for (int form = 0; form < 2; form++) {
        uint64_t x = form ? (~v & all) : v;
        for (int part = 0; part < (sf ? 4 : 2); part++) {
            uint64_t piece = (x >> (16 * part)) & 0xFFFFu;
            if (x == (piece << (16 * part))) {
                asm_code();
                /* movz has bit 30, movn has not */
                asm_out(0x12800000u | ((uint32_t)sf << 31) | ((uint32_t)(1 - form) << 30) |
                        ((uint32_t)part << 21) | ((uint32_t)piece << 5) | (uint32_t)rd);
                return;
            }
        }
    }
    uint32_t enc;
    if (!asm_logimm(v, sf, &enc)) {
        asm_error(tok, strcat2(i2s((long)value), " does not fit in one mov"));
    }
    asm_code();
    /* orr rd, zr, #imm */
    asm_out(0x32000000u | ((uint32_t)sf << 31) | (1u << 29) | enc | (31u << 5) | (uint32_t)rd);
}

/* mov between registers, with sp, and of an immediate */
static void asm_mov(Token **rest, Token *t, Token *stop, int arg) {
    Token *tok = t;
    (void)stop;
    (void)arg;
    struct AsmReg rd, rm;
    Token *next = asm_dest(t, &rd, true);
    asm_expect(&next, next, ",");
    if (asm_reg(&next, next, &rm) && rm.cls != REG_Q) {
        if (rd.cls == REG_SP || rm.cls == REG_SP) {
            /* mov xd, sp and mov sp, xm are adds of zero */
            asm_same_size(&rd, &rm, t);
            asm_code();
            asm_out(0x91000000u | ((uint32_t)rm.num << 5) | (uint32_t)rd.num);
        } else {
            asm_same_size(&rd, &rm, t);
            asm_code();
            /* orr rd, zr, rm */
            asm_out(0x2A000000u | ((uint32_t)(rd.cls == REG_X) << 31) |
                    ((uint32_t)rm.num << 16) | (31u << 5) | (uint32_t)rd.num);
        }
        *rest = next;
        return;
    }
    int64_t v = asm_imm_const(&next, next);
    asm_mov_imm(rd.cls == REG_X || rd.cls == REG_SP, rd.num, v, tok);
    *rest = next;
}

/* a bitfield move of the operands already read: ubfm (0), sbfm (1),
 * bfm (2); the opcode field of the instruction orders them sbfm, bfm, ubfm
 */
static void asm_emit_bitfield(bool sf, int opc, struct AsmReg *rd, struct AsmReg *rn,
                              int64_t r, int64_t s) {
    if (r < 0 || s < 0 || r >= (sf ? 64 : 32) || s >= (sf ? 64 : 32)) {
        error_nof("the bitfield operands are out of range in the assembly");
    }
    asm_code();
    asm_out(0x13000000u | ((uint32_t)sf << 31) | ((uint32_t)(opc == 0 ? 2 : opc - 1) << 29) |
            ((uint32_t)sf << 22) | ((uint32_t)r << 16) | ((uint32_t)s << 10) |
            ((uint32_t)rn->num << 5) | (uint32_t)rd->num);
}

/* ubfm, sbfm, bfm: rd, rn, #immr, #imms */
static void asm_bitfield_move(Token **rest, Token *t, Token *stop, int opc) {
    (void)stop;
    struct AsmReg rd, rn;
    Token *next = asm_dest(t, &rd, false);
    asm_expect(&next, next, ",");
    next = asm_reg_xw(next, &rn);
    asm_same_size(&rd, &rn, t);
    asm_expect(&next, next, ",");
    int64_t r = asm_imm_const(&next, next);
    asm_expect(&next, next, ",");
    int64_t s = asm_imm_const(&next, next);
    asm_emit_bitfield(rd.cls == REG_X, opc, &rd, &rn, r, s);
    *rest = next;
}

/* lsl, lsr, asr, ror */
static void asm_shift(Token **rest, Token *t, Token *stop, int kind) {
    (void)stop;
    struct AsmReg rd, rn, rm;
    Token *next = asm_dest(t, &rd, false);
    bool sf = rd.cls == REG_X;
    int bits = sf ? 64 : 32;
    asm_expect(&next, next, ",");
    next = asm_reg_xw(next, &rn);
    asm_same_size(&rd, &rn, t);
    asm_expect(&next, next, ",");
    if (asm_reg(&next, next, &rm) && (rm.cls == REG_X || rm.cls == REG_W)) {
        asm_same_size(&rd, &rm, t);
        asm_code();
        asm_out(0x1AC02000u | ((uint32_t)sf << 31) | ((uint32_t)kind << 10) |
                ((uint32_t)rm.num << 16) | ((uint32_t)rn.num << 5) | (uint32_t)rd.num);
        *rest = next;
        return;
    }
    int64_t n = asm_imm_const(&next, next);
    if (n < 0 || n >= bits || (kind == 3 && n == 0)) {
        asm_error(t, "shift amount out of range");
    }
    if (kind == 3) {
        /* a rotate by a constant is a funnel shift of the register through
         * itself */
        asm_code();
        asm_out(0x13800000u | ((uint32_t)sf << 31) | ((uint32_t)sf << 22) |
                ((uint32_t)n << 10) | ((uint32_t)rn.num << 16) | ((uint32_t)rn.num << 5) |
                (uint32_t)rd.num);
    } else {
        /* lsl is a move from (size - n), lsr and asr from n; the field ends
         * at the top bit, or for lsl where the part shifted out begins */
        asm_emit_bitfield(sf, kind == 2 ? 1 : 0, &rd, &rn, kind == 0 ? (bits - n) % bits : n,
                          kind == 0 ? bits - 1 - n : bits - 1);
    }
    *rest = next;
}

/* ubfx and sbfx: #width bits from #lsb */
static void asm_bitfield_extract(Token **rest, Token *t, Token *stop, int opc) {
    (void)stop;
    struct AsmReg rd, rn;
    Token *next = asm_dest(t, &rd, false);
    asm_expect(&next, next, ",");
    next = asm_reg_xw(next, &rn);
    asm_same_size(&rd, &rn, t);
    asm_expect(&next, next, ",");
    int64_t lsb = asm_imm_const(&next, next);
    asm_expect(&next, next, ",");
    int64_t width = asm_imm_const(&next, next);
    if (width < 1) {
        asm_error(t, "a bitfield is at least one bit wide");
    }
    asm_emit_bitfield(rd.cls == REG_X, opc, &rd, &rn, lsb, lsb + width - 1);
    *rest = next;
}

/* the extend aliases of the bitfield moves: uxtb, uxth, sxtb and sxth keep
 * 32 bits or widen; uxtw and sxtw widen all 32 bits */
static void asm_extend(Token **rest, Token *t, Token *stop, int arg) {
    /* arg: the move (ubfm or sbfm), the field's top bit, and 32 when all of
     * a 32-bit source widens */
    int opc = arg & 1, imms = (arg >> 1) & 31;
    bool widen = arg & 32;
    struct AsmReg rd, rn;
    (void)stop;
    Token *next = asm_dest(t, &rd, false);
    bool sf = rd.cls == REG_X;
    if (widen && !sf) {
        asm_error(t, "the destination is a 64-bit register here");
    }
    asm_expect(&next, next, ",");
    next = asm_reg_xw(next, &rn);
    if (rn.cls != REG_W) {
        asm_error(t, "the source is a 32-bit register here");
    }
    if (widen && opc == 0) {
        /* GNU as writes uxtw as what it is on the machine, a 32-bit move,
         * whose result the 64-bit register holds widened */
        asm_code();
        asm_out(0x2A0003E0u | ((uint32_t)rn.num << 16) | (uint32_t)rd.num);
        *rest = next;
        return;
    }
    asm_emit_bitfield(sf, opc, &rd, &rn, 0, imms);
    *rest = next;
}

/* mvn, rev, rev16, rev32, clz, rbit */
static void asm_unary_op(Token **rest, Token *t, Token *stop, int kind) {
    (void)stop;
    struct AsmReg rd, rn;
    Token *next = asm_dest(t, &rd, false);
    bool sf = rd.cls == REG_X;
    asm_expect(&next, next, ",");
    next = asm_reg_xw(next, &rn);
    asm_same_size(&rd, &rn, t);
    static const uint32_t words32[] = {
        0x2A200000u,  /* mvn: orn rd, zr, rm */
        0x5AC00800u,  /* rev */
        0x5AC00400u,  /* rev16 */
        0,            /* rev32 has no 32-bit form */
        0x5AC01000u,  /* clz */
        0x5AC00000u,  /* rbit */
    };
    static const uint32_t words64[] = {
        0xAA200000u, 0xDAC00C00u, 0xDAC00400u, 0xDAC00800u, 0xDAC01000u, 0xDAC00000u,
    };
    if (kind == 3 && !sf) {
        asm_error(t, "rev32 needs a 64-bit register");
    }
    uint32_t w = (sf ? words64[kind] : words32[kind]) | ((uint32_t)rn.num << 5) |
                 (uint32_t)rd.num;
    if (kind == 0) {
        w |= (uint32_t)rn.num << 16 | 31u << 5;
    }
    asm_code();
    asm_out(w);
    *rest = next;
}

/* csel (0), csinc (1), csinv (2), csneg (3); form 1 leaves the third
 * register out (cinc, cinv, cneg) and form 2 the second as well (cset),
 * which puts the zero register in their place and turns the condition
 * around */
static void asm_conditional(Token **rest, Token *t, Token *stop, int arg) {
    int op = arg & 3, form = arg >> 2;
    (void)stop;
    struct AsmReg rd, rn, rm;
    Token *next = asm_dest(t, &rd, false);
    bool sf = rd.cls == REG_X;
    rn.cls = sf ? REG_X : REG_W;
    rn.num = 31;
    rm = rn;
    if (form < 2) {
        asm_expect(&next, next, ",");
        next = asm_reg_xw(next, &rn);
        asm_same_size(&rd, &rn, t);
    }
    if (form == 0) {
        asm_expect(&next, next, ",");
        next = asm_reg_xw(next, &rm);
        asm_same_size(&rd, &rm, t);
    }
    if (form == 1) {
        /* cinc, cinv and cneg: the register is the second one as well */
        rm = rn;
    }
    asm_expect(&next, next, ",");
    if (next->kind != TK_IDENT || asm_cond(next->str) < 0) {
        asm_error(next, "expected a condition");
    }
    int cond = asm_cond(next->str);
    if (form > 0 && cond >= 14) {
        asm_error(next, "cset, cinc, cinv and cneg take a condition other than al and nv");
    }
    next = next->next;
    if (form > 0) {
        cond ^= 1;
    }
    asm_code();
    asm_out(0x1A800000u | ((uint32_t)sf << 31) | ((uint32_t)(op & 2) << 29) |
            ((uint32_t)rm.num << 16) | ((uint32_t)cond << 12) | ((uint32_t)(op & 1) << 10) |
            ((uint32_t)rn.num << 5) | (uint32_t)rd.num);
    *rest = next;
}

/* kind: 0 mul, 1 mneg, 2 madd, 3 msub, 4 smull, 5 umull, 6 smnegl,
 * 7 smaddl, 8 umaddl, 9 smsubl, 10 umsubl, 11 smulh, 12 umulh, 13 sdiv,
 * 14 udiv */
static void asm_multiply(Token **rest, Token *t, Token *stop, int kind) {
    (void)stop;
    struct AsmReg rd, rn, rm, ra;
    Token *next = asm_dest(t, &rd, false);
    bool sf = rd.cls == REG_X;
    bool wide = kind >= 4 && kind <= 10;   /* 32-bit sources, 64-bit result */

    if (wide && !sf) {
        asm_error(t, "the destination of a widening multiply is 64 bits");
    }
    asm_expect(&next, next, ",");
    next = asm_reg_xw(next, &rn);
    asm_expect(&next, next, ",");
    next = asm_reg_xw(next, &rm);
    if (wide) {
        if (rn.cls != REG_W || rm.cls != REG_W) {
            asm_error(t, "the sources of a widening multiply are 32 bits");
        }
    } else {
        asm_same_size(&rd, &rn, t);
        asm_same_size(&rd, &rm, t);
    }
    ra.cls = sf ? REG_X : REG_W;
    ra.num = 31;
    bool has_ra = kind == 2 || kind == 3 || (kind >= 7 && kind <= 10);
    if (equal_tok(next, ",")) {
        if (!has_ra) {
            asm_error(next, "this multiply has no addend");
        }
        next = asm_reg_xw(next->next, &ra);
        asm_same_size(&rd, &ra, t);
    }
    uint32_t w;
    if (kind == 11 || kind == 12) {
        /* the high half of a 64-bit product */
        if (!sf || rn.cls != REG_X) {
            asm_error(t, "the high half of a product needs x registers");
        }
        w = (kind == 11 ? 0x9B407C00u : 0x9BC07C00u) | ((uint32_t)rm.num << 16) |
            ((uint32_t)rn.num << 5) | (uint32_t)rd.num;
    } else if (kind == 13 || kind == 14) {
        w = (kind == 13 ? 0x1AC00C00u : 0x1AC00800u) | ((uint32_t)sf << 31) |
            ((uint32_t)rm.num << 16) | ((uint32_t)rn.num << 5) | (uint32_t)rd.num;
    } else {
        /* the first four add or subtract in the destination's size, the
         * others widen; bit 15 subtracts, and the forms without an addend
         * take the zero register */
        static const uint32_t base[15] = {
            0x1B000000u, 0x1B000000u, 0x1B000000u, 0x1B000000u,
            0x9B200000u, 0x9BA00000u, 0x9B200000u, 0x9B200000u, 0x9BA00000u,
            0x9B200000u, 0x9BA00000u, 0, 0, 0, 0,
        };
        static const bool sub[15] = {
            false, true, false, true, false, false, true, false, false, true, true,
            false, false, false, false,
        };
        w = base[kind] | ((uint32_t)sf << 31) | ((uint32_t)sub[kind] << 15) |
            ((uint32_t)rm.num << 16) | ((uint32_t)ra.num << 10) |
            ((uint32_t)rn.num << 5) | (uint32_t)rd.num;
    }
    asm_code();
    asm_out(w);
    *rest = next;
}

/* ---- loads and stores ---- */

/* the base of an address: an x register or sp */
static Token *asm_base(Token *t, struct AsmReg *rn) {
    Token *next = t;
    if (!asm_reg(&next, t, rn) || (rn->cls != REG_X && rn->cls != REG_SP)) {
        asm_error(t, "expected an x register or sp as the address");
    }
    return next;
}

/* the extension the index register of an address was given, as asm_index
 * read it */
static int g_asm_option;

/* the index register of an address: an x register taken as it is, by "lsl"
 * (the default) or widened by "sxtx", or a w register widened by "uxtw" (the
 * default) or "sxtw"; the widening or shift is by nothing or by the size of
 * the access, and `size` is log2 of it */
static Token *asm_index(Token *t, struct AsmReg *rm, int size, bool *by_size) {
    Token *next = t;
    if (!asm_reg(&next, t, rm) || (rm->cls != REG_X && rm->cls != REG_W)) {
        asm_error(t, "expected an x or w register as the index");
    }
    bool x = rm->cls == REG_X;
    /* lsl of an x register is uxtx, the option 3; uxtw of a w register is 2 */
    g_asm_option = x ? 3 : 2;
    *by_size = false;
    if (!equal_tok(next, ",")) {
        return next;
    }
    Token *mod = next->next;
    if (x && equal_ident(mod, "sxtx")) {
        g_asm_option = 7;
    } else if (x && equal_ident(mod, "lsl")) {
        g_asm_option = 3;
    } else if (!x && equal_ident(mod, "sxtw")) {
        g_asm_option = 6;
    } else if (!x && equal_ident(mod, "uxtw")) {
        g_asm_option = 2;
    } else {
        asm_error(mod, x ? "an x index register goes by lsl or by sxtx"
                         : "a w index register goes by uxtw or by sxtw");
    }
    next = mod->next;
    if (equal_tok(next, "#") || next->kind == TK_NUM) {
        int64_t amount = asm_imm_const(&next, next);
        if (amount != 0 && amount != size) {
            asm_error(mod, "the index shifts by nothing or by the size of the access");
        }
        *by_size = amount != 0;
    }
    return next;
}

/* ldr, str, ldrb, strb, ldrh, strh, ldrsb, ldrsh, ldrsw: `size` is log2 of
 * the access and `opc` the form's two bits, both -1 when the data register
 * decides; `dest` is REG_W or REG_X when only that one loads, 0 for
 * either; `store` is set for str, strb and strh */
/* arg: 0-1 the size, 3 by the register; 2-3 the opc, 3 by the register;
 * 4-5 the data register a load needs, 1 for w and 2 for x; 6 a store */
static void asm_load_store(Token **rest, Token *t, Token *stop, int arg) {
    int size = (arg & 3) == 3 ? -1 : arg & 3;
    int opc = ((arg >> 2) & 3) == 3 ? -1 : (arg >> 2) & 3;
    int dest = ((arg >> 4) & 3) == 2 ? REG_W : ((arg >> 4) & 3) == 1 ? REG_X : 0;
    bool store = arg & 64;
    bool unscaled = arg & 128;
    struct AsmReg rt, rn, rm;
    (void)stop;
    Token *next = asm_reg_xw(t, &rt);
    if ((dest == REG_W && rt.cls != REG_W) || (dest == REG_X && rt.cls != REG_X)) {
        asm_error(t, dest == REG_W ? "the data register is a w register here"
                                   : "the data register is an x register here");
    }
    bool sf = rt.cls == REG_X;
    if (size < 0) {
        size = sf ? 3 : 2;
    }
    if (opc < 0) {
        /* the sign-extended byte and halfword loads: 10 reads an x
         * register, 11 a w register */
        opc = sf ? 2 : 3;
    }
    uint32_t head = ((uint32_t)size << 30) | ((uint32_t)opc << 22);
    uint32_t rt_field = (uint32_t)rt.num;
    asm_expect(&next, next, ",");

    if (equal_tok(next, "=")) {
        /* ldr xt, =value: the value goes into the literal pool */
        if (store) {
            asm_error(next, "a store takes an address");
        }
        struct AsmVal v;
        asm_expr(&next, next->next, &v);
        int lit = asm_pool_add(&v, t);
        asm_code();
        arefs = (struct AsmRef *)asm_grow(arefs, &arefs_cap, narefs, sizeof(struct AsmRef));
        struct AsmRef *r = &arefs[narefs];
        memset(r, 0, sizeof(*r));
        r->sec = acur;
        r->off = asm_pos();
        r->rtype = R_AARCH64_LD_PREL_LO19;
        r->sym = -1;
        r->lit = lit;
        r->sym2 = -1;
        narefs++;
        asm_out((sf ? 0x58000000u : 0x18000000u) | rt_field);
        *rest = next;
        return;
    }
    if (!equal_tok(next, "[")) {
        /* ldr xt, label: a PC-relative load */
        struct AsmVal v;
        asm_expr(&next, next, &v);
        asm_pcrel((sf ? 0x58000000u : 0x18000000u) | rt_field,
                  R_AARCH64_LD_PREL_LO19, &v, t);
        *rest = next;
        return;
    }

    next = asm_base(next->next, &rn);
    int rnn = rn.cls == REG_SP ? 31 : rn.num;
    uint32_t w = head | ((uint32_t)rnn << 5) | rt_field;
    if (equal_tok(next, ",") && equal_tok(next->next, ":")) {
        /* [xn, :lo12:sym]: the low 12 bits of the symbol, by a relocation of
         * the access's size */
        static const int lo12[4] = {R_AARCH64_LDST8_ABS_LO12_NC, R_AARCH64_LDST16_ABS_LO12_NC,
                                    R_AARCH64_LDST32_ABS_LO12_NC, R_AARCH64_LDST64_ABS_LO12_NC};
        struct AsmVal v;
        asm_expr(&next, next->next, &v);
        asm_expect(&next, next, "]");
        asm_expect_end(next, stop);
        asm_reloc_word(w | 0x39000000u, lo12[size], &v, t);
        *rest = next;
        return;
    }
    int64_t imm = 0;
    bool has_imm = false;
    /* 0 unsigned offset, 1 post-index, 3 pre-index; an unsigned offset
     * that does not fit becomes an unscaled one */
    int mode = 0;
    if (equal_tok(next, ",")) {
        Token *off = next->next;
        if (asm_reg(&next, off, &rm) && (rm.cls == REG_X || rm.cls == REG_W)) {
            /* [xn, xm{, lsl #size}] and [xn, wm{, uxtw #size}]: the option says
             * how the index widens, S that it shifts by the size of the access */
            bool by_size;
            next = asm_index(off, &rm, size, &by_size);
            asm_expect(&next, next, "]");
            asm_expect_end(next, stop);
            asm_code();
            asm_out(w | 0x38000000u | (1u << 21) | ((uint32_t)rm.num << 16) |
                    ((uint32_t)g_asm_option << 13) | ((uint32_t)by_size << 12) | (1u << 11));
            *rest = next;
            return;
        }
        imm = asm_imm_const(&next, off);
        has_imm = true;
    }
    asm_expect(&next, next, "]");
    if (equal_tok(next, "!")) {
        if (!has_imm) {
            asm_error(next, "a pre-index carries its offset in the bracket");
        }
        mode = 3;
        next = next->next;
    } else if (equal_tok(next, ",")) {
        if (has_imm) {
            asm_error(next, "a post-index carries its offset after the bracket");
        }
        imm = asm_imm_const(&next, next->next);
        mode = 1;
    }
    if (mode == 0 && !unscaled && imm >= 0 && imm % (1 << size) == 0 && imm / (1 << size) < 4096) {
        w |= 0x39000000u | ((uint32_t)(imm >> size) << 10);
    } else {
        /* unscaled, post-index or pre-index: a signed offset of 9 bits */
        if (imm < -256 || imm > 255) {
            asm_error(t, "the offset does not fit");
        }
        w |= 0x38000000u | ((uint32_t)(imm & 0x1FF) << 12) | ((uint32_t)mode << 10);
    }
    asm_code();
    asm_out(w);
    *rest = next;
}

/* ldp and stp: two registers of one size, 32, 64 or 128 bits */
static void asm_load_store_pair(Token **rest, Token *t, Token *stop, int load) {
    (void)stop;
    struct AsmReg rt, rt2, rn;
    Token *next = t;
    if (!asm_reg(&next, t, &rt) || rt.cls == REG_SP) {
        asm_error(t, "expected a register");
    }
    asm_expect(&next, next, ",");
    if (!asm_reg(&next, next, &rt2) || rt2.cls != rt.cls) {
        asm_error(t, "the two registers of a pair have the same size");
    }
    int size = rt.cls == REG_X ? 8 : rt.cls == REG_W ? 4 : 16;
    asm_expect(&next, next, ",");
    asm_expect(&next, next, "[");
    next = asm_base(next, &rn);
    int rnn = rn.cls == REG_SP ? 31 : rn.num;
    int64_t imm = 0;
    bool has_imm = false;
    /* 0 signed offset, 1 post-index, 3 pre-index */
    int mode = 0;
    if (equal_tok(next, ",")) {
        imm = asm_imm_const(&next, next->next);
        has_imm = true;
    }
    asm_expect(&next, next, "]");
    if (equal_tok(next, "!")) {
        if (!has_imm) {
            asm_error(next, "a pre-index carries its offset in the bracket");
        }
        mode = 3;
        next = next->next;
    } else if (equal_tok(next, ",")) {
        if (has_imm) {
            asm_error(next, "a post-index carries its offset after the bracket");
        }
        imm = asm_imm_const(&next, next->next);
        mode = 1;
    }
    if (imm % size != 0 || imm / size < -64 || imm / size > 63) {
        asm_error(t, "the offset of a pair is a multiple of its size within 64 steps");
    }
    /* 101 for the 32-bit registers, 101 with bit 26 for the vector ones */
    uint32_t head = (rt.cls == REG_W ? 0u : 2u << 30) | (rt.cls == REG_Q ? 1u << 26 : 0u) |
                    ((uint32_t)load << 22);
    uint32_t base = mode == 0 ? 0x29000000u : mode == 1 ? 0x28800000u : 0x29800000u;
    asm_code();
    asm_out(base | head | ((uint32_t)((imm / size) & 0x7F) << 15) |
            ((uint32_t)rt2.num << 10) | ((uint32_t)rnn << 5) | (uint32_t)rt.num);
    *rest = next;
}

/* ldxr, ldaxr, stxr, stlxr, ldar, stlr: arg names the instruction, the
 * size of the access (15 for the data register's) and the form: a load, a
 * store with a status register, a store */
static void asm_ordered(Token **rest, Token *t, Token *stop, int arg) {
    /* the 32-bit words; the b and h forms clear bits 31-30, the x forms set both */
    static const uint32_t words[] = {
        0x885F7C00u,  /* ldxr */
        0x885FFC00u,  /* ldaxr */
        0x88007C00u,  /* stxr */
        0x8800FC00u,  /* stlxr */
        0x88DFFC00u,  /* ldar */
        0x889FFC00u,  /* stlr */
    };
    int kind = arg & 7;
    int size = ((arg >> 3) & 15) == 15 ? -1 : (arg >> 3) & 15;
    int form = arg >> 7;
    struct AsmReg rt, rn;
    Token *next;
    uint32_t status = 0;
    if (form == 1) {
        struct AsmReg rs;
        next = t;
        if (!asm_reg(&next, t, &rs) || rs.cls != REG_W || rs.num == 31) {
            asm_error(t, "expected a w status register");
        }
        status = (uint32_t)rs.num << 16;
        asm_expect(&next, next, ",");
        next = asm_reg_xw(next, &rt);
    } else {
        next = asm_reg_xw(t, &rt);
    }
    if (size < 0) {
        size = rt.cls == REG_X ? 3 : 2;
    } else if (rt.cls != REG_W) {
        asm_error(t, "the data register is a w register here");
    }
    asm_expect(&next, next, ",");
    asm_expect(&next, next, "[");
    next = asm_base(next, &rn);
    if (equal_tok(next, ",")) {
        if (asm_imm_const(&next, next->next) != 0) {
            asm_error(next, "this access takes no offset");
        }
    }
    asm_expect(&next, next, "]");
    asm_expect_end(next, stop);
    asm_code();
    /* the table holds the 32-bit form: 10 in bits 31-30 */
    asm_out((words[kind] & 0x3FFFFFFFu) | ((uint32_t)size << 30) | status |
            ((uint32_t)(rn.cls == REG_SP ? 31 : rn.num) << 5) | (uint32_t)rt.num);
    *rest = next;
}

/* ---- branches and addresses ---- */

/* b, bl, cbz, cbnz, tbz, tbnz */
static void asm_branch(Token **rest, Token *t, Token *stop, int kind) {
    (void)stop;
    uint32_t word;
    int rtype;
    Token *next = t;
    if (kind <= 1) {
        word = kind == 0 ? 0x14000000u : 0x94000000u;
        rtype = kind == 0 ? R_AARCH64_JUMP26 : R_AARCH64_CALL26;
    } else if (kind <= 3) {
        struct AsmReg rt;
        next = asm_reg_xw(t, &rt);
        asm_expect(&next, next, ",");
        word = 0x34000000u | ((uint32_t)(rt.cls == REG_X) << 31) |
               ((uint32_t)(kind == 3) << 24) | (uint32_t)rt.num;
        rtype = R_AARCH64_CONDBR19;
    } else {
        struct AsmReg rt;
        next = asm_reg_xw(t, &rt);
        asm_expect(&next, next, ",");
        int64_t bit = asm_imm_const(&next, next);
        if (bit < 0 || bit >= (rt.cls == REG_X ? 64 : 32)) {
            asm_error(t, "the bit number is out of range");
        }
        asm_expect(&next, next, ",");
        word = 0x36000000u | ((uint32_t)(bit >> 5) << 31) | ((uint32_t)(kind == 5) << 24) |
               ((uint32_t)((uint32_t)bit & 31u) << 19) | (uint32_t)rt.num;
        rtype = R_AARCH64_TSTBR14;
    }
    struct AsmVal v;
    asm_expr(&next, next, &v);
    asm_pcrel(word, rtype, &v, t);
    *rest = next;
}

/* adr and adrp */
static void asm_address(Token **rest, Token *t, Token *stop, int page) {
    (void)stop;
    struct AsmReg rd;
    Token *next = asm_reg_of(t, REG_X, false, false, &rd);
    asm_expect(&next, next, ",");
    struct AsmVal v;
    asm_expr(&next, next, &v);
    if (page) {
        asm_reloc_word(0x90000000u | (uint32_t)rd.num, R_AARCH64_ADR_PREL_PG_HI21, &v, t);
    } else {
        asm_pcrel(0x10000000u | (uint32_t)rd.num, R_AARCH64_ADR_PREL_LO21, &v, t);
    }
    *rest = next;
}

/* br, blr, ret, eret, drps: an x register, x30 for a ret without one */
static void asm_register_branch(Token **rest, Token *t, Token *stop, int arg) {
    static const uint32_t words[] = {
        0xD61F0000u,  /* br */
        0xD63F0000u,  /* blr */
        0xD65F0000u,  /* ret */
        0xD69F03E0u,  /* eret */
        0xD6BF03E0u,  /* drps */
    };
    struct AsmReg rn;
    rn.num = 30;
    Token *next = t;
    if (arg >= 3) {
        asm_expect_end(t, stop);
    } else if (t != stop) {
        next = asm_reg_of(t, REG_X, false, false, &rn);
        asm_expect_end(next, stop);
    }
    asm_code();
    asm_out(arg >= 3 ? words[arg] : words[arg] | ((uint32_t)rn.num << 5));
    *rest = next;
}

/* ---- the system ---- */

static bool asm_streq_ci(char *a, char *b) {
    while (*a && *b) {
        char ca = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char cb = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (ca != cb) {
            return false;
        }
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* a system register: a name of the table, or S<op0>_<op1>_C<CRn>_C<CRm>_<op2> */
static bool asm_sysreg(Token *t, int *op0, int *op1, int *crn, int *crm, int *op2) {
    if (t->kind != TK_IDENT) {
        return false;
    }
    for (int i = 0; sysregs[i].name; i++) {
        if (asm_streq_ci(t->str, sysregs[i].name)) {
            *op0 = sysregs[i].op0;
            *op1 = sysregs[i].op1;
            *crn = sysregs[i].crn;
            *crm = sysregs[i].crm;
            *op2 = sysregs[i].op2;
            return true;
        }
    }
    char *s = t->str;
    if (*s != 'S' && *s != 's') {
        return false;
    }
    int v[5];
    s++;
    for (int n = 0; n < 5; n++) {
        if (n == 2 || n == 3) {
            if (*s != 'C' && *s != 'c') {
                return false;
            }
            s++;
        }
        if (*s == '\0') {
            return false;
        }
        v[n] = 0;
        while (*s >= '0' && *s <= '9') {
            v[n] = v[n] * 10 + (*s - '0');
            s++;
        }
        if (n < 4) {
            if (*s != '_') {
                return false;
            }
            s++;
        }
    }
    if (*s != '\0' || v[0] < 2 || v[0] > 3 || v[1] > 7 || v[2] > 15 || v[3] > 15 || v[4] > 7) {
        return false;
    }
    *op0 = v[0];
    *op1 = v[1];
    *crn = v[2];
    *crm = v[3];
    *op2 = v[4];
    return true;
}

/* mrs and msr; the immediate forms are daifset, daifclr and spsel */
static void asm_msr_mrs(Token **rest, Token *t, Token *stop, int read) {
    struct AsmReg rt;
    int op0, op1, crn, crm, op2;
    Token *next;
    if (read) {
        next = asm_reg_of(t, REG_X, false, false, &rt);
        asm_expect(&next, next, ",");
        if (!asm_sysreg(next, &op0, &op1, &crn, &crm, &op2)) {
            asm_error(next, strcat2("'", strcat2(next->str, "' is not a system register this knows")));
        }
        next = next->next;
        asm_expect_end(next, stop);
        /* reading has bit 21 */
        asm_code();
        asm_out(0xD5200000u | ((uint32_t)op0 << 19) | ((uint32_t)op1 << 16) |
                ((uint32_t)crn << 12) | ((uint32_t)crm << 8) | ((uint32_t)op2 << 5) |
                (uint32_t)rt.num);
        *rest = next;
        return;
    }

    /* daifset, daifclr and spsel are PSTATE bits and take a mask; the rest
     * takes a register */
    char *name = t->kind == TK_IDENT ? t->str : (char *)"";
    uint32_t base;
    int limit = 15;
    if (asm_streq_ci(name, "daifset")) {
        base = 0xD50340DFu;
    } else if (asm_streq_ci(name, "daifclr")) {
        base = 0xD50340FFu;
    } else if (asm_streq_ci(name, "spsel")) {
        base = 0xD50040BFu;
        limit = 1;
    } else {
        if (!asm_sysreg(t, &op0, &op1, &crn, &crm, &op2)) {
            asm_error(t, strcat2("'", strcat2(name, "' is not a system register this knows")));
        }
        next = t->next;
        asm_expect(&next, next, ",");
        next = asm_reg_of(next, REG_X, false, true, &rt);
        asm_expect_end(next, stop);
        asm_code();
        asm_out(0xD5000000u | ((uint32_t)op0 << 19) | ((uint32_t)op1 << 16) |
                ((uint32_t)crn << 12) | ((uint32_t)crm << 8) | ((uint32_t)op2 << 5) |
                (uint32_t)rt.num);
        *rest = next;
        return;
    }
    next = t->next;
    asm_expect(&next, next, ",");
    int64_t imm = asm_imm_const(&next, next);
    if (imm < 0 || imm > limit) {
        asm_error(t, "the mask is out of range");
    }
    asm_expect_end(next, stop);
    asm_code();
    asm_out(base | ((uint32_t)imm << 8));
    *rest = next;
}

/* the domains a barrier works on */
static const struct AsmDomain {
    char *name;
    int crm;
} domains[] = {
    {"oshld", 1}, {"oshst", 2}, {"osh", 3}, {"nshld", 5}, {"nshst", 6}, {"nsh", 7},
    {"ishld", 9}, {"ishst", 10}, {"ish", 11}, {"ld", 13}, {"sy", 15}, {NULL, 0},
};

/* dsb, dmb and isb */
static void asm_barrier(Token **rest, Token *t, Token *stop, int kind) {
    /* dsb and dmb differ in op2, isb takes sy and nothing else */
    uint32_t word = kind == 0 ? 0xD503309Fu : kind == 1 ? 0xD50330BFu : 0xD5033FDFu;
    Token *next = t;
    if (t != stop) {
        int i;
        for (i = 0; domains[i].name && !equal_ident(t, domains[i].name); i++) {
        }
        if (!domains[i].name || (kind == 2 && domains[i].crm != 15)) {
            asm_error(t, "unknown barrier domain");
        }
        word |= (uint32_t)domains[i].crm << 8;
        next = t->next;
    } else if (kind != 2) {
        /* the domain is sy when none is named */
        word |= 15u << 8;
    }
    asm_expect_end(next, stop);
    asm_code();
    asm_out(word);
    *rest = next;
}

/* nop, yield, wfe, wfi, sev, sevl, esb, psb csync, tsb csync, csdb */
static void asm_hint(Token **rest, Token *t, Token *stop, int arg) {
    asm_expect_end(t, stop);
    asm_code();
    asm_out(0xD503201Fu | ((uint32_t)(arg >> 8) << 8) | ((uint32_t)(arg & 0xFF) << 5));
    *rest = t;
}

/* operations on the TLB, the instruction cache and the data cache: op1,
 * CRm and op2; the CRn is 8 for the TLB and 7 for the two caches.  Those
 * that take an address or a way take an x register, xzr when none is
 * given */
static const struct AsmSysOp {
    char *name;
    int kind;        /* 0 tlbi, 1 ic, 2 dc */
    int op1, crm, op2;
} sysops[] = {
    {"vmalle1", 0, 0, 7, 0},   {"vmalle1is", 0, 0, 3, 0},
    {"vae1", 0, 0, 7, 1},      {"vae1is", 0, 0, 3, 1},
    {"vale1", 0, 0, 7, 5},     {"vale1is", 0, 0, 3, 5},
    {"alle1", 0, 4, 7, 4},     {"alle1is", 0, 4, 3, 4},
    {"vae2", 0, 4, 7, 1},      {"vae2is", 0, 4, 3, 1},
    {"vale2", 0, 4, 7, 5},     {"vale2is", 0, 4, 3, 5},
    {"alle2", 0, 4, 7, 0},     {"alle2is", 0, 4, 3, 0},
    {"vmalls12e1", 0, 4, 7, 6},
    {"vae3", 0, 6, 7, 1},      {"vae3is", 0, 6, 3, 1},
    {"vale3", 0, 6, 7, 5},     {"vale3is", 0, 6, 3, 5},
    {"alle3", 0, 6, 7, 0},     {"alle3is", 0, 6, 3, 0},
    {"iallu", 1, 0, 5, 0},     {"ialluis", 1, 0, 1, 0},
    {"ivau", 1, 3, 5, 1},
    /* by virtual address, to the point of coherency, the point of
     * unification or the point of persistence; by way */
    {"zva", 2, 3, 4, 1},       {"cvac", 2, 3, 10, 1},    {"cvau", 2, 3, 11, 1},
    {"civac", 2, 3, 14, 1},    {"cvap", 2, 3, 12, 1},
    {"isw", 2, 0, 6, 2},       {"csw", 2, 0, 10, 2},     {"cisw", 2, 0, 14, 2},
    {NULL, 0, 0, 0, 0},
};

static void asm_sysop(Token **rest, Token *t, Token *stop, int kind) {
    static char *const names[] = { "tlbi", "ic", "dc" };
    int i;
    for (i = 0; sysops[i].name && !(sysops[i].kind == kind && equal_ident(t, sysops[i].name)); i++) {
    }
    if (!sysops[i].name) {
        asm_error(t, strcat2("unknown operation of ", strcat2(names[kind], "")));
    }
    Token *next = t->next;
    int rt = 31;
    if (next != stop) {
        struct AsmReg r;
        asm_expect(&next, next, ",");
        next = asm_reg_of(next, REG_X, false, true, &r);
        rt = r.num;
    }
    asm_expect_end(next, stop);
    asm_code();
    asm_out(0xD5080000u | ((uint32_t)(kind == 0 ? 8 : 7) << 12) |
            ((uint32_t)sysops[i].op1 << 16) | ((uint32_t)sysops[i].crm << 8) |
            ((uint32_t)sysops[i].op2 << 5) | (uint32_t)rt);
    *rest = next;
}

/* svc, hvc, smc, brk and hlt: a 16-bit immediate */
static void asm_exception(Token **rest, Token *t, Token *stop, int kind) {
    static const uint32_t words[] = {
        0xD4000001u,  /* svc */
        0xD4000002u,  /* hvc */
        0xD4000003u,  /* smc */
        0xD4200000u,  /* brk */
        0xD4400000u,  /* hlt */
    };
    Token *next = t;
    uint32_t imm = 0;
    if (t != stop) {
        int64_t v = asm_imm_const(&next, t);
        if (v < 0 || v > 0xFFFF) {
            asm_error(t, "the immediate does not fit in 16 bits");
        }
        imm = (uint32_t)v;
    }
    asm_expect_end(next, stop);
    asm_code();
    asm_out(words[kind] | (imm << 5));
    *rest = next;
}

/* ---- directives ---- */

/* .text, .data, .bss and .rodata: the section of that name */
static void asm_named_section(Token *t, Token *stop, char *dir) {
    char *name = strcat2((char *)".", dir);
    uint64_t flags;
    int type;
    asm_default_attrs(name, &flags, &type);
    asm_expect_end(t, stop);
    acur = asm_new_section(name, flags, type);
}

/* .section name, "flags", @type */
static void asm_section_directive(Token *t, Token *stop) {
    Token *next = t;
    char *name = asm_symbol_name(&next, t, true);
    if (!name) {
        asm_error(t, "expected a section name");
    }
    uint64_t flags;
    int type;
    asm_default_attrs(name, &flags, &type);
    if (equal_tok(next, ",")) {
        Token *fl = next->next;
        if (fl->kind != TK_STR) {
            asm_error(fl, "expected the section's flags in quotes");
        }
        flags = 0;
        for (int i = 0; i < fl->cnt; i++) {
            char c = fl->str[i];
            if (c == 'a') {
                flags |= SHF_ALLOC;
            } else if (c == 'w') {
                flags |= SHF_WRITE;
            } else if (c == 'x') {
                flags |= SHF_EXECINSTR;
            } else {
                asm_error(fl, strcat2("the section flag '", strcat2(xstrndup(&c, 1),
                                                                    "' is not supported")));
            }
        }
        next = fl->next;
        if (equal_tok(next, ",")) {
            Token *at = next->next;
            if (!equal_tok(at, "@")) {
                asm_error(at, "expected '@progbits', '@nobits' or '@note'");
            }
            if (equal_ident(at->next, "progbits")) {
                type = SHT_PROGBITS;
            } else if (equal_ident(at->next, "nobits")) {
                type = SHT_NOBITS;
            } else if (equal_ident(at->next, "note")) {
                type = SHT_NOTE;
            } else {
                asm_error(at->next, "expected '@progbits', '@nobits' or '@note'");
            }
            next = at->next->next;
        }
    }
    asm_expect_end(next, stop);
    acur = asm_new_section(name, flags, type);
}

/* .global and .globb */
static void asm_global_directive(Token *t, Token *stop) {
    Token *next = t;
    for (;;) {
        char *name = asm_symbol_name(&next, next, false);
        if (!name) {
            asm_error(next, "expected a symbol");
        }
        asyms[asm_sym(name)].global = true;
        if (next == stop) {
            return;
        }
        asm_expect(&next, next, ",");
    }
}

/* .align and .p2align take a power of two, .balign a byte count; the fill
 * is NOPs in an executable section and zeros elsewhere, or the byte the
 * directive names */
static void asm_align_directive(Token *t, Token *stop, bool bytes) {
    Token *next = t;
    int64_t align = asm_const_expr(&next, t);
    if (!bytes) {
        if (align < 0 || align > 28) {
            asm_error(t, "alignment out of range");
        }
        align = 1 << align;
    }
    uint32_t fill = 0x100;      /* the default */
    int64_t max = -1;
    if (next != stop) {
        asm_expect(&next, next, ",");
        int64_t v = asm_const_expr(&next, next);
        if (v < 0 || v > 255) {
            asm_error(t, "a fill is one byte");
        }
        fill = (uint32_t)v;
        if (next != stop) {
            asm_expect(&next, next, ",");
            max = asm_const_expr(&next, next);
        }
    }
    if (align <= 0 || (align & (align - 1)) != 0) {
        asm_error(t, "an alignment is a power of two");
    }
    if (max >= 0 && (int64_t)align_up64((uint64_t)asm_pos(), (uint64_t)align) - asm_pos() > max) {
        asm_expect_end(next, stop);
        return;
    }
    asm_pad(align, fill);
    asm_expect_end(next, stop);
}

/* .space, .zero and .skip */
static void asm_space_directive(Token *t, Token *stop) {
    Token *next = t;
    int64_t n = asm_const_expr(&next, t);
    uint32_t fill = 0;
    if (next != stop) {
        asm_expect(&next, next, ",");
        int64_t v = asm_const_expr(&next, next);
        if (v < 0 || v > 255) {
            asm_error(t, "a fill is one byte");
        }
        fill = (uint32_t)v;
    }
    asm_expect_end(next, stop);
    if (n == 0) {
        asm_data_none();
        return;
    }
    asm_data_here();
    asm_out_fill(n, fill, 1);
}

/* how the current position enters an expression that reads it: the
 * expression is read again with "." a thousand bytes on, and the constant
 * is that many times the coefficient, when the symbol is still the same */
static int64_t asm_dot_coefficient(struct AsmVal *v, Token *start) {
    struct AsmVal again;
    Token *next;
    asm_diff_ok = true;
    asm_dot_bias = 1000;
    asm_expr(&next, start, &again);
    asm_dot_bias = 0;
    asm_diff_ok = false;
    int64_t d = again.val - v->val;
    if (again.sym != v->sym || again.num != v->num || again.spec != v->spec || d % 1000 != 0) {
        return 0;
    }
    return d / 1000;
}

/* .byte, .hword, .short, .word, .long, .int, .quad, .xword: a symbol goes
 * into two, four or eight bytes, as a relocation of that size, and none of
 * the directives changes the section's alignment.  "." enters in the two
 * forms GNU as has: subtracted once, "symbol - ." or "constant - .", it
 * makes a PC-relative word, a relocation of the PREL kind with what is
 * left for its addend; added once, "." with constants is the address in its
 * own section, a relocation against the section.  In any other way it is
 * no form GNU as has either. */
static void asm_data_directive(Token *t, Token *stop, int size) {
    Token *next = t;
    asm_data();
    for (;;) {
        struct AsmVal v;
        Token *start = next;
        bool prel = false, here = false;
        asm_dot_seen = false;
        asm_diff_ok = true;
        asm_diff_a = asm_diff_b = -1;
        asm_expr(&next, next, &v);
        asm_diff_ok = false;
        if (asm_dot_seen) {
            if (size == 1) {
                asm_error(t, "a symbol goes into a .quad, a .word or a .short");
            }
            if (v.num || asm_diff_a >= 0) {
                asm_error(t, "with the current position \".\", a word reads \"symbol - .\" or a constant");
            }
            int64_t k = asm_dot_coefficient(&v, start);
            if (v.sym >= 0 && k == -1 && v.spec == SPEC_NONE) {
                prel = true;
            } else if (v.sym < 0 && k == 1) {
                here = true;
            } else if (v.sym < 0 && k == -1) {
                /* a constant less ".": the relocation names no symbol, as
                 * GNU as writes this one, and the constant is the addend */
                v.sym = -1;
                prel = true;
            } else if (k != 0) {
                asm_error(t, "with the current position \".\", a word reads \"symbol - .\", "
                             "\"constant - .\" or a constant");
            }
        }
        if (here) {
            asm_add_ref(size == 8 ? R_AARCH64_ABS64 : size == 4 ? R_AARCH64_ABS32 : R_AARCH64_ABS16, &v);
            arefs[narefs - 1].sym = -1;
            arefs[narefs - 1].ssec = acur;
            asm_out_value(0, size);
        } else if (prel) {
            /* the addend is what is left of the constant once "." is taken
             * out of it */
            v.val += asm_pos();
            asm_add_ref(size == 8 ? R_AARCH64_PREL64 : size == 4 ? R_AARCH64_PREL32 : R_AARCH64_PREL16,
                        &v);
            arefs[narefs - 1].nullsym = v.sym < 0;
            asm_out_value(0, size);
        } else if (asm_diff_a >= 0) {
            int rtype = size == 8 ? R_AARCH64_ABS64 : size == 4 ? R_AARCH64_ABS32 : R_AARCH64_ABS16;
            asm_add_ref(rtype, &v);
            arefs[narefs - 1].sym = asm_diff_a;
            arefs[narefs - 1].sym2 = asm_diff_b;
            asm_out_value(0, size);
        } else if (!asm_is_const(&v)) {
            if (size == 1) {
                asm_error(t, "a symbol goes into a .quad, a .word or a .short");
            }
            asm_add_ref(size == 8 ? R_AARCH64_ABS64
                                  : size == 4 ? R_AARCH64_ABS32 : R_AARCH64_ABS16, &v);
            asm_out_value(0, size);
        } else {
            asm_out_value(v.val, size);
        }
        if (next == stop) {
            return;
        }
        asm_expect(&next, next, ",");
    }
}

/* .ascii, .asciz and .string */
static void asm_ascii_directive(Token *t, Token *stop, bool nul) {
    Token *next = t;
    uint8_t zero = 0;
    for (;;) {
        if (next->kind != TK_STR) {
            asm_error(next, "expected a string");
        }
        if (next->cnt + nul == 0) {
            asm_data_none();
        } else {
            asm_data();
        }
        asm_out_bytes((uint8_t *)next->str, next->cnt);
        if (nul) asm_out_bytes(&zero, 1);
        next = next->next;
        if (next == stop) return;
        asm_expect(&next, next, ",");
    }
}

/* the file of .incbin: as named, or in an include directory */
static char *asm_read_named_file(char *name, Token *tok) {
    char *data = read_file(name);
    if (data) {
        return data;
    }
    for (int i = 0; i < n_inc_dirs; i++) {
        char *cand = strcat2(strcat2(inc_dirs[i], "/"), name);
        data = read_file(cand);
        if (data) {
            return data;
        }
    }
    asm_error(tok, strcat2("cannot find '", strcat2(name, "' for .incbin")));
    return NULL;
}

/* .incbin "file" */
static void asm_incbin_directive(Token *t, Token *stop) {
    if (t->kind != TK_STR) {
        asm_error(t, "expected a file name in quotes");
    }
    Token *next = t->next;
    int64_t skip = 0, count = -1;
    if (next != stop) {
        asm_expect(&next, next, ",");
        skip = asm_const_expr(&next, next);
        if (next != stop) {
            asm_expect(&next, next, ",");
            count = asm_const_expr(&next, next);
        }
    }
    asm_expect_end(next, stop);
    char *data = asm_read_named_file(t->str, t);
    size_t len = last_read_len;
    if (skip < 0 || (size_t)skip > len || count < -1 || (count >= 0 && (size_t)count > len - (size_t)skip)) {
        asm_error(t, "the part of the file lies outside it");
    }
    size_t n = count < 0 ? len - (size_t)skip : (size_t)count;
    if (n == 0) {
        asm_data_none();
    } else {
        asm_data();
    }
    asm_out_bytes((uint8_t *)data + skip, (int)n);
    free(data);
}

/* .equ and .set give a symbol a value; .set may give it another one later */
/* "name = expression" and ".equ name, expression": .set and = define a
 * symbol again, .equ does not */
static void asm_set_symbol(char *name, Token *t, Token *stop, bool redefinable) {
    if (asm_inline) {
        asm_error(t, "inline assembly can hold instructions only");
    }
    Token *next = t;
    struct AsmVal v;
    asm_expr(&next, next, &v);
    asm_expect_end(next, stop);
    int i = asm_sym(name);
    if (!redefinable && asyms[i].sec != -1) {
        asm_error(t, strcat2("symbol '", strcat2(name, "' is already defined; .set defines it again")));
    }
    if (asm_is_const(&v)) {
        asyms[i].sec = -2;
        asyms[i].value = v.val;
    } else if (v.sym >= 0 && asyms[v.sym].sec != -1) {
        asyms[i].sec = asyms[v.sym].sec;
        asyms[i].value = asyms[v.sym].value + v.val;
    } else {
        asm_error(t, "the symbol is not defined yet");
    }
}

static void asm_equ_directive(Token *t, Token *stop, bool redefinable) {
    Token *next = t;
    char *name = asm_symbol_name(&next, t, false);
    if (!name) {
        asm_error(t, "expected a symbol");
    }
    asm_expect(&next, next, ",");
    asm_set_symbol(name, next, stop, redefinable);
}

/* .type name, %function: the symbol's kind in the table.  GNU as takes the
 * kind after a mark (%, @ or #), as it stands, or as its STT_ constant */
static void asm_type_directive(Token *t, Token *stop) {
    Token *next = t;
    char *name = asm_symbol_name(&next, t, false);
    if (!name) {
        asm_error(t, "expected a symbol");
    }
    asm_expect(&next, next, ",");
    if (equal_tok(next, "%") || equal_tok(next, "@") || equal_tok(next, "#")) {
        next = next->next;
    }
    static const struct {
        char *name;
        uint8_t type;
    } kinds[] = {
        {"notype", STT_NOTYPE}, {"object", STT_OBJECT}, {"function", STT_FUNC},
        {"common", STT_OBJECT}, {"tls_object", STT_TLS},
        {"gnu_indirect_function", STT_GNU_IFUNC},
        {"STT_NOTYPE", STT_NOTYPE}, {"STT_OBJECT", STT_OBJECT},
        {"STT_FUNC", STT_FUNC}, {"STT_COMMON", STT_OBJECT}, {"STT_TLS", STT_TLS},
        {"STT_GNU_IFUNC", STT_GNU_IFUNC},
    };
    uint8_t type = STT_NOTYPE;
    bool known = false;
    for (int i = 0; i < 12 && !known; i++) {
        if (next->kind == TK_IDENT && asm_streq_ci(next->str, kinds[i].name)) {
            type = kinds[i].type;
            known = true;
        }
    }
    if (!known) {
        asm_error(next, "expected a kind after .type: %notype, %object, %function, "
                        "%tls_object or %gnu_indirect_function");
    }
    asm_expect_end(next->next, stop);
    asyms[asm_sym(name)].type = type;
}

/* .size name, expression: the symbol's size, which may name symbols that
 * the rest of the file defines */
static void asm_size_directive(Token *t, Token *stop) {
    Token *next = t;
    char *name = asm_symbol_name(&next, t, false);
    if (!name) {
        asm_error(t, "expected a symbol");
    }
    asm_expect(&next, next, ",");
    struct AsmVal v;
    asm_diff_ok = true;
    asm_size_expr = true;
    asm_diff_a = asm_diff_b = -1;
    asm_expr(&next, next, &v);
    asm_diff_ok = false;
    asm_size_expr = false;
    asm_expect_end(next, stop);
    if (!asm_is_const(&v)) {
        asm_error(t, "the size is a number, or the difference of two symbols");
    }
    struct AsmSym *s = &asyms[asm_sym(name)];
    s->has_size = true;
    s->size = v.val;
    s->size_a = asm_diff_a;
    s->size_b = asm_diff_b;
}

/* .inst: words that are code without being read */
static void asm_inst_directive(Token *t, Token *stop) {
    Token *next = t;
    asm_code();
    for (;;) {
        int64_t w = asm_const_expr(&next, next);
        asm_out((uint32_t)w);
        if (next == stop) return;
        asm_expect(&next, next, ",");
    }
}

/* ---- the directives ---- */

static void asm_directive(Token *t, Token *stop, char *dir) {
    if (asm_inline) {
        asm_error(t, "inline assembly can hold instructions only");
    }
    if (!strcmp(dir, "text") || !strcmp(dir, "data") || !strcmp(dir, "bss") ||
        !strcmp(dir, "rodata")) {
        asm_named_section(t, stop, dir);
    } else if (!strcmp(dir, "section")) {
        asm_section_directive(t, stop);
    } else if (!strcmp(dir, "global") || !strcmp(dir, "globl")) {
        asm_global_directive(t, stop);
    } else if (!strcmp(dir, "align") || !strcmp(dir, "p2align")) {
        asm_align_directive(t, stop, false);
    } else if (!strcmp(dir, "balign")) {
        asm_align_directive(t, stop, true);
    } else if (!strcmp(dir, "space") || !strcmp(dir, "zero") || !strcmp(dir, "skip")) {
        asm_space_directive(t, stop);
    } else if (!strcmp(dir, "byte")) {
        asm_data_directive(t, stop, 1);
    } else if (!strcmp(dir, "hword") || !strcmp(dir, "short")) {
        asm_data_directive(t, stop, 2);
    } else if (!strcmp(dir, "word") || !strcmp(dir, "long") || !strcmp(dir, "int")) {
        asm_data_directive(t, stop, 4);
    } else if (!strcmp(dir, "quad") || !strcmp(dir, "xword")) {
        asm_data_directive(t, stop, 8);
    } else if (!strcmp(dir, "ascii")) {
        asm_ascii_directive(t, stop, false);
    } else if (!strcmp(dir, "asciz") || !strcmp(dir, "string")) {
        asm_ascii_directive(t, stop, true);
    } else if (!strcmp(dir, "incbin")) {
        asm_incbin_directive(t, stop);
    } else if (!strcmp(dir, "ltorg")) {
        asm_expect_end(t, stop);
        asm_pool_dump(acur);
    } else if (!strcmp(dir, "equ") || !strcmp(dir, "set")) {
        asm_equ_directive(t, stop, dir[0] == 's');
    } else if (!strcmp(dir, "inst")) {
        asm_inst_directive(t, stop);
    } else if (!strcmp(dir, "type")) {
        asm_type_directive(t, stop);
    } else if (!strcmp(dir, "size")) {
        asm_size_directive(t, stop);
    } else if (!strcmp(dir, "arch") || !strcmp(dir, "cpu")) {
        /* what they say does not change the bytes: read and dropped */
    } else if (!strcmp(dir, "macro") || !strcmp(dir, "endm")) {
        asm_error(t, ".macro and .endm stand on lines of their own");
    } else {
        asm_error(t, strcat2("the directive '.", strcat2(dir, "' is not supported")));
    }
}

/* ---- macros ---- */

struct AsmMacro {
    char *name;
    char *params[16];
    int nparams;
    Token *body;        /* the first token of the body; NULL for none */
    Token *body_end;    /* the last token of the body */
    struct AsmMacro *next;
};

static struct AsmMacro *amacros;
static int amacro_depth;

/* the last token of the line that `t` starts on: a newline ends it, and so
 * does the ";" that separates statements on one line */
static Token *asm_line_end(Token *t) {
    Token *e = t;
    while (e->kind != TK_EOF && !e->next->at_bol && !equal_tok(e->next, ";")) {
        e = e->next;
    }
    return e;
}

/* the name of the directive a line starts with, NULL for none: a dot and
 * an identifier that touch */
static char *asm_directive_name(Token *t) {
    if (equal_tok(t, ".") && t->next->kind == TK_IDENT && !t->next->has_space) {
        return t->next->str;
    }
    return NULL;
}

static bool asm_is_directive(Token *t, char *dir) {
    char *d = asm_directive_name(t);
    return d && strcmp(d, dir) == 0;
}

static struct AsmMacro *asm_find_macro(char *name) {
    for (struct AsmMacro *m = amacros; m; m = m->next) {
        if (strcmp(m->name, name) == 0) {
            return m;
        }
    }
    return NULL;
}

/* ".macro name param, param" and the lines up to ".endm"; returns the
 * first token after the .endm line */
static Token *asm_read_macro(Token *t, Token *stop) {
    struct AsmMacro *m = (struct AsmMacro *)xcalloc(1, sizeof(struct AsmMacro));
    if (t->kind != TK_IDENT) {
        asm_error(t, "expected a name after .macro");
    }
    m->name = xstrdup(t->str);
    Token *next = t->next;
    if (next != stop) {
        for (;;) {
            if (next->kind != TK_IDENT) {
                asm_error(next, "expected a parameter name; default values are not supported");
            }
            if (m->nparams == 16) {
                asm_error(next, "a macro has at most 16 parameters");
            }
            m->params[m->nparams++] = xstrdup(next->str);
            next = next->next;
            if (next == stop) {
                break;
            }
            asm_expect(&next, next, ",");
        }
    }
    Token *first = stop;
    Token *cur = first;
    Token *prev_end = NULL;
    for (;;) {
        if (cur->kind == TK_EOF) {
            asm_error(t, strcat2("missing .endm for the macro '", strcat2(m->name, "'")));
        }
        if (asm_is_directive(cur, "endm")) {
            break;
        }
        prev_end = asm_line_end(cur);
        cur = prev_end->next;
    }
    if (asm_is_directive(first, "endm")) {
        m->body = NULL;
        m->body_end = NULL;
    } else {
        m->body = first;
        m->body_end = prev_end;
    }
    m->next = amacros;
    amacros = m;
    return asm_line_end(cur)->next;
}

static void asm_append_token(Token **tail, Token *t) {
    Token *c = copy_token(t);
    c->next = NULL;
    (*tail)->next = c;
    *tail = c;
}

/* a copy of the tokens [first, last]; the first copy takes the spacing of
 * `at`, the place it is put into */
static void asm_copy_tokens(Token **tail, Token *first, Token *last, Token *at) {
    for (Token *t = first; ; t = t->next) {
        asm_append_token(tail, t);
        if (t == first && at) {
            (*tail)->at_bol = at->at_bol;
            (*tail)->has_space = at->has_space;
        }
        if (t == last) {
            break;
        }
    }
}

static void asm_lines(Token *tok);

/* one call of a macro: the arguments are the comma-separated parts of the
 * rest of the line, \param in the body becomes the argument's tokens */
static void asm_expand_macro(struct AsmMacro *m, Token *tok, Token *end) {
    struct AsmArg {
        Token *first, *last;
    } args[16];
    int nargs = 0;
    Token *first = tok->next;
    if (first != end->next) {
        int depth = 0;
        Token *a = first;
        Token *prev = NULL;
        for (Token *t = first; ; t = t->next) {
            if (t->kind == TK_PUNCT && equal_tok(t, "(")) {
                depth++;
            } else if (t->kind == TK_PUNCT && equal_tok(t, ")")) {
                depth--;
            }
            if (t == end || (depth == 0 && equal_tok(t, ","))) {
                if (nargs == 16) {
                    asm_error(t, "too many arguments");
                }
                /* before a comma the argument is empty when it starts at
                 * the comma itself */
                args[nargs].first = (t != end && a == t) ? NULL : a;
                args[nargs].last = t == end ? end : prev;
                nargs++;
                if (t == end) {
                    break;
                }
                a = t->next;
            }
            prev = t;
        }
    }
    if (nargs != m->nparams) {
        asm_error(tok, strcat2("the macro '", strcat2(m->name, strcat2("' takes ",
                             strcat2(i2s((long)m->nparams), " arguments")))));

    }

    Token head;
    head.next = NULL;
    Token *tail = &head;
    if (m->body) {
        for (Token *t = m->body; ; t = t->next) {
            int p = -1;
            if (equal_tok(t, "\\") && !t->next->has_space && t->next->kind == TK_IDENT) {
                for (int i = 0; i < m->nparams; i++) {
                    if (strcmp(t->next->str, m->params[i]) == 0) {
                        p = i;
                    }
                }
                if (p < 0) {
                    asm_error(t->next, strcat2("'", strcat2(t->next->str, "' is not a parameter of this macro")));
                }
            }
            if (p >= 0) {
                if (args[p].first) {
                    asm_copy_tokens(&tail, args[p].first, args[p].last, t);
                }
                t = t->next;
            } else {
                asm_append_token(&tail, t);
            }
            if (t == m->body_end) {
                break;
            }
        }
    }
    asm_append_token(&tail, asm_eof);
    if (++amacro_depth > 64) {
        asm_error(tok, "macros call each other too deeply");
    }
    asm_lines(head.next);
    amacro_depth--;
}

/* ---- statements ---- */

/* the instructions by mnemonic */
static const struct AsmInsn {
    char *name;
    void (*fn)(Token **rest, Token *t, Token *stop, int arg);
    int arg;
} insns[] = {
    {"add", asm_add_sub, 0},          {"adds", asm_add_sub, 2},
    {"sub", asm_add_sub, 1},          {"subs", asm_add_sub, 3},
    {"cmn", asm_add_sub, 6},          {"cmp", asm_add_sub, 7},
    {"and", asm_logical, 0},          {"orr", asm_logical, 1},
    {"eor", asm_logical, 2},          {"ands", asm_logical, 3},
    {"bic", asm_logical, 4},          {"orn", asm_logical, 5},
    {"eon", asm_logical, 6},          {"bics", asm_logical, 7},
    {"tst", asm_logical, 11},
    {"mov", asm_mov, 0},              {"movz", asm_mov_wide, 2},
    {"movn", asm_mov_wide, 0},        {"movk", asm_mov_wide, 3},
    {"ubfm", asm_bitfield_move, 0},   {"sbfm", asm_bitfield_move, 1},
    {"bfm", asm_bitfield_move, 2},
    {"lsl", asm_shift, 0},            {"lsr", asm_shift, 1},
    {"asr", asm_shift, 2},            {"ror", asm_shift, 3},
    {"ubfx", asm_bitfield_extract, 0}, {"sbfx", asm_bitfield_extract, 1},
    /* the extend aliases: the move, the top bit of the field, 32 to widen */
    {"uxtb", asm_extend, 14},         {"uxth", asm_extend, 30},
    {"sxtb", asm_extend, 15},         {"sxth", asm_extend, 31},
    {"uxtw", asm_extend, 62},         {"sxtw", asm_extend, 63},
    {"mvn", asm_unary_op, 0},         {"rev", asm_unary_op, 1},
    {"rev16", asm_unary_op, 2},       {"rev32", asm_unary_op, 3},
    {"clz", asm_unary_op, 4},         {"rbit", asm_unary_op, 5},
    {"csel", asm_conditional, 0},     {"csinc", asm_conditional, 1},
    {"csinv", asm_conditional, 2},    {"csneg", asm_conditional, 3},
    {"cset", asm_conditional, 9},     {"cinc", asm_conditional, 5},
    {"cinv", asm_conditional, 6},     {"cneg", asm_conditional, 7},
    {"mul", asm_multiply, 0},         {"mneg", asm_multiply, 1},
    {"madd", asm_multiply, 2},        {"msub", asm_multiply, 3},
    {"smull", asm_multiply, 4},       {"umull", asm_multiply, 5},
    {"smnegl", asm_multiply, 6},      {"smaddl", asm_multiply, 7},
    {"umaddl", asm_multiply, 8},      {"smsubl", asm_multiply, 9},
    {"umsubl", asm_multiply, 10},     {"smulh", asm_multiply, 11},
    {"umulh", asm_multiply, 12},      {"sdiv", asm_multiply, 13},
    {"udiv", asm_multiply, 14},
    /* loads and stores: size, opc, the data register a load needs, store */
    {"ldr", asm_load_store, 7},       {"str", asm_load_store, 67},
    {"ldrb", asm_load_store, 36},     {"strb", asm_load_store, 96},
    {"ldrh", asm_load_store, 37},     {"strh", asm_load_store, 97},
    {"ldrsb", asm_load_store, 12},    {"ldrsh", asm_load_store, 13},
    {"ldrsw", asm_load_store, 26},
    {"ldur", asm_load_store, 135},    {"stur", asm_load_store, 195},
    {"ldurb", asm_load_store, 164},   {"sturb", asm_load_store, 224},
    {"ldurh", asm_load_store, 165},   {"sturh", asm_load_store, 225},
    {"ldp", asm_load_store_pair, 1},  {"stp", asm_load_store_pair, 0},
    /* the ordered accesses: the instruction, the size (15 for the data
     * register's), the form */
    {"ldxr", asm_ordered, 120},       {"ldaxr", asm_ordered, 121},
    {"stxr", asm_ordered, 250},       {"stlxr", asm_ordered, 251},
    {"ldar", asm_ordered, 124},       {"stlr", asm_ordered, 381},
    {"ldxrb", asm_ordered, 0},        {"ldxrh", asm_ordered, 8},
    {"ldaxrb", asm_ordered, 1},       {"ldaxrh", asm_ordered, 9},
    {"stxrb", asm_ordered, 130},      {"stxrh", asm_ordered, 138},
    {"stlxrb", asm_ordered, 131},     {"stlxrh", asm_ordered, 139},
    {"ldarb", asm_ordered, 4},        {"ldarh", asm_ordered, 12},
    {"stlrb", asm_ordered, 261},      {"stlrh", asm_ordered, 269},
    {"b", asm_branch, 0},             {"bl", asm_branch, 1},
    {"cbz", asm_branch, 2},           {"cbnz", asm_branch, 3},
    {"tbz", asm_branch, 4},           {"tbnz", asm_branch, 5},
    {"adr", asm_address, 0},          {"adrp", asm_address, 1},
    {"br", asm_register_branch, 0},   {"blr", asm_register_branch, 1},
    {"ret", asm_register_branch, 2},  {"eret", asm_register_branch, 3},
    {"drps", asm_register_branch, 4},
    {"msr", asm_msr_mrs, 0},          {"mrs", asm_msr_mrs, 1},
    {"dsb", asm_barrier, 0},          {"dmb", asm_barrier, 1},
    {"isb", asm_barrier, 2},
    /* hints: the op2, and the CRm of the barrier encoding */
    {"nop", asm_hint, 0},             {"yield", asm_hint, 1},
    {"wfe", asm_hint, 2},             {"wfi", asm_hint, 3},
    {"sev", asm_hint, 4},             {"sevl", asm_hint, 5},
    {"esb", asm_hint, 512},           {"csdb", asm_hint, 516},
    {"psb", asm_hint, 513},           {"tsb", asm_hint, 514},
    {"tlbi", asm_sysop, 0},           {"ic", asm_sysop, 1},
    {"dc", asm_sysop, 2},
    {"svc", asm_exception, 0},        {"hvc", asm_exception, 1},
    {"smc", asm_exception, 2},        {"brk", asm_exception, 3},
    {"hlt", asm_exception, 4},
    {NULL, NULL, 0},
};

static void asm_b_cond(Token **rest, Token *t, Token *stop, char *cond) {
    int c = asm_cond(cond);
    if (c < 0) {
        asm_error(t, strcat2("unknown condition '", strcat2(cond, "'")));
    }
    struct AsmVal v;
    asm_expr(rest, t, &v);
    asm_pcrel(0x54000000u | (uint32_t)c, R_AARCH64_CONDBR19, &v, t);
    asm_expect_end(*rest, stop);
}

static void asm_instruction(Token *t, Token *stop) {
    if (t->kind != TK_IDENT) {
        asm_error(t, "expected an instruction");
    }
    char *name = t->str;
    Token *next = t->next;
    if (equal_tok(next, ".") && !next->has_space && !next->at_bol &&
        next->next->kind == TK_IDENT && !next->next->has_space) {
        /* "b.eq" is two spellings of one mnemonic */
        if (strcmp(name, "b") != 0) {
            asm_error(t, strcat2("unknown instruction '", strcat2(name, "'")));
        }
        asm_code();
        asm_b_cond(&next, next->next->next, stop, next->next->str);
        return;
    }
    if (strcmp(name, "psb") == 0 || strcmp(name, "tsb") == 0) {
        /* "psb csync" and "tsb csync" */
        if (!equal_ident(next, "csync")) {
            asm_error(next, strcat2("expected 'csync' after '", strcat2(name, "'")));
        }
        next = next->next;
        asm_code();
        asm_hint(&next, next, stop, name[0] == 'p' ? 513 : 514);
        asm_expect_end(next, stop);
        return;
    }
    for (int i = 0; insns[i].name; i++) {
        if (strcmp(insns[i].name, name) == 0) {
            /* code is marked before the operands are read: the $x comes
             * before the symbols the operands name for the first time */
            asm_code();
            insns[i].fn(&next, next, stop, insns[i].arg);
            asm_expect_end(next, stop);
            return;
        }
    }
    asm_error(t, strcat2("unknown instruction '", strcat2(name, "'")));
}

/* one line: labels, then a directive or an instruction */
static void asm_line(Token *t, Token *end) {
    Token *stop = end->next;
    for (;;) {
        if (t == stop) {
            /* a label can be the whole line */
            break;
        }
        Token *next = t->next;
        if (t->kind == TK_NUM && next != stop && equal_tok(next, ":")) {
            /* "1:", a numeric label */
            if (asm_inline) {
                define_label(asm_inline_define((int)t->val));
            } else {
                anums = (struct AsmNum *)asm_grow(anums, &anums_cap, nanums, sizeof(struct AsmNum));
                anums[nanums].num = (int)t->val;
                anums[nanums].sec = acur;
                anums[nanums].off = asm_pos();
                nanums++;
            }
            t = next->next;
            continue;
        }
        Token *after = t;
        char *name = asm_symbol_name(&after, t, false);
        if (name && after != stop && equal_tok(after, ":")) {
            if (asm_inline) {
                asm_error(t, "a label in inline assembly is numeric: \"1:\"");
            }
            asm_define(name, acur, asm_pos());
            t = after->next;
            continue;
        }
        break;
    }
    if (t == stop) {
        return;
    }
    /* "name = expression" defines a symbol, as .set does */
    Token *after = t;
    char *set = t->kind == TK_IDENT ? asm_symbol_name(&after, t, false) : NULL;
    if (set && after != stop && equal_tok(after, "=")) {
        asm_set_symbol(set, after->next, stop, true);
        return;
    }
    char *dir = asm_directive_name(t);
    if (dir) {
        asm_directive(t->next->next, stop, dir);
        return;
    }
    asm_instruction(t, stop);
}

/* everything, line by line */
static void asm_lines(Token *tok) {
    while (tok->kind != TK_EOF) {
        if (equal_tok(tok, ";")) {
            tok = tok->next;
            continue;
        }
        Token *end = asm_line_end(tok);
        Token *stop = end->next;
        if (!asm_inline && asm_is_directive(tok, "macro")) {
            tok = asm_read_macro(tok->next->next, stop);
            continue;
        }
        struct AsmMacro *m = tok->kind == TK_IDENT && !asm_inline ? asm_find_macro(tok->str) : NULL;
        if (m) {
            asm_expand_macro(m, tok, end);
            tok = stop;
            continue;
        }
        /* the comments, of the line and of the block kind, ended where the
         * file was read: GNU as for AArch64 knows no others, "@" included */
        asm_line(tok, end);
        tok = stop;
    }
}

/* ---- the end of a file ---- */

/* the numeric label that a reference in section `sec` at `off` names: the
 * last one before it for "Nb", the first one after it for "Nf" */
static int64_t asm_num_label(int num, int sec, int64_t off, int dir) {
    bool found = false;
    int64_t best = 0;
    for (int i = 0; i < nanums; i++) {
        if (anums[i].num != num || anums[i].sec != sec) {
            continue;
        }
        if (dir == 'b' ? anums[i].off <= off : anums[i].off > off) {
            if (!found || (dir == 'b' ? anums[i].off > best : anums[i].off < best)) {
                best = anums[i].off;
                found = true;
            }
        }
    }
    if (!found) {
        error_nof(strcat2("numeric label ", strcat2(i2s((long)num), dir == 'b'
                                                                  ? " is not defined above its use"
                                                                  : " is not defined below its use")));
    }
    return best;
}

/* a word of a section with the displacement written in */
static void asm_patch_word(int sec, int64_t off, int form, int64_t delta) {
    uint8_t *p = asecs[sec].data.data + off;
    uint32_t bits;
    if (!asm_disp(form, delta, &bits)) {
        error_nof("a branch or address in the assembly does not reach its target");
    }
    bb_write_le(p, 4, bb_read_le(p, 4) | bits);
}

/* every word that named something gets its value or its relocation: a
 * branch to a place in the same section is written in, a name that
 * another file or the linker settles stays a relocation, and a local
 * symbol in one is replaced by its section and offset, as GNU as does */
static void asm_resolve(void) {
    for (int i = 0; i < narefs; i++) {
        struct AsmRef *r = &arefs[i];
        int64_t value;
        int tsec;
        if (r->sym < 0 && r->lit < 0 && !r->num && r->sym2 < 0) {
            /* "." on its own: the word names the section's own symbol from
             * the start */
            continue;
        }
        if (r->sym2 >= 0) {
            /* "a - b" of two symbols of one file: a constant once both are
             * defined, in one section or both absolute */
            struct AsmSym *a = &asyms[r->sym], *b = &asyms[r->sym2];
            bool a_undef = a->sec == -1 && !a->global, b_undef = b->sec == -1 && !b->global;
            if (a_undef || b_undef) {
                error_nof(strcat2("undefined symbol '", strcat2(a_undef ? a->name : b->name,
                                                                 "' in the assembly")));
            }
            if (a->sec == -1 || b->sec == -1 || (a->sec == -2) != (b->sec == -2) ||
                (a->sec >= 0 && a->sec != b->sec)) {
                error_nof(strcat2("'", strcat2(a->name, strcat2("' and '", strcat2(
                    b->name, "' cannot be subtracted from each other")))));
            }
            uint8_t bytes[8];
            bb_write_le(bytes, 8, (uint64_t)(a->value - b->value + r->addend));
            int size = r->rtype == R_AARCH64_ABS64 ? 8 : r->rtype == R_AARCH64_ABS32 ? 4 : 2;
            memcpy(asecs[r->sec].data.data + r->off, bytes, (size_t)size);
            r->rtype = R_AARCH64_NONE;
            continue;
        }
        if (r->lit >= 0) {
            tsec = alits[r->lit].sec;
            value = alits[r->lit].off;
        } else if (r->num) {
            tsec = r->sec;
            value = asm_num_label(r->num, r->sec, r->off, r->dir);
        } else {
            struct AsmSym *s = &asyms[r->sym];
            if (s->sec == -1) {
                /* defined in another file: the relocation names it, and a
                 * symbol nothing defines is global, as ELF has no local
                 * undefined symbol */
                s->global = true;
                r->ssec = -1;
                continue;
            }
            tsec = s->sec;
            value = s->value + r->addend;
        }
        bool local = r->sym < 0 || !asyms[r->sym].global;
        bool relative = r->rtype == R_AARCH64_JUMP26 || r->rtype == R_AARCH64_CALL26 ||
                        r->rtype == R_AARCH64_CONDBR19 || r->rtype == R_AARCH64_TSTBR14 ||
                        r->rtype == R_AARCH64_ADR_PREL_LO21 || r->rtype == R_AARCH64_LD_PREL_LO19;
        bool absolute = r->rtype == R_AARCH64_ABS64 || r->rtype == R_AARCH64_ABS32 ||
                        r->rtype == R_AARCH64_ABS16;
        bool prel = r->rtype == R_AARCH64_PREL64 || r->rtype == R_AARCH64_PREL32 ||
                    r->rtype == R_AARCH64_PREL16;
        if (prel && tsec == r->sec) {
            /* "symbol - ." inside one section is settled whatever the symbol
             * is called from outside: the distance */
            int bytes_n = r->rtype == R_AARCH64_PREL64 ? 8 : r->rtype == R_AARCH64_PREL32 ? 4 : 2;
            bb_write_le(asecs[r->sec].data.data + r->off, bytes_n, (uint64_t)(value - r->off));
            r->rtype = R_AARCH64_NONE;
            continue;
        }
        if (relative && tsec == r->sec && local) {
            asm_patch_word(r->sec, r->off, asm_form(r->rtype), value - r->off);
            r->rtype = R_AARCH64_NONE;
            continue;
        }
        if (absolute && tsec == -2) {
            uint8_t bytes[8];
            bb_write_le(bytes, 8, (uint64_t)value);
            int size = r->rtype == R_AARCH64_ABS64 ? 8 : r->rtype == R_AARCH64_ABS32 ? 4 : 2;
            memcpy(asecs[r->sec].data.data + r->off, bytes, (size_t)size);
            r->rtype = R_AARCH64_NONE;
            continue;
        }
        if (tsec >= 0 && (r->num || (local && r->sym >= 0))) {
            /* a local symbol or a numeric label in data: the relocation
             * names its section and carries the offset */
            r->ssec = tsec;
            r->addend = value;
            r->sym = -1;
        }
    }
}

/* ---- string tables ---- */

static bool str_ends_with(char *s, char *suffix);

/* a string table as GNU as's: a name that an entry ends with takes the end
 * of that entry, as ".text" takes the end of ".rela.text"; and an entry
 * that ends with a name that comes later gives way to it, so "_start" is
 * written once, at the end of "__bss_start" */
struct StrTab {
    char **strs;        /* the names, in the order they came */
    int *into;          /* the name an entry gave way to; -1 while it stays */
    size_t *offs;       /* where each name begins, once the table is laid out */
    int n, cap;
    struct ByteBuf buf; /* the bytes, once the table is laid out */
};

static void strtab_init(struct StrTab *tab) {
    memset(tab, 0, sizeof(*tab));
    bb_init(&tab->buf);
    bb_put8(&tab->buf, 0);
}

/* the entry of a name: one that ends with it, or a new one at the end */
static int strtab_add(struct StrTab *tab, char *name) {
    for (int i = 0; i < tab->n; i++) {
        if (str_ends_with(tab->strs[i], name)) {
            return i;
        }
    }
    if (tab->n == tab->cap) {
        tab->cap = tab->cap ? tab->cap * 2 : 32;
        tab->strs = (char **)xrealloc(tab->strs, sizeof(char *) * (size_t)tab->cap);
        tab->into = (int *)xrealloc(tab->into, sizeof(int) * (size_t)tab->cap);
        tab->offs = (size_t *)xrealloc(tab->offs, sizeof(size_t) * (size_t)tab->cap);
    }
    int n = tab->n++;
    tab->strs[n] = name;
    tab->into[n] = -1;
    /* the entries the new name ends with give way to it */
    for (int i = 0; i < n; i++) {
        if (str_ends_with(name, tab->strs[i])) {
            tab->into[i] = n;
        }
    }
    return n;
}

/* the bytes of the table: the names that stayed, in the order they came */
static void strtab_finish(struct StrTab *tab) {
    for (int i = 0; i < tab->n; i++) {
        if (tab->into[i] < 0) {
            tab->offs[i] = tab->buf.len;
            bb_put(&tab->buf, (uint8_t *)tab->strs[i], strlen(tab->strs[i]) + 1);
        }
    }
    for (int i = 0; i < tab->n; i++) {
        int j = i;
        while (tab->into[j] >= 0) {
            j = tab->into[j];
        }
        tab->offs[i] = tab->offs[j] + strlen(tab->strs[j]) - strlen(tab->strs[i]);
    }
}

/* where `name` lies: at the entry's end, once the table is laid out */
static size_t strtab_off(struct StrTab *tab, int entry, char *name) {
    return tab->offs[entry] + strlen(tab->strs[entry]) - strlen(name);
}

/* ---- the object file ---- */

/* a symbol the table binds globally: the ones .global named, and the ones
 * nothing defines, which the linker has to find */
static bool asm_is_global(struct AsmSym *s) {
    return s->global || s->sec == -1;
}

/* the size .size gave a symbol, with the symbols it names now known */
static int64_t asm_sym_size(struct AsmSym *s) {
    int64_t v = s->size;
    int parts[2] = {s->size_a, s->size_b};
    for (int i = 0; i < 2; i++) {
        if (parts[i] < 0) {
            continue;
        }
        struct AsmSym *p = &asyms[parts[i]];
        if (p->sec == -1) {
            error_nof(strcat2("the size of '", strcat2(s->name, strcat2("' names the symbol '",
                              strcat2(p->name, "', which nothing defines")))));
        }
        v += (i == 0 ? 1 : -1) * p->value;
    }
    return v;
}

/* laid out as GNU as lays it: the sections in the order they were named,
 * .text, .data and .bss first, each followed by the section of its
 * relocations; then the symbol table, its strings, the relocation
 * sections, the section names and the headers */
static void asm_write_object(char *path) {
    int nrela_secs = 0;
    for (int i = 0; i < nasecs; i++) {
        bool any = false;
        for (int k = 0; k < narefs && !any; k++) {
            any = arefs[k].sec == i && arefs[k].rtype != R_AARCH64_NONE;
        }
        nrela_secs += any;
    }
    int nheaders = 1 + nasecs + nrela_secs + 3;
    int symtab_idx = 1 + nasecs + nrela_secs;
    int strtab_idx = symtab_idx + 1;
    int shstrtab_idx = strtab_idx + 1;

    /* the ELF index of every section and of its relocations (-1 none) */
    int elf_idx[128];
    int rela_idx[128];
    int next_idx = 1;
    for (int i = 0; i < nasecs; i++) {
        elf_idx[i] = next_idx++;
        rela_idx[i] = -1;
        for (int k = 0; k < narefs; k++) {
            if (arefs[k].sec == i && arefs[k].rtype != R_AARCH64_NONE) {
                rela_idx[i] = next_idx++;
                break;
            }
        }
    }

    /* the symbol table: null, the local symbols in the order they were
     * named, then the global ones; .L names are not written */
    int *symtab_order = (int *)xmalloc(sizeof(int) * (size_t)(nasyms + 1));
    int nsyms = 0;
    int *emit_index = (int *)xmalloc(sizeof(int) * (size_t)(nasyms ? nasyms : 1));
    for (int i = 0; i < nasyms; i++) {
        emit_index[i] = -1;
    }
    symtab_order[nsyms++] = -1;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < nasyms; i++) {
            struct AsmSym *s = &asyms[i];
            if ((pass == 0) == asm_is_global(s)) {
                continue;
            }
            if (!s->is_section && !asm_is_global(s) && s->name[0] == '.' && s->name[1] == 'L') {
                continue;
            }
            emit_index[i] = nsyms;
            symtab_order[nsyms++] = i;
        }
    }
    int first_global = 1;
    while (first_global < nsyms && symtab_order[first_global] >= 0 &&
           !asm_is_global(&asyms[symtab_order[first_global]])) {
        first_global++;
    }

    struct ByteBuf symtab, out;
    struct StrTab strtab, shstrtab;
    bb_init(&symtab);
    bb_init(&out);
    strtab_init(&strtab);
    strtab_init(&shstrtab);
    int *name_ent = (int *)xcalloc((size_t)nsyms, sizeof(int));
    for (int n = 0; n < nsyms; n++) {
        int i = symtab_order[n];
        name_ent[n] = i >= 0 && !asyms[i].is_section ? strtab_add(&strtab, asyms[i].name) : -1;
    }
    strtab_finish(&strtab);
    for (int n = 0; n < nsyms; n++) {
        int i = symtab_order[n];
        uint32_t name_off = 0;
        uint16_t shndx = SHN_UNDEF;
        uint64_t value = 0;
        uint64_t value_size = 0;
        uint8_t info = 0;
        if (i >= 0) {
            struct AsmSym *s = &asyms[i];
            if (s->is_section) {
                info = (uint8_t)(STB_LOCAL << 4 | STT_SECTION);
                shndx = (uint16_t)elf_idx[s->sec];
            } else {
                name_off = (uint32_t)strtab_off(&strtab, name_ent[n], s->name);
                info = (uint8_t)((asm_is_global(s) ? STB_GLOBAL : STB_LOCAL) << 4 | s->type);
                if (s->sec == -2) {
                    shndx = SHN_ABS;
                    value = (uint64_t)s->value;
                } else if (s->sec >= 0) {
                    shndx = (uint16_t)elf_idx[s->sec];
                    value = (uint64_t)s->value;
                }
                if (s->has_size) {
                    value_size = (uint64_t)asm_sym_size(s);
                }
            }
        }
        bb_put32(&symtab, name_off);
        bb_put8(&symtab, info);
        bb_put8(&symtab, 0);
        bb_put16(&symtab, shndx);
        bb_put64(&symtab, value);
        bb_put64(&symtab, value_size);
    }

    /* the names of the sections, in the order of the headers: the three
     * tables first, as GNU as names them */
    int *name_of = (int *)xcalloc((size_t)(nheaders + 1), sizeof(int));
    char **name_is = (char **)xcalloc((size_t)(nheaders + 1), sizeof(char *));
    name_of[symtab_idx] = strtab_add(&shstrtab, (char *)".symtab");
    name_is[symtab_idx] = (char *)".symtab";
    name_of[strtab_idx] = strtab_add(&shstrtab, (char *)".strtab");
    name_is[strtab_idx] = (char *)".strtab";
    name_of[shstrtab_idx] = strtab_add(&shstrtab, (char *)".shstrtab");
    name_is[shstrtab_idx] = (char *)".shstrtab";
    for (int i = 0; i < nasecs; i++) {
        if (rela_idx[i] >= 0) {
            name_is[rela_idx[i]] = strcat2((char *)".rela", asecs[i].name);
            name_of[rela_idx[i]] = strtab_add(&shstrtab, name_is[rela_idx[i]]);
        }
        name_is[elf_idx[i]] = asecs[i].name;
        name_of[elf_idx[i]] = strtab_add(&shstrtab, asecs[i].name);
    }
    strtab_finish(&shstrtab);
    size_t *names = (size_t *)xcalloc((size_t)(nheaders + 1), sizeof(size_t));
    for (int i = 0; i < nheaders; i++) {
        names[i] = name_is[i] ? strtab_off(&shstrtab, name_of[i], name_is[i]) : 0;
    }

    /* where everything lies in the file */
    uint64_t offset[128];
    uint64_t size[128];
    uint64_t off = 64;
    for (int i = 0; i < nheaders; i++) {
        offset[i] = 0;
        size[i] = 0;
    }
    for (int i = 0; i < nasecs; i++) {
        int e = elf_idx[i];
        size[e] = asecs[i].data.len;
        /* a section lies in the file as aligned as it is in memory, up to
         * 8 bytes: GNU as aligns no offset further, whatever the section */
        offset[e] = align_up64(off, asecs[i].align < 8 ? (uint64_t)asecs[i].align : 8);
        if (asecs[i].type != SHT_NOBITS) {
            off = offset[e] + size[e];
        }
    }
    off = align_up64(off, 8);
    offset[symtab_idx] = off;
    size[symtab_idx] = symtab.len;
    off += symtab.len;
    offset[strtab_idx] = off;
    size[strtab_idx] = strtab.buf.len;
    off += strtab.buf.len;
    for (int i = 0; i < nasecs; i++) {
        if (rela_idx[i] < 0) {
            continue;
        }
        uint64_t n = 0;
        for (int k = 0; k < narefs; k++) {
            n += arefs[k].sec == i && arefs[k].rtype != R_AARCH64_NONE;
        }
        off = align_up64(off, 8);
        offset[rela_idx[i]] = off;
        size[rela_idx[i]] = n * 24;
        off += n * 24;
    }
    offset[shstrtab_idx] = off;
    size[shstrtab_idx] = shstrtab.buf.len;
    off += shstrtab.buf.len;
    off = align_up64(off, 8);
    uint64_t shoff = off;

    /* the header */
    uint8_t ehdr[64];
    memset(ehdr, 0, sizeof(ehdr));
    ehdr[0] = 0x7F;
    ehdr[1] = 'E';
    ehdr[2] = 'L';
    ehdr[3] = 'F';
    ehdr[4] = ELFCLASS64;
    ehdr[5] = ELFDATA2LSB;
    ehdr[6] = EV_CURRENT;
    bb_write_le(ehdr + 16, 2, ET_REL);
    bb_write_le(ehdr + 18, 2, EM_AARCH64);
    bb_write_le(ehdr + 20, 4, EV_CURRENT);
    bb_write_le(ehdr + 40, 8, shoff);
    bb_write_le(ehdr + 52, 2, 64);
    bb_write_le(ehdr + 58, 2, 64);
    bb_write_le(ehdr + 60, 2, (uint64_t)nheaders);
    bb_write_le(ehdr + 62, 2, (uint64_t)shstrtab_idx);
    bb_put(&out, ehdr, 64);
    for (int i = 0; i < nasecs; i++) {
        if (asecs[i].type != SHT_NOBITS) {
            while (out.len < offset[elf_idx[i]]) {
                bb_put8(&out, 0);
            }
            bb_put(&out, asecs[i].data.data, asecs[i].data.len);
        }
    }
    while (out.len < offset[symtab_idx]) {
        bb_put8(&out, 0);
    }
    bb_put(&out, symtab.data, symtab.len);
    bb_put(&out, strtab.buf.data, strtab.buf.len);
    for (int i = 0; i < nasecs; i++) {
        if (rela_idx[i] < 0) {
            continue;
        }
        while (out.len < offset[rela_idx[i]]) {
            bb_put8(&out, 0);
        }
        for (int k = 0; k < narefs; k++) {
            struct AsmRef *r = &arefs[k];
            if (r->sec != i || r->rtype == R_AARCH64_NONE) {
                continue;
            }
            int sym = r->nullsym ? 0
                     : r->sym >= 0 ? emit_index[r->sym] : emit_index[asecs[r->ssec].sym];
            bb_put64(&out, (uint64_t)r->off);
            bb_put64(&out, ((uint64_t)(uint32_t)sym << 32) | (uint64_t)(uint32_t)r->rtype);
            bb_put64(&out, (uint64_t)r->addend);
        }
    }
    bb_put(&out, shstrtab.buf.data, shstrtab.buf.len);
    while (out.len < shoff) {
        bb_put8(&out, 0);
    }
    for (int i = 0; i < nheaders; i++) {
        uint64_t type = SHT_NULL, flags = 0, align = i == 0 ? 0 : 1, entsize = 0, link = 0, info = 0;
        if (i == symtab_idx) {
            type = SHT_SYMTAB;
            link = (uint64_t)strtab_idx;
            info = (uint64_t)first_global;
            align = 8;
            entsize = 24;
        } else if (i == strtab_idx || i == shstrtab_idx) {
            type = SHT_STRTAB;
        }
        for (int s = 0; s < nasecs; s++) {
            if (elf_idx[s] == i) {
                type = (uint64_t)asecs[s].type;
                flags = asecs[s].flags;
                align = (uint64_t)asecs[s].align;
            } else if (rela_idx[s] == i) {
                type = SHT_RELA;
                flags = 0x40;      /* SHF_INFO_LINK: sh_info names a section */
                link = (uint64_t)symtab_idx;
                info = (uint64_t)elf_idx[s];
                align = 8;
                entsize = 24;
            }
        }
        bb_put32(&out, (uint32_t)names[i]);
        bb_put32(&out, (uint32_t)type);
        bb_put64(&out, flags);
        bb_put64(&out, 0);
        bb_put64(&out, offset[i]);
        bb_put64(&out, size[i]);
        bb_put32(&out, (uint32_t)link);
        bb_put32(&out, (uint32_t)info);
        bb_put64(&out, align);
        bb_put64(&out, entsize);
    }

    int fd = open_output(path, 0644);
    if (fd < 0) {
        error_nof(strcat2("cannot create '", strcat2(path, "'")));
    }
    ssize_t wn = write(fd, out.data, out.len);
    if (wn != (ssize_t)out.len) {
        close(fd);
        error_nof("write failed");
    }
    close(fd);
}

/* a .S file: through the preprocessor, as GNU as gets it from gcc, then
 * through the assembler */
static void assemble_unit(char *src_path, char *obj_path) {
    nasecs = nasyms = narefs = nalits = nanums = nlazy = 0;
    npool_order = 0;
    amacros = NULL;
    amacro_depth = 0;
    asm_inline = false;
    acur = 0;

    memset(macro_tab, 0, sizeof(macro_tab));
    n_once_files = 0;
    incl_depth = 0;
    enter_scope();
    seed_builtin_macros();
    for (int i = 0; i < n_cmdline_defs; i++) {
        add_cmdline_macro(cmdline_defs[i]);
    }
    /* a header included from assembly can tell where it is included */
    struct Macro *assembler = (struct Macro *)xcalloc(1, sizeof(struct Macro));
    assembler->name = xstrdup((char *)"__ASSEMBLER__");
    Token *one = (Token *)xcalloc(1, sizeof(Token));
    one->kind = TK_NUM;
    one->val = 1;
    assembler->body = one;
    add_macro(assembler);

    lex_asm = true;
    Token *root = tokenize(src_path);
    lex_asm = false;
    root = preprocess(root);
    for (asm_eof = root; asm_eof->kind != TK_EOF; asm_eof = asm_eof->next) {
    }

    /* GNU as begins every object with these three sections */
    asm_new_section((char *)".text", SHF_ALLOC | SHF_EXECINSTR, SHT_PROGBITS);
    asm_new_section((char *)".data", SHF_ALLOC | SHF_WRITE, SHT_PROGBITS);
    asm_new_section((char *)".bss", SHF_ALLOC | SHF_WRITE, SHT_NOBITS);

    asm_lines(root);
    /* the pools still open go behind their sections' contents, in the order
     * GNU as empties them: the section that began its pool last comes first */
    for (int o = npool_order - 1; o >= 0; o--) {
        for (int i = 0; i < nasecs; i++) {
            if (asecs[i].pool_order == o) {
                asm_pool_dump(i);
            }
        }
    }
    asm_lazy_flush();
    asm_resolve();
    asm_write_object(obj_path);
    leave_scope();
}

/* ================= inline assembly =================
 *
 * An __asm__ statement is assembled where the function's code has got to,
 * by the encoder of .S files with asm_inline set: its words go to the
 * function's code, its numeric labels are labels of the function, and a
 * branch between them is completed with the function's other jumps. */

/* the registers of the operands, outputs first, then inputs.  No value of
 * the function is in a register where a statement begins, so all of these
 * are free, and the operands are all the assembly may touch: x29, x30 and
 * sp keep the frame */
static const int asm_op_regs[ASM_MAX_OPS] = {R_X0, R_X1, R_X2, R_X8, R_X9, R_X10, R_X16, R_X17};

/* every "1f" of the statement found its "1:" by the end of it */
static void asm_forward_labels_ok(Node *node) {
    for (int i = 0; i < nalabfwd; i++) {
        char *name = asm_inline_label_name(alabfwd[i].num, alabfwd[i].count);
        bool found = false;
        for (int l = 0; l < nlabels && !found; l++) {
            found = strcmp(label_names[l], name) == 0;
        }
        if (!found) {
            error_tok(node->tok, strcat2("numeric label ", strcat2(i2s((long)alabfwd[i].num),
                                                              " is not defined below its use")));
        }
    }
}

static void gen_asm(Node *node) {
    Node *ops[ASM_MAX_OPS];
    int nops = 0;
    for (Node *op = node->lhs; op; op = op->next) {
        ops[nops++] = op;
    }
    for (Node *op = node->rhs; op; op = op->next) {
        ops[nops++] = op;
    }

    /* what the assembly reads: each value onto the stack as it is made, so
     * that making the next cannot touch a register already dealt, then into
     * the registers of the operands, the last operand first */
    for (int i = 0; i < nops; i++) {
        if (ops[i]->val & ASMOP_IN) {
            int t = take_scratch(-1);
            gen_expr_r(ops[i]->lhs, t, true);
            e_push_xreg(t);
            give_scratch();
        }
    }
    for (int i = nops - 1; i >= 0; i--) {
        if (ops[i]->val & ASMOP_IN) {
            e_pop(asm_op_regs[i]);
        }
    }

    /* the template with the names of the registers in place of "%2" and
     * "%w2", and "%" for "%%" */
    struct ByteBuf b;
    bb_init(&b);
    char *p = node->asm_text;
    while (*p) {
        if (*p != '%') {
            bb_put8(&b, (uint8_t)*p++);
            continue;
        }
        p++;
        char *name;
        if (*p == '%') {
            name = (char *)"%";
            p++;
        } else {
            bool w = *p == 'w';
            p += w;
            if (!is_digit(*p)) {
                error_tok(node->tok, "after '%' in the assembly comes an operand's number, "
                                     "as in \"%2\" or \"%w2\", or another '%'");
            }
            int n = 0;
            do {
                n = n * 10 + (*p - '0');
                p++;
            } while (is_digit(*p));
            if (n >= nops) {
                error_tok(node->tok, strcat2("the assembly names operand ", strcat2(i2s((long)n),
                                   nops ? ", and the statement has fewer" : ", and the statement has none")));
            }
            name = strcat2(w ? (char *)"w" : (char *)"x", i2s((long)asm_op_regs[n]));
        }
        bb_put(&b, name, strlen(name));
    }
    bb_put8(&b, 0);

    /* the tokens of the assembly, placed at the statement for errors'
     * sake; the assembler reads ";" as it reads a newline */
    lex_asm = true;
    Token *toks = tokenize_file(node->tok->file, (char *)b.data);
    lex_asm = false;
    Token *eof;
    for (Token *t = toks; ; t = t->next) {
        t->line += node->tok->line - 1;
        if (t->kind == TK_EOF) {
            eof = t;
            break;
        }
    }

    asm_stmt_id++;
    nalabdefs = nalabfwd = 0;
    asm_eof = eof;
    asm_inline = true;
    asm_lines(toks);
    asm_inline = false;
    asm_forward_labels_ok(node);

    /* what the assembly wrote goes back to its operands: the registers
     * onto the stack first, since the places are made in registers too */
    for (int i = 0; i < nops; i++) {
        if (ops[i]->val & ASMOP_OUT) {
            e_push_xreg(asm_op_regs[i]);
        }
    }
    for (int i = nops - 1; i >= 0; i--) {
        if (ops[i]->val & ASMOP_OUT) {
            int t = take_scratch(-1);
            e_pop(t);
            store_to(ops[i]->lhs, t);
            give_scratch();
        }
    }
}

/* ================= driver ================= */


static void add_cmdline_macro(char *def) {
    char *eq = strchr(def, '=');
    char *name;
    char *valtext;
    if (eq) {
        size_t nlen = (size_t)(eq - def);
        name = xstrndup(def, nlen);
        valtext = eq + 1;
    } else {
        name = xstrdup(def);
        valtext = (char *)"1";
    }
    struct Macro *m = (struct Macro *)xcalloc(1, sizeof(struct Macro));
    m->name = name;
    Token body;
    memset(&body, 0, sizeof(body));
    body.kind = TK_NUM;
    body.val = atoi(valtext);
    Token *cp = copy_token(&body);
    cp->str = xstrdup(valtext);
    cp->file = (char *)"<command-line>";
    cp->line = 0;
    /* store as number token with textual spelling */
    cp->loc = xstrdup(valtext);
    cp->slen = (int)strlen(valtext);
    m->body = cp;
    undef_macro(m->name);
    add_macro(m);
}

static bool str_ends_with(char *s, char *suffix) {
    size_t ls = strlen(s);
    size_t lf = strlen(suffix);
    return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

static bool file_exists(char *path) {
    char *c = read_file(path);
    if (!c) {
        return false;
    }
    free(c);
    return true;
}

/* a number of the command line, hex with a 0x before it or decimal */
static bool parse_uint(const char *s, uint64_t *out) {
    uint64_t v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (!*s) {
            return false;
        }
        for (; *s; s++) {
            int d = *s >= '0' && *s <= '9' ? *s - '0'
                    : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10
                    : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : -1;
            if (d < 0 || v > ~0ULL >> 4) {
                return false;
            }
            v = v * 16 + (uint64_t)d;
        }
    } else {
        if (!*s) {
            return false;
        }
        for (; *s; s++) {
            if (*s < '0' || *s > '9' || v > (~0ULL - (uint64_t)(*s - '0')) / 10) {
                return false;
            }
            v = v * 10 + (uint64_t)(*s - '0');
        }
    }
    *out = v;
    return true;
}

int main(int argc, char **argv) {
    const char *out_path = "a.out";
    bool compile_only = false;
    bool nostdlib = false;
    char *inputs[64];
    int ninputs = 0;

    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (strcmp(a, "-c") == 0) {
            compile_only = true;
        } else if (strcmp(a, "-nostdlib") == 0) {
            nostdlib = true;
        } else if (strcmp(a, "-kernel") == 0) {
            /* the kernel is linked for being loaded at this physical address,
             * on a page of its own and inside the 4 GiB it maps */
            ld_kernel = true;
            if (i + 1 >= argc || !parse_uint(argv[i + 1], &ld_kernel_base) ||
                (ld_kernel_base & 0xFFF) || ld_kernel_base > 0xFFFFFFFFULL) {
                dprintf(STDERR_FILENO, "mcc: -kernel takes the page-aligned physical address the kernel is loaded at, below 4 GiB, as 0x40200000\n");
                return 1;
            }
            i++;
        } else if (strcmp(a, "-o") == 0 && i + 1 < argc) {
            out_path = argv[++i];
        } else if (strncmp(a, "-I", 2) == 0) {
            if (a[2]) {
                add_inc_dir(xstrdup(a + 2));
            } else if (i + 1 < argc) {
                add_inc_dir(xstrdup(argv[++i]));
            }
        } else if (strncmp(a, "-D", 2) == 0) {
            if (a[2]) {
                record_cmdline_macro(a + 2);
            } else if (i + 1 < argc) {
                record_cmdline_macro(argv[++i]);
            }
        } else if (a[0] == '-' && a[1] != '\0') {
            dprintf(STDERR_FILENO, "mcc: unknown option '%s'\n", a);
            return 1;
        } else {
            if (ninputs >= 64) {
                error_nof("too many input files");
            }
            inputs[ninputs++] = a;
        }
    }
    if (ninputs == 0) {
        dprintf(STDERR_FILENO, "usage: mcc [-c] [-o out] [-Idir] [-Ddef] <input.c|input.S|input.o>...\n");
        dprintf(STDERR_FILENO, "       mcc -kernel 0x40200000 -o malix.elf <object.o>...   (and malix.img, malix.map)\n");
        return 1;
    }
    if (compile_only && (ninputs > 1 || ld_kernel)) {
        dprintf(STDERR_FILENO, "mcc: -c with -o takes one input file\n");
        return 1;
    }
    if (compile_only) {
        char *in = inputs[0];
        size_t len = strlen(in);
        if (!(len > 2 && in[len - 2] == '.' && (in[len - 1] == 'c' || in[len - 1] == 'S'))) {
            dprintf(STDERR_FILENO, "mcc: -c compiles a .c or a .S file, not '%s'\n", in);
            return 1;
        }
    }

    /* default include search dirs (after -I dirs): the headers of the tree
     * an image carries in /src on Malix, and the repository's on a host */
    add_inc_dir((char *)"/src/include");
    add_inc_dir((char *)"/usr/include");
    add_inc_dir((char *)"include");

    char *objs[80];
    int nobjs = 0;
    char *first_src = NULL;

    for (int i = 0; i < ninputs; i++) {
        char *in = inputs[i];
        size_t len = strlen(in);
        bool is_c = len > 2 && in[len - 2] == '.' && in[len - 1] == 'c';
        bool is_s = len > 2 && in[len - 2] == '.' && in[len - 1] == 'S';
        if (is_c || is_s) {
            if (!first_src) {
                first_src = in;
            }
            /* one temporary object per source, next to the output */
            char *tmp;
            if (compile_only) {
                tmp = xstrdup((char *)out_path);
            } else {
                tmp = strcat2(strcat2((char *)out_path, i2s(i)), ".tmpobj");
            }
            if (is_c) {
                compile_unit(in, tmp);
            } else {
                assemble_unit(in, tmp);
            }
            if (!compile_only) {
                objs[nobjs++] = tmp;
            }
        } else {
            objs[nobjs++] = in;
        }
    }

    if (compile_only) {
        printf("[mcc] compiled %s -> %s\n", first_src ? first_src : inputs[0],
               out_path);
        return 0;
    }

    /* the runtime objects, unless the kernel is being linked: it has all
     * of its own.  On a host they are the image's, built as the image
     * builds them; on Malix they are in /lib/mcc */
    static const char *const rt_dirs[] = {
        "build/rootfs/lib/mcc", "/lib/mcc", NULL
    };
    bool have_rt = nostdlib || ld_kernel;
    for (int d = 0; rt_dirs[d] && !have_rt; d++) {
        char p2[128];
        strcpy(p2, rt_dirs[d]);
        strcat(p2, "/crt0.o");
        if (file_exists(p2)) {
            have_rt = true;
            static const char *const rts[] = { "crt0.o", "syscall.o", "ulibc.o" };
            for (int k = 0; k < 3; k++) {
                strcpy(p2, rt_dirs[d]);
                strcat(p2, "/");
                strcat(p2, rts[k]);
                objs[nobjs++] = xstrdup(p2);
            }
            break;
        }
    }
    if (!have_rt) {
        error_nof("runtime objects not found (crt0.o/syscall.o/ulibc.o)");
    }

    if (ld_kernel) {
        link_kernel(objs, nobjs, (char *)out_path);
    } else {
        link_objects(objs, nobjs, (char *)out_path);
    }

    /* remove temp objects (deterministic order) */
    for (int i = 0; i < nobjs; i++) {
        if (str_ends_with(objs[i], ".tmpobj")) {
            unlink(objs[i]);
        }
    }

    if (ld_kernel) {
        printf("[mcc] linked %s -> %s, %s, %s\n", first_src ? first_src : inputs[0],
               out_path, ld_kernel_sibling((char *)out_path, (char *)".img"),
               ld_kernel_sibling((char *)out_path, (char *)".map"));
    } else {
        printf("[mcc] compiled %s -> %s\n", first_src ? first_src : inputs[0],
               out_path);
    }
    return 0;
}
