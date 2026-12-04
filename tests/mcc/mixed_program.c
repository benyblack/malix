/* integration: a small tokenizer + symbol table + evaluator in mcc's subset */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

#define MAX_SYM 16
#define NAMELEN 12

struct Symbol {
    char name[NAMELEN];
    long value;
    int used;
};

static struct Symbol syms[MAX_SYM];
static int nsyms;

static struct Symbol *sym_find(const char *name) {
    int i;
    for (i = 0; i < nsyms; i++) {
        if (strcmp(syms[i].name, name) == 0) {
            return &syms[i];
        }
    }
    return 0;
}

static struct Symbol *sym_def(const char *name, long value) {
    struct Symbol *s = sym_find(name);
    if (!s && nsyms < MAX_SYM) {
        s = &syms[nsyms++];
        strncpy(s->name, name, NAMELEN - 1);
        s->name[NAMELEN - 1] = '\0';
        s->used = 0;
    }
    if (s) {
        s->value = value;
    }
    return s;
}

/* tiny recursive-descent evaluator over "num op num op ..." with names */
static const char *src;
static int peeked;

static void skip_ws(void) {
    while (*src == ' ' || *src == '\t') {
        src++;
    }
}

static long parse_expr(void);

static long parse_atom(void) {
    skip_ws();
    if (*src == '(') {
        src++;
        long v = parse_expr();
        skip_ws();
        if (*src == ')') {
            src++;
        }
        return v;
    }
    if (*src >= '0' && *src <= '9') {
        long v = 0;
        while (*src >= '0' && *src <= '9') {
            v = v * 10 + (*src - '0');
            src++;
        }
        return v;
    }
    if ((*src >= 'a' && *src <= 'z') || *src == '_') {
        char name[NAMELEN];
        int n = 0;
        while ((*src >= 'a' && *src <= 'z') || *src == '_') {
            if (n < NAMELEN - 1) {
                name[n++] = *src;
            }
            src++;
        }
        name[n] = '\0';
        struct Symbol *s = sym_find(name);
        return s ? s->value : 0;
    }
    return 0;
}

static long parse_mul(void) {
    long v = parse_atom();
    for (;;) {
        skip_ws();
        if (*src == '*') {
            src++;
            v = v * parse_atom();
        } else if (*src == '/') {
            src++;
            long d = parse_atom();
            v = d ? v / d : -999;
        } else {
            return v;
        }
    }
}

static long parse_expr(void) {
    long v = parse_mul();
    for (;;) {
        skip_ws();
        if (*src == '+') {
            src++;
            v = v + parse_mul();
        } else if (*src == '-') {
            src++;
            v = v - parse_mul();
        } else {
            return v;
        }
    }
}

static long eval(const char *text) {
    src = text;
    peeked = 0;
    return parse_expr();
}

int main(void) {
    pi("e1", eval("1+2*3"));
    pi("e2", eval("(1+2)*3"));
    pi("e3", eval("100/7"));
    pi("e4", eval("  12 * 12 - 44 / 2 "));
    pi("e5", eval("(((7)))"));

    sym_def("alpha", 40);
    sym_def("beta", 2);
    pi("s1", sym_find("alpha")->value);
    pi("e6", eval("alpha+beta*2"));
    sym_def("alpha", 50);            /* redefinition */
    pi("e7", eval("alpha-beta"));
    pi("e8", eval("gamma+1"));       /* unknown symbol -> 0+1 */

    pi("n", nsyms);
    sym_def("third", 7);
    pi("n2", nsyms);
    pi("e9", eval("third*third"));

    /* manual long-to-string rendering into a buffer */
    char out[64];
    strcpy(out, "result:");
    long r = eval("alpha*2-8");
    long v = r;
    int neg = 0;
    if (v < 0) {
        neg = 1;
        v = -v;
    }
    char digits[24];
    int dn = 0;
    do {
        digits[dn++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v > 0);
    int oi = (int)strlen(out);
    if (neg) {
        out[oi++] = '-';
    }
    while (dn > 0) {
        out[oi++] = digits[--dn];
    }
    out[oi] = '\0';
    printf("%s\n", out);
    pi("r", r);
    (void)peeked;
    return 0;
}
