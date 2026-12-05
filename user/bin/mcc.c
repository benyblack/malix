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
#define R_AARCH64_ABS64             257
#define R_AARCH64_GLOB_DAT          1025
#define R_AARCH64_PREL32            261
#define R_AARCH64_ADR_PREL_PG_HI21  274
#define R_AARCH64_ADR_PREL_PG_HI21_NC_ 275
#define R_AARCH64_ADD_ABS_LO12_NC   277
#define R_AARCH64_LDST8_ABS_LO12_NC 278
#define R_AARCH64_LDST16_ABS_LO12_NC 284
#define R_AARCH64_LDST32_ABS_LO12_NC 285
#define R_AARCH64_LDST64_ABS_LO12_NC 286
#define R_AARCH64_LDST128_ABS_LO12_NC 299
#define R_AARCH64_JUMP26            282
#define R_AARCH64_CALL26            283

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

static Type ty_void_val    = { TY_VOID,  0, 1, false, NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };
static Type ty_bool_val    = { TY_BOOL,  1, 1, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };
static Type ty_char_val    = { TY_CHAR,  1, 1, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };
static Type ty_schar_val   = { TY_CHAR,  1, 1, false, NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };
static Type ty_uchar_val   = { TY_CHAR,  1, 1, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };
static Type ty_short_val   = { TY_SHORT, 2, 2, false, NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };
static Type ty_ushort_val  = { TY_SHORT, 2, 2, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };
static Type ty_int_val     = { TY_INT,   4, 4, false, NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };
static Type ty_uint_val    = { TY_INT,   4, 4, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };
static Type ty_long_val    = { TY_LONG,  8, 8, false, NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };
static Type ty_ulong_val   = { TY_LONG,  8, 8, true,  NULL, -1, NULL, false, NULL, NULL, NULL, 0, false, false };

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
    Obj *ret_buf;      /* call: local the callee fills a returned struct into */
};

/* sections */
enum GSection { SEC_DATA = 0, SEC_BSS, SEC_RODATA, SEC_TEXT };

struct Obj {
    char *name;
    Type *ty;
    bool is_local;
    int  offset;          /* local: positive, addressed as [x29 - offset] */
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

static Obj *create_lvar(char *name, Type *ty) {
    Obj *v = new_var(name, ty, true);
    /* locals live at [x29 + offset]; offsets start above the saved fp/lr */
    locals_total = align_to(locals_total, ty->align ? ty->align : 1);
    v->offset = locals_total;
    locals_total += ty->size;
    if ((ty->kind == TY_STRUCT || ty->kind == TY_UNION) && ty->size < 8) {
        /* a struct parameter is filled in through a pointer kept in its slot */
        locals_total += 8 - ty->size;
    }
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

    if (user) {
        return user;
    }
    if (nvoid) {
        return ty_void;
    }
    if (nbool) {
        return ty_bool;
    }
    if (nchar) {
        if (nunsigned) {
            return ty_uchar;
        }
        return nsigned ? ty_schar : ty_char;
    }
    if (nshort) {
        return nunsigned ? ty_ushort : ty_short;
    }
    if (nlong) {
        return nunsigned ? ty_ulong : ty_long;
    }
    if (nunsigned) {
        return ty_uint;
    }
    return ty_int;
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
        while (is_keyword(*rest, "const") || is_keyword(*rest, "volatile") ||
               is_keyword(*rest, "restrict") || is_keyword(*rest, "__restrict") ||
               is_keyword(*rest, "__restrict__")) {
            *rest = (*rest)->next;
        }
        ty = pointer_to(ty);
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

    if (ty->kind == TY_STRUCT || ty->kind == TY_UNION) {
        if (equal_tok(t, "{")) {
            struct_initializer1(rest, t, init, ty, desg);
            return;
        }
        /* struct copy from an expression: recorded as expr, codegen copies */
        init->expr = assign(rest, t);
        return;
    }

    /* scalar */
    if (equal_tok(t, "{")) {
        Token *t2 = t->next;
        if (!equal_tok(t2, "}")) {
            init->expr = assign(&t2, t2);
            if (equal_tok(t2, ",")) {
                t2 = t2->next;
            }
        }
        expect_tok(&t2, "}");
        *rest = t2;
        return;
    }
    init->expr = assign(rest, t);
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
            if (ty->is_varargs) {
                /* the unnamed arguments arrive in x0..x7: their slots, 8
                 * bytes each, sit at the top of the frame for va_arg */
                fn->va_area_off = align_to(locals_total, 8);
                locals_total = fn->va_area_off + 64;
            }
            cur_fn->frame_size = align_to(locals_total, 16);
            if (cur_fn->frame_size < 16) {
                cur_fn->frame_size = 16;
            }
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
        if (!is_scalar(lhs->ty) && lhs->ty->kind != TY_STRUCT &&
            lhs->ty->kind != TY_UNION) {
            error_tok(t, "invalid assignment target");
        }
        if (lhs->ty->kind != TY_STRUCT && lhs->ty->kind != TY_UNION) {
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
            if (!is_scalar(target) && target->kind != TY_STRUCT &&
                target->kind != TY_UNION) {
                error_tok(arg->tok, "unsupported parameter type");
            }
            if (target->kind == TY_STRUCT || target->kind == TY_UNION) {
                arg = struct_arg_copy(arg);
            } else {
                arg = new_cast(arg, target);
            }
        } else {
            /* variadic / unprototyped: default argument promotions */
            if (arg->ty->kind == TY_STRUCT || arg->ty->kind == TY_UNION) {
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
        /* implicit function declaration: name followed by '(' */
        if (equal_tok(t->next, "(")) {
            Type *fty = func_type(ty_int);
            Obj *fn = create_func(t->str, fty);
            fn->is_extern_proto = true;
            Node *n = new_node(ND_VAR, t);
            n->var = fn;
            n->ty = fn->ty;
            *rest = t->next;
            return n;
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

/* label check: IDENT ':' (but not "default:") */
static bool is_label(Token *t) {
    return t->kind == TK_IDENT && t->next && equal_tok(t->next, ":") &&
           !equal_ident(t, "default");
}

static Node *stmt(Token **rest, Token *t) {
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
        if (ret->kind != TY_STRUCT && ret->kind != TY_UNION &&
            ret->kind != TY_VOID) {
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

/* registers used: x0 (value), x1/x2 (operands), x8 (address), x9/x10/x16/x17
 * (scratch). Everything else is untouched; callee-saved x19+ never used. */

#define R_X0 0
#define R_X1 1
#define R_X2 2
#define R_X8 8
#define R_X9 9
#define R_X10 10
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

struct JumpFix {
    int  insn_idx;
    char *label;
    bool conditional;
    int  cond_code;   /* for conditional branches */
    bool invert;      /* invert the condition */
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

static int cur_push_depth;
static int max_push_depth;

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
    jfix_len++;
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

static void e_add_imm(int rd, int rn, int64_t imm) {
    /* 64-bit add immediate; large immediates go through x17 */
    if (imm >= 0 && imm <= 4095) {
        emit(0x91000000u | ((uint32_t)imm << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
    } else {
        /* movz/movk x17, imm; add rd, rn, x17 */
        uint64_t u = (uint64_t)imm;
        int emitted = 0;
        for (int g = 0; g < 4; g++) {
            uint32_t part = (uint32_t)((u >> (16 * g)) & 0xFFFFu);
            if (g == 0) {
                emit(0xD2800000u | ((uint32_t)g << 21) | (part << 5) | (uint32_t)R_X17);
                emitted = 1;
            } else if (part != 0) {
                emit(0xF2800000u | ((uint32_t)g << 21) | (part << 5) | (uint32_t)R_X17);
            }
        }
        if (!emitted) {
            emit(0xD2800000u | (0u << 5) | (uint32_t)R_X17);
        }
        e_add_reg(rd, rn, R_X17);
    }
}

static void e_sub_imm(int rd, int rn, int64_t imm) {
    if (imm >= 0 && imm <= 4095) {
        emit(0xD1000000u | ((uint32_t)imm << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
    } else {
        uint64_t u = (uint64_t)imm;
        for (int g = 0; g < 4; g++) {
            uint32_t part = (uint32_t)((u >> (16 * g)) & 0xFFFFu);
            if (g == 0) {
                emit(0xD2800000u | ((uint32_t)g << 21) | (part << 5) | (uint32_t)R_X17);
            } else if (part != 0) {
                emit(0xF2800000u | ((uint32_t)g << 21) | (part << 5) | (uint32_t)R_X17);
            }
        }
        e_sub_reg(rd, rn, R_X17);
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

static void e_load_imm(int rd, int64_t v) {
    uint64_t u = (uint64_t)v;
    bool first = true;
    for (int g = 0; g < 4; g++) {
        uint32_t part = (uint32_t)((u >> (16 * g)) & 0xFFFFu);
        if (first) {
            emit(0xD2800000u | ((uint32_t)g << 21) | (part << 5) | (uint32_t)rd);
            first = false;
        } else if (part != 0) {
            emit(0xF2800000u | ((uint32_t)g << 21) | (part << 5) | (uint32_t)rd);
        }
    }
    if (first) {
        /* all groups zero (v == 0) */
        emit(0xD2800000u | (0u << 5) | (uint32_t)rd);
    }
}

/* unsigned-offset load/store; imm is the BYTE offset (already scaled) */
static void e_ldr_uimm(int rt, int rn, int64_t byte_off, uint32_t base) {
    int64_t scaled = byte_off;
    emit(base | ((uint32_t)scaled << 10) | ((uint32_t)rn << 5) | (uint32_t)rt);
}

static void e_push_x0(void) {
    /* str x0, [sp, #-16]! */
    emit(0xF8000C00u | ((uint32_t)(-16 & 0x1FF) << 12) | ((uint32_t)R_SP << 5) | 0u);
    cur_push_depth++;
    if (cur_push_depth > max_push_depth) {
        max_push_depth = cur_push_depth;
    }
}

static void e_pop(int reg) {
    /* ldr Xreg, [sp], #16 */
    emit(0xF8400400u | ((uint32_t)16 << 12) | ((uint32_t)R_SP << 5) | (uint32_t)reg);
    cur_push_depth--;
}

/* load/store value of type ty between x-reg `reg` and address in `addr` */
static void gen_load(Type *ty, int addr, int reg) {
    switch (ty->kind) {
    case TY_BOOL:
    case TY_CHAR:
        if (ty->is_unsigned || ty->kind == TY_BOOL) {
            e_ldr_uimm(reg, addr, 0, 0x39400000u); /* ldrb Wreg */
        } else {
            e_ldr_uimm(reg, addr, 0, 0x39800000u); /* ldrsb Xreg */
        }
        break;
    case TY_SHORT:
        if (ty->is_unsigned) {
            e_ldr_uimm(reg, addr, 0, 0x79400000u); /* ldrh Wreg */
        } else {
            e_ldr_uimm(reg, addr, 0, 0x79800000u); /* ldrsh Xreg */
        }
        break;
    case TY_INT:
    case TY_ENUM:
        if (ty->is_unsigned) {
            e_ldr_uimm(reg, addr, 0, 0xB9400000u); /* ldr Wreg */
        } else {
            e_ldr_uimm(reg, addr, 0, 0xB9800000u); /* ldrsw Xreg */
        }
        break;
    default: /* long, ptr */
        e_ldr_uimm(reg, addr, 0, 0xF9400000u); /* ldr Xreg */
        break;
    }
}

static void gen_store(Type *ty, int addr, int reg) {
    switch (ty->kind) {
    case TY_BOOL:
    case TY_CHAR:
        e_ldr_uimm(reg, addr, 0, 0x39000000u); /* strb Wreg */
        break;
    case TY_SHORT:
        e_ldr_uimm(reg, addr, 0, 0x79000000u); /* strh Wreg */
        break;
    case TY_INT:
    case TY_ENUM:
        e_ldr_uimm(reg, addr, 0, 0xB9000000u); /* str Wreg */
        break;
    default:
        e_ldr_uimm(reg, addr, 0, 0xF9000000u); /* str Xreg */
        break;
    }
}

/* canonicalize x0 according to the type (narrow types re-extended) */
static void gen_canon(Type *ty) {
    if (!is_integer(ty)) {
        return;
    }
    if (ty->size == 1) {
        if (ty->is_unsigned || ty->kind == TY_BOOL) {
            emit(0x53001C00u); /* uxtb w0, w0 */
        } else {
            emit(0x93401C00u); /* sxtb x0, w0 */
        }
    } else if (ty->size == 2) {
        if (ty->is_unsigned) {
            emit(0x53003C00u); /* uxth w0, w0 */
        } else {
            emit(0x93403C00u); /* sxth x0, w0 */
        }
    } else if (ty->size == 4) {
        if (ty->is_unsigned) {
            emit(0x2A0003E0u); /* mov w0, w0 (zero-extend) */
        } else {
            emit(0x93407C00u); /* sxtw x0, w0 */
        }
    }
}

/* forward */
static void gen_expr(Node *node);
static void gen_stmt(Node *node);
static void gen_expr_top(Node *node);

/* --- address generation: result in x0 --- */

static void gen_addr(Node *node) {
    switch (node->kind) {
    case ND_VAR: {
        Obj *var = node->var;
        if (var->is_local) {
            e_add_imm(R_X0, R_X29, (int64_t)var->offset);
        } else {
            int i = emit(0x90000000u | ((uint32_t)R_X0)); /* adrp x0, sym */
            add_fixup(i, FX_ADRPG, var, 0, R_AARCH64_ADR_PREL_PG_HI21_NC_);
            i = emit(0x91000000u | ((uint32_t)R_X0 << 5) | (uint32_t)R_X0);
            add_fixup(i, FX_LO12_ADD, var, 0, R_AARCH64_ADD_ABS_LO12_NC);
        }
        return;
    }
    case ND_DEREF:
        gen_expr(node->lhs);
        return;
    case ND_MEMBER:
        gen_addr(node->lhs);
        if (node->member->offset > 0) {
            e_add_imm(R_X0, R_X0, (int64_t)node->member->offset);
        }
        return;
    case ND_COMMA:
        gen_expr(node->lhs);
        gen_addr(node->rhs);
        return;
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
        gen_addr(node->lhs);
        return;
    case ND_CAST:
        gen_addr(node->lhs);
        return;
    case ND_COND: {
        /* ?: of lvalues (rare) */
        char *lelse = uniq_label((char *)".L.celse.");
        char *lend = uniq_label((char *)".L.cend.");
        gen_expr(node->cond);
        emit(0xF100001Fu); /* cmp x0, #0 */
        branch_to(lelse, true, 0, false); /* b.eq */
        gen_addr(node->then_s);
        branch_to(lend, false, 0, false);
        define_label(lelse);
        gen_addr(node->els);
        define_label(lend);
        return;
    }
    default:
        error_tok(node->tok, "not an lvalue");
    }
}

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

/* struct block copy: src address in x0, dst address in x1; dst addr in x0.
 * Copies 8-byte words while possible, then bytes for the remainder. */
static void gen_struct_copy(int64_t size) {
    e_mov_reg(R_X9, R_X0);  /* src */
    e_mov_reg(R_X10, R_X1); /* dst */
    if (size == 0) {
        return;
    }
    int64_t words = size / 8;
    int64_t rem = size % 8;
    if (words > 0) {
        e_load_imm(R_X17, words);
        char *loop = uniq_label((char *)".L.mcpyw.");
        char *done = uniq_label((char *)".L.mcpywdone.");
        define_label(loop);
        emit(0xF100023Fu); /* cmp x17, #0 */
        branch_to(done, true, 0, false); /* b.eq */
        emit(0xF9400000u | ((uint32_t)R_X9 << 5) | (uint32_t)R_X2); /* ldr x2,[x9] */
        emit(0xF9000000u | ((uint32_t)R_X10 << 5) | (uint32_t)R_X2); /* str x2,[x10] */
        e_add_imm(R_X9, R_X9, 8);
        e_add_imm(R_X10, R_X10, 8);
        e_sub_imm(R_X17, R_X17, 1);
        branch_to(loop, false, 0, false);
        define_label(done);
    }
    if (rem > 0) {
        e_load_imm(R_X17, rem);
        char *loop = uniq_label((char *)".L.mcpyb.");
        char *done = uniq_label((char *)".L.mcpybdone.");
        define_label(loop);
        emit(0xF100023Fu); /* cmp x17, #0 */
        branch_to(done, true, 0, false); /* b.eq */
        emit(0x39400000u | ((uint32_t)R_X9 << 5) | (uint32_t)R_X2); /* ldrb w2,[x9] */
        emit(0x39000000u | ((uint32_t)R_X10 << 5) | (uint32_t)R_X2); /* strb w2,[x10] */
        e_add_imm(R_X9, R_X9, 1);
        e_add_imm(R_X10, R_X10, 1);
        e_sub_imm(R_X17, R_X17, 1);
        branch_to(loop, false, 0, false);
        define_label(done);
    }
    /* the destination, where the loops left off minus its size: the value
     * of a struct assignment (p3 = p2 = p1) */
    e_sub_imm(R_X0, R_X10, size);
}

static void gen_expr(Node *node) {
    switch (node->kind) {
    case ND_NUM:
        e_load_imm(R_X0, node->val);
        gen_canon(node->ty);
        return;
    case ND_VAR: {
        if (node->var->ty->kind == TY_ARRAY || node->var->ty->kind == TY_FUNC ||
            node->var->ty->kind == TY_STRUCT || node->var->ty->kind == TY_UNION) {
            gen_addr(node);
            return;
        }
        gen_addr(node);
        gen_load(node->ty, R_X0, R_X0);
        return;
    }
    case ND_MEMBER:
        if (node->member->ty->kind == TY_ARRAY || node->member->ty->kind == TY_STRUCT ||
            node->member->ty->kind == TY_UNION) {
            gen_addr(node);
            return;
        }
        gen_addr(node);
        gen_load(node->ty, R_X0, R_X0);
        return;
    case ND_DEREF:
        if (node->ty->kind == TY_ARRAY || node->ty->kind == TY_STRUCT ||
            node->ty->kind == TY_UNION || node->ty->kind == TY_FUNC) {
            gen_expr(node->lhs);
            return;
        }
        gen_expr(node->lhs);
        gen_load(node->ty, R_X0, R_X0);
        return;
    case ND_CAST: {
        gen_expr(node->lhs);
        if (node->ty->kind == TY_BOOL) {
            /* cast-to-bool: x0 = (x0 != 0), value-preserving for all scalars */
            emit(0xF100001Fu); /* cmp x0, #0 */
            /* cset x0, ne == csinc x0, xzr, xzr, eq */
            emit(0x9A9F07E0u | ((uint32_t)((1 ^ 1) & 0xF) << 12));
            return;
        }
        gen_canon(node->ty);
        return;
    }
    case ND_ADDR:
        gen_addr(node->lhs);
        return;
    case ND_ASSIGN: {
        if (node->ty->kind == TY_STRUCT || node->ty->kind == TY_UNION) {
            /* gen_struct_copy emits: x9 = src (x0), x10 = dst (x1) */
            gen_expr(node->rhs);   /* src -> x0: a struct value is its address */
            e_push_x0();
            gen_addr(node->lhs);   /* dst -> x0 */
            e_mov_reg(R_X1, R_X0); /* dst -> x1 */
            e_pop(R_X0);           /* src -> x0 */
            gen_struct_copy(node->ty->size);
            return;
        }
        gen_addr(node->lhs);
        e_push_x0();
        gen_expr_top(node->rhs);
        e_pop(R_X8); /* x8 = lhs address */
        gen_store(node->ty, R_X8, R_X0);
        return;
    }
    default:
        gen_expr_top(node);
        return;
    }
}

/* binary nodes, short-circuit, ternary, calls, inc/dec */

/* cmp lhs(x0), rhs(x1) then cset x0 */
static void gen_compare(Node *node) {
    int cc = cond_code_for(node);
    Type *ct = is_integer(node->lhs->ty) ? node->lhs->ty : ty_long;
    if (is_integer(ct) && ct->size == 4) {
        emit(0x6B000000u | ((uint32_t)R_X1 << 16) | (0u << 5) | (uint32_t)R_XZR);
    } else {
        emit(0xEB000000u | ((uint32_t)R_X1 << 16) | (0u << 5) | (uint32_t)R_XZR);
    }
    /* cset x0, cond == csinc x0, xzr, xzr, invert(cond) */
    emit(0x9A9F07E0u | ((uint32_t)((cc ^ 1) & 0xF) << 12) | 0u);
}

/* binary arithmetic with lhs in x0, rhs in x1 -> result x0 */
static void gen_binop_word(Node *node) {
    Type *ty = node->ty;
    bool is_unsigned = ty->is_unsigned;
    uint32_t narrow = (is_integer(ty) && ty->size == 4) ? 1u : 0u;
    switch (node->kind) {
    case ND_ADD:
        emit((narrow ? 0x0B000000u : 0x8B000000u) | ((uint32_t)R_X1 << 16) |
             (0u << 5) | 0u);
        break;
    case ND_SUB:
        emit((narrow ? 0x4B000000u : 0xCB000000u) | ((uint32_t)R_X1 << 16) |
             (0u << 5) | 0u);
        break;
    case ND_MUL:
        emit((narrow ? 0x1B000000u : 0x9B000000u) | ((uint32_t)R_X1 << 16) |
             ((uint32_t)R_XZR << 10) | (0u << 5) | 0u); /* madd x0,x0,x1,xzr */
        break;
    case ND_DIV:
        if (is_unsigned) {
            emit(0x9AC00800u | ((uint32_t)R_X1 << 16) | (0u << 5) | 0u);
        } else {
            emit(0x9AC00C00u | ((uint32_t)R_X1 << 16) | (0u << 5) | 0u);
        }
        break;
    case ND_MOD: {
        /* x2 = x0 / x1 (quotient); x0 = x0 - x2 * x1 (remainder) */
        if (is_unsigned) {
            emit(0x9AC00800u | ((uint32_t)R_X1 << 16) | ((uint32_t)R_X0 << 5) |
                 (uint32_t)R_X2);
        } else {
            emit(0x9AC00C00u | ((uint32_t)R_X1 << 16) | ((uint32_t)R_X0 << 5) |
                 (uint32_t)R_X2);
        }
        emit(0x9B008000u | ((uint32_t)R_X1 << 16) | ((uint32_t)R_X0 << 10) |
             ((uint32_t)R_X2 << 5) | 0u);
        break;
    }
    case ND_AND:
        emit((narrow ? 0x0A000000u : 0x8A000000u) | ((uint32_t)R_X1 << 16) |
             (0u << 5) | 0u);
        break;
    case ND_OR:
        emit((narrow ? 0x2A000000u : 0xAA000000u) | ((uint32_t)R_X1 << 16) |
             (0u << 5) | 0u);
        break;
    case ND_XOR:
        emit((narrow ? 0x4A000000u : 0xCA000000u) | ((uint32_t)R_X1 << 16) |
             (0u << 5) | 0u);
        break;
    case ND_SHL:
        emit((narrow ? 0x1AC02000u : 0x9AC02000u) | ((uint32_t)R_X1 << 16) |
             (0u << 5) | 0u); /* lslv x0, x0, x1 */
        break;
    case ND_SHR:
        if (is_unsigned) {
            emit((narrow ? 0x1AC02400u : 0x9AC02400u) | ((uint32_t)R_X1 << 16) |
                 (0u << 5) | 0u); /* lsrv */
        } else {
            emit((narrow ? 0x1AC02800u : 0x9AC02800u) | ((uint32_t)R_X1 << 16) |
                 (0u << 5) | 0u); /* asrv */
        }
        break;
    default:
        error_tok(node->tok, "internal error: bad binary op");
    }
    gen_canon(ty);
}

/* is a node cheap enough to evaluate straight into a register (no stack
 * traffic)? constants and simple variable loads qualify */
static bool is_simple_operand(Node *n) {
    if (n->kind == ND_NUM) {
        return true;
    }
    if (n->kind == ND_VAR && n->var->is_local) {
        return !is_integer(n->ty) || n->ty->size >= 4;
    }
    return false;
}

static void gen_binary(Node *node) {
    bool rs = is_simple_operand(node->rhs);
    bool ls = is_simple_operand(node->lhs);
    if (rs && ls) {
        /* both operands evaluate in place: rhs->x1, lhs->x0 */
        gen_expr_top(node->rhs);
        e_mov_reg(R_X1, R_X0);
        gen_expr_top(node->lhs);
        if (node->kind == ND_EQ || node->kind == ND_NE || node->kind == ND_LT ||
            node->kind == ND_LE) {
            gen_compare(node);
            return;
        }
        if (node->kind == ND_MOD) {
            e_mov_reg(R_X2, R_X1);
            gen_binop_word(node);
            return;
        }
        gen_binop_word(node);
        return;
    }
    gen_expr(node->rhs);
    e_push_x0(); /* rhs deeper */
    gen_expr(node->lhs);
    e_push_x0(); /* lhs top */
    e_pop(R_X1); /* x1 = lhs */
    e_pop(R_X2); /* x2 = rhs */
    e_mov_reg(R_X0, R_X1);
    e_mov_reg(R_X1, R_X2);
    if (node->kind == ND_EQ || node->kind == ND_NE || node->kind == ND_LT ||
        node->kind == ND_LE) {
        gen_compare(node);
        return;
    }
    if (node->kind == ND_MOD) {
        e_mov_reg(R_X1, R_X2);
        gen_binop_word(node);
        return;
    }
    gen_binop_word(node);
}

static void gen_shortcircuit(Node *node) {
    char *lone = uniq_label((char *)".L.sconly.");
    char *lend = uniq_label((char *)".L.scend.");
    bool is_and = node->kind == ND_ANDAND;
    gen_expr(node->lhs);
    emit(0xF100001Fu); /* cmp x0, #0 */
    if (is_and) {
        /* lhs == 0 -> result 0 */
        char *lzero = uniq_label((char *)".L.sczero.");
        branch_to(lzero, true, 0, false); /* b.eq */
        gen_expr(node->rhs);
        emit(0xF100001Fu);
        branch_to(lzero, true, 0, false);
        e_load_imm(R_X0, 1);
        branch_to(lend, false, 0, false);
        define_label(lzero);
        e_load_imm(R_X0, 0);
        define_label(lend);
    } else {
        /* lhs != 0 -> result 1 */
        branch_to(lone, true, 1, false); /* b.ne */
        gen_expr(node->rhs);
        emit(0xF100001Fu);
        branch_to(lone, true, 1, false);
        e_load_imm(R_X0, 0);
        branch_to(lend, false, 0, false);
        define_label(lone);
        e_load_imm(R_X0, 1);
        define_label(lend);
    }
}

static void gen_ternary(Node *node) {
    char *lelse = uniq_label((char *)".L.telse.");
    char *lend = uniq_label((char *)".L.tend.");
    gen_expr(node->cond);
    emit(0xF100001Fu);
    branch_to(lelse, true, 0, false); /* b.eq */
    gen_expr(node->then_s);
    branch_to(lend, false, 0, false);
    define_label(lelse);
    gen_expr(node->els);
    define_label(lend);
}

static void gen_call(Node *node) {
    bool is_ptr = node->kind == ND_CALLPTR;
    int nargs = 0;
    for (Node *a = node->args; a; a = a->next) {
        nargs++;
    }
    int nstack = nargs > 8 ? nargs - 8 : 0;
    int nreg = nargs - nstack;
    int area = 0;

    if (is_ptr) {
        gen_expr(node->lhs);
        e_push_x0();
    }
    /* evaluate args right-to-left so a0 ends on top of the stack */
    Node *argrev[64];
    if (nargs > 64) {
        error_tok(node->tok, "too many call arguments");
    }
    int ai = 0;
    for (Node *a = node->args; a; a = a->next) {
        argrev[ai++] = a;
    }
    for (int i = ai - 1; i >= 0; i--) {
        gen_expr(argrev[i]);
        e_push_x0();
    }
    for (int i = 0; i < nreg; i++) {
        e_pop(i); /* x0..x7 = a0..a7 */
    }
    if (nstack > 0) {
        area = align_to(nstack * 8, 16);
        e_sub_imm(R_SP, R_SP, (int64_t)area);
        /* stack arg k (a_{nreg+k}) now sits at [sp + area + 16*k]; move it
         * to [sp + 8*k] */
        for (int k = 0; k < nstack; k++) {
            int64_t src_off = (int64_t)area + (int64_t)k * 16;
            int64_t dst_off = (int64_t)k * 8;
            if (src_off <= 32760) {
                emit(0xF9400000u | ((uint32_t)(src_off / 8) << 10) |
                     ((uint32_t)R_SP << 5) | (uint32_t)R_X9);
            } else {
                e_add_imm(R_X9, R_SP, src_off);
                emit(0xF9400000u | ((uint32_t)R_SP << 5) | (uint32_t)R_X9);
            }
            if (dst_off <= 32760) {
                emit(0xF9000000u | ((uint32_t)(dst_off / 8) << 10) |
                     ((uint32_t)R_SP << 5) | (uint32_t)R_X9);
            } else {
                e_add_imm(R_X10, R_SP, dst_off);
                emit(0xF9000000u | ((uint32_t)R_X10 << 5) | (uint32_t)R_X9);
            }
        }
    }
    if (node->ret_buf) {
        e_add_imm(R_X8, R_X29, (int64_t)node->ret_buf->offset);
    }
    if (is_ptr) {
        int64_t fn_off = (int64_t)area + (int64_t)nstack * 16;
        /* ldr x16, [sp, fn_off] */
        if (fn_off <= 32760) {
            emit(0xF9400000u | ((uint32_t)(fn_off / 8) << 10) |
                 ((uint32_t)R_SP << 5) | (uint32_t)R_X16);
        } else {
            e_add_imm(R_X16, R_SP, fn_off);
            emit(0xF9400000u | ((uint32_t)R_SP << 5) | (uint32_t)R_X16);
        }
        emit(0xD63F0000u | ((uint32_t)R_X16 << 5)); /* blr x16 */
    } else {
        int i = emit(0x94000000u); /* bl sym */
        add_fixup(i, FX_CALL26, node->lhs->var, 0, R_AARCH64_CALL26);
    }
    int extra = nstack + (is_ptr ? 1 : 0);
    e_add_imm(R_SP, R_SP,
              (int64_t)extra * 16 + (nstack > 0 ? (int64_t)area : 0));
}

static void gen_incdec(Node *node, bool is_post) {
    Node *a = node->lhs;
    Type *ty = a->ty;
    gen_addr(a->lhs);
    e_push_x0();                  /* addr */
    gen_load(ty, R_X0, R_X0);     /* old -> x0 */
    e_push_x0();                  /* old on top, addr below */
    gen_expr(a->rhs);             /* scaled delta -> x0 */
    e_mov_reg(R_X2, R_X0);        /* x2 = delta */
    e_pop(R_X1);                  /* x1 = old */
    e_pop(R_X8);                  /* x8 = addr */
    if (a->kind == ND_A_ADD) {
        emit(0x8B000000u | ((uint32_t)R_X2 << 16) | ((uint32_t)R_X1 << 5) |
             (uint32_t)R_X9);     /* x9 = old + delta */
    } else {
        emit(0xCB000000u | ((uint32_t)R_X2 << 16) | ((uint32_t)R_X1 << 5) |
             (uint32_t)R_X9);
    }
    gen_store(ty, R_X8, R_X9);
    if (is_post) {
        e_mov_reg(R_X0, R_X1);    /* result = old */
    } else {
        e_mov_reg(R_X0, R_X9);    /* result = new */
    }
}

/* ================= statements ================= */

static char *cur_return_label;

static void gen_if(Node *node) {
    char *lelse = uniq_label((char *)".L.else.");
    char *lend = uniq_label((char *)".L.endif.");
    gen_expr_top(node->cond);
    emit(0xF100001Fu); /* cmp x0, #0 */
    branch_to(lelse, true, 0, false); /* b.eq */
    gen_stmt(node->then_s);
    branch_to(lend, false, 0, false);
    define_label(lelse);
    if (node->els) {
        gen_stmt(node->els);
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
        gen_expr_top(node->lhs);
        return;
    case ND_RETURN:
        if (node->lhs) {
            Type *rt = cur_fn->ty->ret;
            gen_expr_top(node->lhs);
            if (rt->kind == TY_STRUCT || rt->kind == TY_UNION) {
                /* x0 is the result's address: copy it to the caller's buffer
                 * and return that address */
                e_add_imm(R_X1, R_X29, (int64_t)cur_fn->ret_slot->offset);
                gen_load(ty_long, R_X1, R_X1);
                gen_struct_copy(rt->size);
                e_add_imm(R_X0, R_X29, (int64_t)cur_fn->ret_slot->offset);
                gen_load(ty_long, R_X0, R_X0);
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
        define_label(loop_top);
        if (node->cond) {
            gen_expr_top(node->cond);
            emit(0xF100001Fu);
            branch_to(loop_end, true, 0, false); /* b.eq -> exit */
        }
        gen_stmt(node->body);
        gen_loop_inc(node);
        branch_to(loop_top, false, 0, false);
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
        gen_expr_top(node->cond);
        emit(0xF100001Fu);
        branch_to(body_top, true, 1, false); /* b.ne -> loop */
        if (node->els && node->els->label) {
            define_label(node->els->label);
        }
        return;
    }
    case ND_SWITCH: {
        char *lbrk = node->els && node->els->label
                         ? node->els->label
                         : uniq_label((char *)".L.brk.");
        gen_expr_top(node->cond);
        /* The value is only needed for the dispatch comparisons right here,
         * with x0 still holding it: nothing is pushed, so a continue, goto
         * or return that leaves the body cannot skip a pop. */
        for (Node *c = node->case_next; c; c = c->case_next) {
            e_load_imm(R_X1, c->case_val);
            emit(0xEB000000u | ((uint32_t)R_X1 << 16) | (0u << 5) |
                 (uint32_t)R_XZR); /* cmp x0, x1 */
            branch_to(c->label, true, 0, false); /* b.eq -> case */
        }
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
    case ND_NOP:
        return;
    default:
        /* initializer assignments etc: evaluate as an expression statement */
        gen_expr_top(node);
        return;
    }
}

/* ================= function frames ================= */

static void gen_function(Obj *fn) {
    codelen = 0;
    fixup_len = 0;
    jfix_len = 0;
    nlabels = 0;
    cur_push_depth = 0;
    max_push_depth = 0;
    uniq_counter = 0; /* deterministic per-function label numbering */

    cur_fn = fn;
    cur_return_label = strcat2((char *)".L.ret.", i2s((long)cur_fn_uid));

    int frame = fn->frame_size;
    if (frame < 16) {
        frame = 16;
    }
    (void)frame;

    /* prologue: sub sp, sp, #frame; stp x29, x30, [sp]; mov x29, sp */
    e_sub_imm(R_SP, R_SP, (int64_t)frame);
    /* stp x29, x30, [sp] */
    emit(0xA9000000u | ((uint32_t)R_X30 << 10) | ((uint32_t)R_SP << 5) |
         (uint32_t)R_X29);
    e_mov_reg(R_X29, R_SP);

    if (fn->ret_slot) {
        /* x8: where the caller wants a returned struct; everything below
         * uses x8 as a scratch */
        e_add_imm(R_X9, R_X29, (int64_t)fn->ret_slot->offset);
        gen_store(ty_long, R_X9, R_X8);
    }

    /* spill register parameters into their local slots */
    for (int i = 0; i < fn->npargs && i < 8; i++) {
        Obj *p = fn->pargs[i];
        e_add_imm(R_X8, R_X29, (int64_t)p->offset);
        /* mov x9, x{i} */
        e_mov_reg(R_X9, i);
        gen_store(p->ty, R_X8, R_X9);
    }
    if (fn->va_area_off) {
        /* variadic: the unnamed arguments still in x0..x7 go to their slots,
         * x(nparams) at va_area_off + 8*nparams up to x7 at va_area_off + 56 */
        for (int i = fn->npargs; i < 8; i++) {
            e_add_imm(R_X8, R_X29, (int64_t)fn->va_area_off + 8 * (int64_t)i);
            e_mov_reg(R_X9, i);
            gen_store(ty_long, R_X8, R_X9);
        }
    }
    /* stack parameters (index >= 8) live at [x29 + frame + 8*(i-8)] */
    for (int i = 8; i < fn->npargs; i++) {
        Obj *p = fn->pargs[i];
        int64_t src_off = (int64_t)frame + (int64_t)(i - 8) * 8;
        e_add_imm(R_X8, R_X29, src_off);
        gen_load(p->ty, R_X8, R_X9);
        e_add_imm(R_X8, R_X29, (int64_t)p->offset);
        gen_store(p->ty, R_X8, R_X9);
    }
    /* the slots of struct parameters hold the caller's copy address: make
     * the local a real copy of its own */
    for (int i = 0; i < fn->npargs && i < 32; i++) {
        Obj *p = fn->pargs[i];
        if (p->ty->kind != TY_STRUCT && p->ty->kind != TY_UNION) {
            continue;
        }
        e_add_imm(R_X0, R_X29, (int64_t)p->offset);
        gen_load(ty_long, R_X0, R_X0);
        e_add_imm(R_X1, R_X29, (int64_t)p->offset);
        gen_struct_copy(p->ty->size);
    }

    gen_stmt(fn->fn_body);

    /* epilogue */
    define_label(cur_return_label);
    /* ldp x29, x30, [sp] */
    emit(0xA9400000u | ((uint32_t)R_X30 << 10) | ((uint32_t)R_SP << 5) |
         (uint32_t)R_X29);
    e_add_imm(R_SP, R_SP, (int64_t)frame);
    emit(0xD65F03C0u); /* ret */

    /* resolve intra-function jumps */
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
        if (jf->conditional) {
            codebuf[jf->insn_idx] =
                0x54000000u | ((uint32_t)(rel & 0x7FFFF) << 5) |
                ((uint32_t)jf->cond_code & 0xFu);
        } else {
            codebuf[jf->insn_idx] = 0x14000000u | ((uint32_t)(rel & 0x3FFFFFFu));
        }
    }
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

/* rvalue dispatch (part08b's gen_expr handles the address-like kinds) */

static void gen_expr_top(Node *node) {
    switch (node->kind) {
    case ND_NUM:
    case ND_VAR:
    case ND_MEMBER:
    case ND_DEREF:
    case ND_CAST:
    case ND_ADDR:
    case ND_ASSIGN:
        gen_expr(node);
        return;
    case ND_POST_INCDEC:
        gen_incdec(node, true);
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
    case ND_A_SHR: {
        /* compound assignment used as a value: result is the stored value */
        Type *ty = node->ty;
        gen_addr(node->lhs);
        e_push_x0();               /* addr */
        gen_expr_top(node->rhs);
        e_push_x0();               /* rhs on top */
        e_pop(R_X2);               /* x2 = rhs */
        e_pop(R_X8);               /* x8 = addr */
        gen_load(ty, R_X8, R_X0);  /* x0 = lhs value */
        e_mov_reg(R_X1, R_X2);
        Node tmp;
        tmp = *node;
        tmp.kind = (enum NodeKind)(
            node->kind == ND_A_ADD ? ND_ADD :
            node->kind == ND_A_SUB ? ND_SUB :
            node->kind == ND_A_MUL ? ND_MUL :
            node->kind == ND_A_DIV ? ND_DIV :
            node->kind == ND_A_MOD ? ND_MOD :
            node->kind == ND_A_AND ? ND_AND :
            node->kind == ND_A_OR ? ND_OR :
            node->kind == ND_A_XOR ? ND_XOR :
            node->kind == ND_A_SHL ? ND_SHL : ND_SHR);
        gen_binop_word(&tmp);
        gen_store(ty, R_X8, R_X0);
        return;
    }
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
        gen_binary(node);
        return;
    case ND_ANDAND:
    case ND_OROR:
        gen_shortcircuit(node);
        return;
    case ND_COND:
        gen_ternary(node);
        return;
    case ND_COMMA:
        gen_expr_top(node->lhs);
        gen_expr_top(node->rhs);
        return;
    case ND_NOT:
        gen_expr_top(node->lhs);
        emit(0xF100001Fu); /* cmp x0, #0 */
        emit(0x9A9F17E0u); /* cset x0, eq (csinc cond = ne) */
        return;
    case ND_NEG:
        gen_expr_top(node->lhs);
        emit(0xCB0003E0u); /* neg x0, x0 */
        gen_canon(node->ty);
        return;
    case ND_BNOT:
        gen_expr_top(node->lhs);
        emit(0xAA2003E0u); /* mvn x0, x0 */
        gen_canon(node->ty);
        return;
    case ND_CALL:
    case ND_CALLPTR:
        gen_call(node);
        /* a callee may leave the upper half of x0 undefined for a narrow type */
        gen_canon(node->ty);
        return;
    case ND_VA_START: {
        /* x0 becomes the va_list element (x8).  Its register part starts at
         * the slot of the first unnamed argument; its stack part starts
         * where the caller's stack arguments begin, right above the frame. */
        gen_expr_top(node->lhs);
        e_mov_reg(R_X8, R_X0);
        e_add_imm(R_X0, R_X29, (int64_t)cur_fn->va_area_off +
                               8 * (int64_t)cur_fn->npargs);
        gen_store(ty_long, R_X8, R_X0);            /* next register slot */
        e_add_imm(R_X0, R_X29, (int64_t)cur_fn->frame_size);
        e_add_imm(R_X9, R_X8, 8);
        gen_store(ty_long, R_X9, R_X0);            /* next stack slot */
        e_load_imm(R_X0, 8 - cur_fn->npargs);
        e_add_imm(R_X9, R_X8, 16);
        gen_store(ty_int, R_X9, R_X0);             /* register slots left */
        return;
    }
    case ND_VA_ARG: {
        /* registers first, then the stack: whichever slot is read, the
         * list moves on to the next one before the value is returned */
        char *lstack = uniq_label((char *)".L.va.stack.");
        char *lend = uniq_label((char *)".L.va.end.");
        gen_expr_top(node->lhs);
        e_mov_reg(R_X8, R_X0);
        e_add_imm(R_X0, R_X8, 16);
        gen_load(ty_int, R_X0, R_X0);              /* register slots left */
        emit(0xF100001Fu);                         /* cmp x0, #0 */
        branch_to(lstack, true, 13, false);        /* b.le */
        gen_load(ty_long, R_X8, R_X9);             /* x9 = next register slot */
        gen_load(ty_long, R_X9, R_X1);             /* x1 = the value */
        e_add_imm(R_X0, R_X9, 8);
        gen_store(ty_long, R_X8, R_X0);
        e_add_imm(R_X0, R_X8, 16);
        gen_load(ty_int, R_X0, R_X9);
        e_sub_imm(R_X9, R_X9, 1);
        gen_store(ty_int, R_X0, R_X9);
        branch_to(lend, false, 0, false);
        define_label(lstack);
        e_add_imm(R_X0, R_X8, 8);
        gen_load(ty_long, R_X0, R_X9);             /* x9 = next stack slot */
        gen_load(ty_long, R_X9, R_X1);             /* x1 = the value */
        e_add_imm(R_X0, R_X9, 8);
        e_add_imm(R_X9, R_X8, 8);
        gen_store(ty_long, R_X9, R_X0);
        define_label(lend);
        e_mov_reg(R_X0, R_X1);
        gen_canon(node->ty);
        return;
    }
    case ND_VA_COPY:
        /* *dst = *src: the 24 bytes of the va_list element (stdarg.h) */
        gen_expr_top(node->lhs);
        e_push_x0();
        gen_expr_top(node->rhs);
        e_pop(R_X1);
        gen_struct_copy(24);
        return;
    case ND_VA_END:
        return;
    case ND_COMPOUND:
        gen_stmt(node->lhs);
        gen_expr(node->rhs);
        return;
    default:
        error_tok(node->tok, "internal error: expr dispatch");
    }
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

    /* codegen for every defined function */
    for (Obj *g = all_globals; g; g = g->next) {
        if (g->is_function && g->is_definition) {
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
        if (g->is_function && !g->is_definition) {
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

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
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

struct LdInSec {
    uint8_t *data;
    uint64_t size;
    uint64_t align;
    int out_sec;      /* 0 text, 1 rodata, 2 data, 3 bss, -1 discard */
    uint64_t out_va;  /* final VA (assigned during layout) */
    char name[16];
    bool is_text_start;
};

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

static struct LdSym *ld_add_sym(char *name) {
    if (ldsyms_len >= ldsyms_cap) {
        ldsyms_cap = ldsyms_cap ? ldsyms_cap * 2 : 128;
        ldsyms = (struct LdSym *)xrealloc(ldsyms,
                                          sizeof(struct LdSym) * (size_t)ldsyms_cap);
    }
    struct LdSym *s = &ldsyms[ldsyms_len];
    memset(s, 0, sizeof(*s));
    s->name = name;
    ldsyms_len++;
    return s;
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
        int os = out_sec_for_name(nm);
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
        (void)flags;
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
        int compact = o->orig_to_compact[(int)shndx & 0xFFFF];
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
                gi = (int)(ld_add_sym(name) - ldsyms);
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
                continue;
            }
            if (s->defined) {
                error_nof(strcat2("duplicate symbol '", strcat2(name, "'")));
            }
            s->defined = true;
            s->size = size;
            s->is_common = false;
        }
    }
}

static uint64_t align_up64(uint64_t v, uint64_t a) {
    return (v + a - 1) / a * a;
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
    for (int i = 0; i < ldsyms_len; i++) {
        struct LdSym *s = &ldsyms[i];
        if (s->is_common) {
            uint64_t aligned = align_up64(va_bss + sz_bss, s->common_align);
            sz_bss = aligned - va_bss;
            s->value = va_bss + sz_bss;
            s->defined = true;
            sz_bss += s->common_size;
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
            if (s->value != 0) {
                continue; /* already assigned */
            }
            int compact = o->orig_to_compact[(int)shndx & 0xFFFF];
            if (compact < 0) {
                continue;
            }
            s->value = o->secs[compact].out_va + bb_read_le(sym + 8, 8);
        }
    }
}

static void ld_apply_relas(void) {
    for (int i = 0; i < nldins; i++) {
        struct LdIn *o = &ldins[i];
        for (int k = 0; k < o->nrelas; k++) {
            struct LdRela *r = &o->relas[k];
            int compact = o->orig_to_compact[(int)r->sec];
            if (compact < 0) {
                continue; /* reloc into a discarded section */
            }
            struct LdInSec *sec = &o->secs[compact];
            uint64_t P = sec->out_va + r->off;
            uint64_t S = ld_sym_va(o, r->sym);
            int64_t A = r->addend;
            uint8_t *where;
            if (sec->out_sec == 0) {
                where = ld_text.data + (P - va_text - 0x1000);
            } else if (sec->out_sec == 1) {
                where = ld_rodata.data + (P - va_rodata);
            } else if (sec->out_sec == 2) {
                where = ld_data.data + (P - va_data);
            } else {
                continue; /* bss: no bytes */
            }
            switch (r->rtype) {
            case R_AARCH64_ADR_PREL_PG_HI21:
            case R_AARCH64_ADR_PREL_PG_HI21_NC_: {
                int64_t imm = ((int64_t)(S + (uint64_t)A) - (int64_t)(P & ~0xFFFUL)) >> 12;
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
                uint64_t w = bb_read_le(where, 4);
                w = (w & ~0x03FFFFFFu) | ((uint64_t)imm & 0x03FFFFFFu);
                bb_write_le(where, 4, w);
                break;
            }
            case R_AARCH64_ABS64:
                bb_write_le(where, 8, S + (uint64_t)A);
                break;
            case R_AARCH64_PREL32:
                bb_write_le(where, 4, (uint64_t)((int64_t)(S + (uint64_t)A) - (int64_t)P));
                break;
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
    ehdr[7] = 0;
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
    bb_write_le(shdrs + 64 + 16, 8, va_text);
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

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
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
        dprintf(STDERR_FILENO, "usage: mcc [-c] [-o out] [-Idir] [-Ddef] <input.c|input.o>...\n");
        return 1;
    }
    if (compile_only && ninputs > 1) {
        dprintf(STDERR_FILENO, "mcc: -c with -o takes one input file\n");
        return 1;
    }

    /* default include search dirs (after -I dirs) */
    add_inc_dir((char *)"/include");
    add_inc_dir((char *)"/usr/include");
    add_inc_dir((char *)"include");

    char *objs[80];
    int nobjs = 0;
    char *first_src = NULL;

    for (int i = 0; i < ninputs; i++) {
        char *in = inputs[i];
        size_t len = strlen(in);
        bool is_c = len > 2 && in[len - 2] == '.' && in[len - 1] == 'c';
        if (is_c) {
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
            compile_unit(in, tmp);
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

    /* add the gcc-built runtime objects */
    static const char *const rt_dirs[] = {
        "build/obj/user/lib", "/lib/mcc", NULL
    };
    bool have_rt = nostdlib;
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

    link_objects(objs, nobjs, (char *)out_path);

    /* remove temp objects (deterministic order) */
    for (int i = 0; i < nobjs; i++) {
        if (str_ends_with(objs[i], ".tmpobj")) {
            unlink(objs[i]);
        }
    }

    printf("[mcc] compiled %s -> %s\n", first_src ? first_src : inputs[0],
           out_path);
    return 0;
}
