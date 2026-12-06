#include "ulibc.h"

/* make: build what is out of date, by the rules of a makefile.
 *
 *     make [-C dir] [-f makefile] [-nskBq] [VAR=VALUE ...] [target ...]
 *
 * This is GNU make as far as Malix's own makefile goes, and no further.
 * It reads a makefile's variables, recursive and simple, assigned with =,
 * :=, ::=, ?= and +=; the references, and the functions that work on
 * words, subst and patsubst, filter, wildcard, foreach and the rest; its
 * rules with their prerequisites, the ones after a | that only order, the
 * automatic variables $@ $< $^ $+ $? $* $| and their D and F forms,
 * pattern rules, and .PHONY.  It brings the goals up to date in the order
 * of the dependencies, running a target's recipe when a prerequisite is
 * newer than the target.  What it says is what GNU make says, word for
 * word, so that a build on Malix reads as a build on the host.
 *
 * What is not here is what GNU make has a shell for.  A recipe line runs
 * as one command, fork, exec and wait, its words cut as a shell would cut
 * them outside quotes, and no shell between.  A pipe, a redirection, a
 * variable of the shell, a cd, or two commands on one line are refused
 * with a word as to why, and not run wrong in silence; and the directives
 * that turn a makefile into a program, include, ifeq, define, call and
 * shell among them, are refused as well.  Malix's makefile is written
 * without them, so the same file builds with either make: that is what
 * makes the host's build and Malix's own one build.
 *
 * Recipes run one at a time, in the order of the makefile, so that what
 * is said on the way is the same every time, and -n says exactly what a
 * build would run. */

/* Nothing is freed here: a build is one run, and the makefile it reads is
 * smaller than the memory a build has */
static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) {
        dprintf(STDERR_FILENO, "make: out of memory\n");
        exit(2);
    }
    return p;
}

static char *xstrndup(const char *s, size_t n) {
    char *d = (char *)xmalloc(n + 1);
    memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

static char *xstrdup(const char *s) {
    return xstrndup(s, strlen(s));
}

static bool is_blank(char c) {
    return c == ' ' || c == '\t';
}

/* A string being built, grown as it comes */
struct strbuf {
    char  *p;
    size_t len;
    size_t cap;
};

static void sb_putn(struct strbuf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        while (b->len + n + 1 > cap) {
            cap *= 2;
        }
        char *p = (char *)xmalloc(cap);
        if (b->p) {
            memcpy(p, b->p, b->len);
        }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void sb_putc(struct strbuf *b, char c) {
    sb_putn(b, &c, 1);
}

static void sb_puts(struct strbuf *b, const char *s) {
    sb_putn(b, s, strlen(s));
}

/* A list of words */
struct words {
    char **v;
    int    n;
    int    cap;
};

static void words_add(struct words *w, const char *s, size_t n) {
    if (w->n == w->cap) {
        int cap = w->cap ? w->cap * 2 : 8;
        char **nv = (char **)xmalloc((size_t)cap * sizeof(char *));
        if (w->v) {
            memcpy(nv, w->v, (size_t)w->n * sizeof(char *));
        }
        w->v = nv;
        w->cap = cap;
    }
    w->v[w->n++] = xstrndup(s, n);
}

/* The words of a string, cut where blanks run: how many there are */
static int split_words(struct words *w, const char *s) {
    int n = 0;
    while (*s) {
        while (is_blank(*s)) {
            s++;
        }
        const char *start = s;
        while (*s && !is_blank(*s)) {
            s++;
        }
        if (s > start) {
            words_add(w, start, (size_t)(s - start));
            n++;
        }
    }
    return n;
}

static char *join_words(const struct words *w, const char *sep) {
    struct strbuf b = {NULL, 0, 0};
    for (int i = 0; i < w->n; i++) {
        if (i > 0) {
            sb_puts(&b, sep);
        }
        sb_puts(&b, w->v[i]);
    }
    if (!b.p) {
        return xstrdup("");
    }
    return b.p;
}

static const char *first_blank(const char *s) {
    while (*s && !is_blank(*s)) {
        s++;
    }
    return s;
}

/* The words of a string, one at a time */
struct word_cursor {
    const char *p;
};

static bool next_word(struct word_cursor *c, const char **word, size_t *len) {
    while (is_blank(*c->p)) {
        c->p++;
    }
    if (*c->p == '\0') {
        return false;
    }
    *word = c->p;
    while (*c->p && !is_blank(*c->p)) {
        c->p++;
    }
    *len = (size_t)(c->p - *word);
    return true;
}

/* ---- the makefile, a line at a time ---- */

/* A whole file as one string */
static char *read_file(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return NULL;
    }
    size_t cap = 65536;
    size_t len = 0;
    char *buf = (char *)xmalloc(cap);
    for (;;) {
        if (len + 65537 > cap) {
            char *nb = (char *)xmalloc(cap * 2);
            memcpy(nb, buf, len);
            buf = nb;
            cap *= 2;
        }
        ssize_t n = read(fd, buf + len, 65536);
        if (n < 0) {
            close(fd);
            return NULL;
        }
        if (n == 0) {
            break;
        }
        len += (size_t)n;
    }
    close(fd);
    buf[len] = '\0';
    return buf;
}

struct reader {
    const char *p;        /* where the next line of the file starts */
    const char *end;
    int         lineno;   /* of that line */
    bool        in_recipe; /* the last thing read was a rule: a tab begins a recipe line */
};

static const char *line_end(const char *p, const char *end) {
    while (p < end && *p != '\n') {
        p++;
    }
    return p;
}

/* The line's text up to its comment: a # begins one, and \# is a # */
static void put_without_comment(struct strbuf *b, const char *s, const char *e) {
    while (s < e) {
        if (*s == '\\' && s + 1 < e && s[1] == '#') {
            sb_putc(b, '#');
            s += 2;
        } else if (*s == '#') {
            return;
        } else {
            sb_putc(b, *s++);
        }
    }
}

/* Whether what is built so far ends in a backslash that continues the line:
 * an odd number of them */
static bool ends_continued(const struct strbuf *b) {
    size_t k = b->len;
    while (k > 0 && b->p[k - 1] == '\\') {
        k--;
    }
    return (b->len - k) % 2 == 1;
}

/* The next line of the makefile as make reads it, with the number of the
 * line of the file it begins on.  A line ending in a backslash goes on with
 * the next, the blanks around the break come down to one space, and a
 * comment ends at its own line's end.  Blank lines and comment lines are
 * passed over.  IS_RECIPE says it is a recipe line, the text after its tab;
 * a recipe keeps its comments, and goes on over the end of its line as it
 * was written, backslashes and all but for the tab that begins each line
 * after a break: so make says it, as GNU make does, and the breaks come to
 * nothing in the words it runs as */
static char *next_line(struct reader *r, int *lineno, bool *is_recipe) {
    for (;;) {
        if (r->p >= r->end) {
            return NULL;
        }
        *lineno = r->lineno;
        bool recipe = r->in_recipe && *r->p == '\t';
        *is_recipe = recipe;
        struct strbuf b = {NULL, 0, 0};
        for (;;) {
            const char *ls = r->p;
            const char *le = line_end(ls, r->end);
            r->p = (le < r->end) ? le + 1 : r->end;
            r->lineno++;
            while (le > ls && le[-1] == '\r') {
                le--;
            }
            const char *s = ls;
            if (recipe && b.len == 0 && s < le && *s == '\t') {
                s++;
            }
            if (!recipe) {
                while (s < le && is_blank(*s)) {
                    s++;
                }
                put_without_comment(&b, s, le);
            } else {
                sb_putn(&b, s, (size_t)(le - s));
            }
            if (!ends_continued(&b) || r->p >= r->end) {
                break;
            }
            if (recipe) {
                /* the break stays, and the tab that begins the next line
                 * with it goes */
                sb_putc(&b, '\n');
                if (r->p < r->end && *r->p == '\t') {
                    r->p++;
                }
                continue;
            }
            /* the backslash goes, and the blanks before it and at the start
             * of the next line with it, for one space */
            b.p[--b.len] = '\0';
            while (b.len > 0 && is_blank(b.p[b.len - 1])) {
                b.p[--b.len] = '\0';
            }
            sb_putc(&b, ' ');
            const char *nls = r->p;
            while (nls < r->end && is_blank(*nls)) {
                nls++;
            }
            r->p = nls;
        }
        if (b.len == 0) {
            /* nothing to read in it, a blank line or a comment: the recipe
             * a rule began stands, and its next tab line is a line of it */
            continue;
        }
        if (!recipe) {
            r->in_recipe = false;
        }
        return b.p;
    }
}

/* ---- the command line ---- */

static bool opt_dry_run;     /* -n: say what would be run, and run nothing */
static bool opt_silent;      /* -s: no recipe echoed, and no word of nothing to do */
static bool opt_keep_going;  /* -k: on to the other targets after one fails */
static bool opt_always;      /* -B: everything made again, whatever its time */
static bool opt_question;    /* -q: say by the exit status whether anything is out of date */
static bool opt_print_dir;   /* -w: tell of the directory entered and left */
static bool opt_no_print_dir;

static void usage(int status) __attribute__((noreturn));

static void usage(int status) {
    dprintf(status == 0 ? STDOUT_FILENO : STDERR_FILENO,
            "usage: make [-C dir] [-f makefile] [-nskBq] [VAR=VALUE ...] [target ...]\n"
            "  -C dir        build in dir, each -C from where the last one brought make\n"
            "  -f makefile   read that makefile, and not Makefile\n"
            "  -n            print the recipes and run none\n"
            "  -s            do not echo the recipes\n"
            "  -k            keep going after a target fails\n"
            "  -B            consider every target out of date\n"
            "  -q            nothing printed: the exit status says whether anything is out of date\n");
    exit(status);
}

/* An option that means nothing here: said so, and not taken as read */
static void refuse_option(const char *a) __attribute__((noreturn));

static void refuse_option(const char *a) {
    if (strncmp(a, "-j", 2) == 0 || strcmp(a, "--jobs") == 0 ||
        strncmp(a, "--jobs=", 6) == 0 || strncmp(a, "--jobserver", 11) == 0) {
        dprintf(STDERR_FILENO, "make: %s: recipes run one command at a time here\n", a);
    } else {
        dprintf(STDERR_FILENO, "make: unknown option '%s'\n", a);
    }
    usage(2);
}

/* The argument of a long option: the rest of its word after '=', or the
 * word after it; NULL when the option is another one */
static const char *long_arg(const char *a, const char *name, int argc, char **argv, int *i) {
    size_t n = strlen(name);
    if (strncmp(a, name, n) == 0 && a[n] == '=') {
        return a + n + 1;
    }
    if (strcmp(a, name) == 0) {
        if (*i + 1 >= argc) {
            dprintf(STDERR_FILENO, "make: option '%s' needs a word after it\n", name);
            usage(2);
        }
        return argv[++*i];
    }
    return NULL;
}

/* The argument of the short option at A[*J]: the rest of that word, or
 * the word after it */
static const char *short_arg(char *a, int *j, int argc, char **argv, int *i) {
    if (a[*j + 1] != '\0') {
        const char *v = a + *j + 1;
        *j += (int)strlen(v);
        return v;
    }
    if (*i + 1 >= argc) {
        dprintf(STDERR_FILENO, "make: option '-%c' needs a word after it\n", a[*j]);
        usage(2);
    }
    return argv[++*i];
}

/* The words that change directory, each from where the one before it
 * brought make; the makefiles named, read in that order; the goals and the
 * variables named on the command line */
static struct words chdirs;
static struct words makefiles;
static struct words cmdline_vars;
static struct words cmdline_goals;

static void read_long_option(const char *a, int argc, char **argv, int *i) {
    const char *v;
    if (strcmp(a, "--help") == 0) {
        usage(0);
    }
    if (strcmp(a, "--version") == 0) {
        printf("Malix make\n");
        exit(0);
    }
    if ((v = long_arg(a, "--directory", argc, argv, i)) != NULL) {
        words_add(&chdirs, v, strlen(v));
    } else if ((v = long_arg(a, "--file", argc, argv, i)) != NULL ||
               (v = long_arg(a, "--makefile", argc, argv, i)) != NULL) {
        words_add(&makefiles, v, strlen(v));
    } else if (strcmp(a, "--just-print") == 0 || strcmp(a, "--dry-run") == 0 ||
               strcmp(a, "--recon") == 0) {
        opt_dry_run = true;
    } else if (strcmp(a, "--silent") == 0 || strcmp(a, "--quiet") == 0) {
        opt_silent = true;
    } else if (strcmp(a, "--keep-going") == 0) {
        opt_keep_going = true;
    } else if (strcmp(a, "--always-make") == 0) {
        opt_always = true;
    } else if (strcmp(a, "--question") == 0) {
        opt_question = true;
    } else if (strcmp(a, "--no-print-directory") == 0) {
        opt_no_print_dir = true;
    } else if (strcmp(a, "--print-directory") == 0) {
        opt_print_dir = true;
    } else {
        refuse_option(a);
    }
}

/* short options, bundled, each with its own argument if it takes one */
static void read_short_options(char *a, int argc, char **argv, int *i) {
    for (int j = 1; a[j]; j++) {
        const char *v;
        switch (a[j]) {
        case 'C':
            v = short_arg(a, &j, argc, argv, i);
            words_add(&chdirs, v, strlen(v));
            break;
        case 'f':
            v = short_arg(a, &j, argc, argv, i);
            words_add(&makefiles, v, strlen(v));
            break;
        case 'n':
            opt_dry_run = true;
            break;
        case 's':
            opt_silent = true;
            break;
        case 'k':
            opt_keep_going = true;
            break;
        case 'B':
            opt_always = true;
            break;
        case 'q':
            opt_question = true;
            break;
        case 'w':
            opt_print_dir = true;
            break;
        case 'h':
            usage(0);
        default:
            refuse_option(a);
        }
    }
}

static void read_command_line(int argc, char **argv) {
    bool no_more_options = false;
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (!no_more_options && a[0] == '-' && a[1] != '\0') {
            if (strcmp(a, "--") == 0) {
                no_more_options = true;
            } else if (a[1] == '-') {
                read_long_option(a, argc, argv, &i);
            } else {
                read_short_options(a, argc, argv, &i);
            }
        } else if (strchr(a, '=') != NULL) {
            words_add(&cmdline_vars, a, strlen(a));
        } else {
            words_add(&cmdline_goals, a, strlen(a));
        }
    }
}

/* The makefiles to read: those named with -f, or the first of the three
 * names make looks for */
static void find_makefiles(void) {
    static const char *const tried[] = {"GNUmakefile", "makefile", "Makefile"};
    for (int i = 0; i < makefiles.n; i++) {
        if (strcmp(makefiles.v[i], "-") == 0) {
            dprintf(STDERR_FILENO, "make: -f -: a makefile is a file here, and not the standard input\n");
            exit(2);
        }
    }
    if (makefiles.n > 0) {
        return;
    }
    for (size_t i = 0; i < 3; i++) {
        struct malix_stat st;
        if (stat(tried[i], &st) == 0) {
            words_add(&makefiles, tried[i], strlen(tried[i]));
            return;
        }
    }
    dprintf(STDERR_FILENO, "make: *** No targets specified and no makefile found.  Stop.\n");
    exit(2);
}

/* Told of when -C brought make somewhere, as GNU make tells of it; -s
 * keeps it quiet unless -w asks for it */
static bool entered_directory;

static void say_directory(const char *coming) {
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) != 0) {
        dprintf(STDERR_FILENO, "make: cannot find the current directory\n");
        exit(2);
    }
    printf("make: %s directory '%s'\n", coming, cwd);
}

static void enter_directory(void) {
    if (chdirs.n == 0 && !opt_print_dir) {
        return;
    }
    if ((opt_silent && !opt_print_dir) || opt_no_print_dir) {
        return;
    }
    entered_directory = true;
    say_directory("Entering");
}

/* Said wherever make leaves, well or badly */
static void leave_directory(void) {
    if (entered_directory) {
        entered_directory = false;
        say_directory("Leaving");
    }
}

/* ---- variables ---- */

/* Where make is reading, for what it has to say of a line */
static const char *cur_file;
static int cur_lineno;

static char *xstr3(const char *a, const char *b, const char *c) {
    struct strbuf s = {NULL, 0, 0};
    sb_puts(&s, a);
    sb_puts(&s, b);
    sb_puts(&s, c);
    return s.p ? s.p : xstrdup("");
}

/* What makes make stop, said of the line being read, as GNU make says it */
static void fatal(const char *msg) __attribute__((noreturn));

static void fatal(const char *msg) {
    dprintf(STDERR_FILENO, "%s:%d: *** %s.  Stop.\n", cur_file, cur_lineno, msg);
    leave_directory();
    exit(2);
}

enum {
    FLAVOR_RECURSIVE,   /* =: read again each time it is used */
    FLAVOR_SIMPLE,      /* :=: read once, where it is set */
};

enum {
    ORIGIN_FILE,
    ORIGIN_COMMAND_LINE, /* what the command line says stands over the makefile's */
    ORIGIN_DEFAULT,      /* make's own: MAKE and MAKELEVEL */
    ORIGIN_AUTOMATIC,    /* set for a moment, by foreach */
};

struct var {
    char  *name;
    size_t namelen;
    char  *value;
    int    flavor;
    int    origin;
    bool   gone;      /* an automatic one, put back to not being there */
    bool   reading;   /* being read now: one that reads itself is a loop */
    const char *file; /* where it was set, for what is said of a loop in it */
    int    line;
};

static struct var **vars;
static int nvars;
static int capvars;

static struct var *find_var(const char *name, size_t namelen) {
    for (int i = 0; i < nvars; i++) {
        if (vars[i]->namelen == namelen && memcmp(vars[i]->name, name, namelen) == 0) {
            return vars[i];
        }
    }
    return NULL;
}

static struct var *set_var(const char *name, size_t namelen, char *value, int flavor, int origin) {
    struct var *v = find_var(name, namelen);
    if (!v) {
        if (nvars == capvars) {
            capvars = capvars ? capvars * 2 : 32;
            struct var **nv = (struct var **)xmalloc((size_t)capvars * sizeof(struct var *));
            if (vars) {
                memcpy(nv, vars, (size_t)nvars * sizeof(struct var *));
            }
            vars = nv;
        }
        v = (struct var *)xmalloc(sizeof(*v));
        v->name = xstrndup(name, namelen);
        v->namelen = namelen;
        v->reading = false;
        vars[nvars++] = v;
    }
    v->value = value;
    v->flavor = flavor;
    v->origin = origin;
    v->gone = false;
    v->file = cur_file;
    v->line = cur_lineno;
    return v;
}

/* The automatic variables of a rule whose recipe is being read.  Where
 * there is none, at the reading of the makefile, they are nothing, and a
 * $@ there is a variable no one has set */
struct auto_vars {
    bool        set;
    const char *target;     /* $@ */
    const char *first;      /* $< */
    const char *deps;       /* $^: the prerequisites, each once, in their order */
    const char *deps_all;   /* $+: with the ones named twice */
    const char *newer;      /* $?: the ones newer than the target, or just made */
    const char *stem;       /* $* */
    const char *orderonly;  /* $| */
};

static char *expand_str(const char *s, const struct auto_vars *av);

/* An assignment carried out: the variable NAME gets VALUE by the operator
 * whose first character OP is, as parse_assignment reads them.  What the
 * command line said is not written over by the makefile */
static void assign_variable(const char *name, char op, const char *value, int origin) {
    size_t namelen = strlen(name);
    struct var *old = find_var(name, namelen);
    bool defined = old && !old->gone;
    if (defined && old->origin == ORIGIN_COMMAND_LINE && origin == ORIGIN_FILE) {
        return;
    }

    int flavor = FLAVOR_RECURSIVE;
    char *val = xstrdup(value);
    if (op == ':') {
        flavor = FLAVOR_SIMPLE;
        val = expand_str(value, NULL);
    } else if (op == '?') {
        if (defined) {
            return;
        }
    } else if (op == '+' && defined) {
        /* to a simple variable the new part is read before it is added; to
         * a recursive one it is added as it stands, to be read with the
         * rest.  A space goes before it, but not after nothing */
        char *add = xstrdup(value);
        if (old->flavor == FLAVOR_SIMPLE) {
            add = expand_str(value, NULL);
        }
        val = old->value[0] ? xstr3(old->value, " ", add) : add;
        flavor = old->flavor;
    }
    set_var(name, namelen, val, flavor, origin);
}

/* P is at the $ of a reference in brackets: where the bracket closes.  A
 * reference inside it is passed over whole, whatever it holds */
static const char *skip_reference(const char *p) {
    char open = p[1];
    char close = (open == '(') ? ')' : '}';
    int depth = 1;
    const char *q = p + 2;
    while (*q) {
        if (q[0] == '$' && (q[1] == '(' || q[1] == '{')) {
            q = skip_reference(q);
            if (*q == '\0') {
                return q;
            }
            q++;
            continue;
        }
        if (*q == open) {
            depth++;
        } else if (*q == close) {
            depth--;
            if (depth == 0) {
                return q;
            }
        }
        q++;
    }
    return q;
}

/* A line that assigns a variable, as NAME OP VALUE with OP one of
 * = := ::= ?= +=, told of by its first character.  False when the line is
 * not an assignment: a colon that does not begin an operator begins a
 * rule */
static bool parse_assignment(const char *line, char **name_out, char *op_out, const char **value_out) {
    for (const char *p = line; *p; p++) {
        if (*p == '$' && (p[1] == '(' || p[1] == '{')) {
            p = skip_reference(p);
            if (*p == '\0') {
                break;
            }
            continue;
        }
        char op = 0;
        const char *value = p + 2;
        if (p[0] == '=') {
            op = '=';
            value = p + 1;
        } else if (p[0] == '+' && p[1] == '=') {
            op = '+';
        } else if (p[0] == '?' && p[1] == '=') {
            op = '?';
        } else if (p[0] == ':' && p[1] == '=') {
            op = ':';
        } else if (p[0] == ':' && p[1] == ':' && p[2] == '=') {
            op = ':';
            value = p + 3;
        } else if (p[0] == ':') {
            return false;
        }
        if (op == 0) {
            continue;
        }
        size_t n = (size_t)(p - line);
        while (n > 0 && is_blank(line[n - 1])) {
            n--;
        }
        while (is_blank(*value)) {
            value++;
        }
        *name_out = xstrndup(line, n);
        *op_out = op;
        *value_out = value;
        return true;
    }
    return false;
}

/* ---- the reading of a line's references ---- */

static void expand_into(struct strbuf *out, const char *s, const struct auto_vars *av);

static char *expand_str(const char *s, const struct auto_vars *av) {
    struct strbuf b = {NULL, 0, 0};
    expand_into(&b, s, av);
    return b.p ? b.p : xstrdup("");
}

static const char *last_char(const char *s, char c) {
    const char *found = NULL;
    for (; *s; s++) {
        if (*s == c) {
            found = s;
        }
    }
    return found;
}

/* The directory a path is in ($(@D)), and the path's own name there ($(@F)) */
static const char *dir_part(const char *path) {
    const char *slash = last_char(path, '/');
    if (!slash) {
        return ".";
    }
    if (slash == path) {
        return "/";
    }
    return xstrndup(path, (size_t)(slash - path));
}

static const char *file_part(const char *path) {
    const char *slash = last_char(path, '/');
    return slash ? slash + 1 : path;
}

/* What an automatic variable names, by its one character or by that and a
 * D or an F.  NULL when NAME is not one of them here */
static const char *automatic(const char *name, size_t n, const struct auto_vars *av) {
    if (!av || !av->set || n == 0) {
        return NULL;
    }
    if (n == 2 && (name[1] == 'D' || name[1] == 'F')) {
        const char *v = automatic(name, 1, av);
        if (!v) {
            return NULL;
        }
        return name[1] == 'D' ? dir_part(v) : file_part(v);
    }
    if (n != 1) {
        return NULL;
    }
    switch (name[0]) {
    case '@': return av->target;
    case '<': return av->first;
    case '^': return av->deps;
    case '+': return av->deps_all;
    case '?': return av->newer;
    case '*': return av->stem;
    case '|': return av->orderonly;
    default:  return NULL;
    }
}

/* A variable's value as it is read here: a simple one as it stands, and a
 * recursive one read through again */
static void put_var_value(struct strbuf *out, struct var *v, const struct auto_vars *av) {
    if (v->flavor == FLAVOR_SIMPLE) {
        sb_puts(out, v->value);
        return;
    }
    if (v->reading) {
        /* said of the line the variable was set on, as GNU make says it */
        cur_file = v->file;
        cur_lineno = v->line;
        fatal(xstr3("Recursive variable '", v->name, "' references itself (eventually)"));
    }
    v->reading = true;
    expand_into(out, v->value, av);
    v->reading = false;
}

/* Where C stands in S outside every bracketed group in it, or NONE */
#define NONE ((size_t)-1)

static size_t top_level(const char *s, char c) {
    int paren = 0;
    int brace = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '$' && (p[1] == '(' || p[1] == '{')) {
            p = skip_reference(p);
            if (*p == '\0') {
                break;
            }
            continue;
        }
        if (*p == '(') {
            paren++;
        } else if (*p == ')') {
            if (paren > 0) {
                paren--;
            }
        } else if (*p == '{') {
            brace++;
        } else if (*p == '}') {
            if (brace > 0) {
                brace--;
            }
        } else if (*p == c && paren == 0 && brace == 0) {
            return (size_t)(p - s);
        }
    }
    return NONE;
}

/* Whether WORD is PATTERN, a % in the pattern standing for a part of the
 * word, or the whole of it without one.  The part is told of by STEM */
static bool pattern_match(const char *pattern, const char *word, const char **stem, size_t *stemlen) {
    const char *pct = strchr(pattern, '%');
    if (!pct) {
        *stem = word;
        *stemlen = strlen(word);
        return strcmp(pattern, word) == 0;
    }
    size_t plen = (size_t)(pct - pattern);
    size_t wlen = strlen(word);
    const char *suffix = pct + 1;
    size_t slen = strlen(suffix);
    if (wlen < plen + slen || strncmp(word, pattern, plen) != 0 ||
        (slen && strcmp(word + wlen - slen, suffix) != 0)) {
        return false;
    }
    *stem = word + plen;
    *stemlen = wlen - plen - slen;
    return true;
}

/* PATTERN with its % standing for STEM, the whole of it when there is none */
static void put_pattern(struct strbuf *out, const char *pattern, const char *stem, size_t stemlen) {
    const char *pct = strchr(pattern, '%');
    if (!pct) {
        sb_puts(out, pattern);
        return;
    }
    sb_putn(out, pattern, (size_t)(pct - pattern));
    sb_putn(out, stem, stemlen);
    sb_puts(out, pct + 1);
}

static void call_function(struct strbuf *out, const char *name, size_t namelen, const char *args,
                          const struct auto_vars *av);
static bool is_function(const char *name, size_t namelen);

/* A reference, $(NAME) or ${NAME}: a function where its first word is a
 * function's name, and else a variable, by a name that may itself be made
 * of references, with a substitution after a colon, $(NAME:from=to) */
static void expand_reference(struct strbuf *out, const char *ref, const struct auto_vars *av) {
    size_t n = (size_t)(first_blank(ref) - ref);
    if (ref[n] != '\0' && is_function(ref, n)) {
        call_function(out, ref, n, ref + n, av);
        return;
    }

    const char *name = ref;
    char *from = NULL;
    char *to = NULL;
    size_t colon = top_level(ref, ':');
    size_t eq = (colon == NONE) ? NONE : top_level(ref + colon + 1, '=');
    if (eq != NONE) {
        from = xstrndup(ref + colon + 1, eq);
        to = xstrdup(ref + colon + 1 + eq + 1);
        name = xstrndup(ref, colon);
    } else if (ref[n] != '\0') {
        /* a blank, where only a function can have one */
        fatal(xstr3("unknown function '", xstrndup(ref, n), "'"));
    }

    char *resolved = expand_str(name, av);
    size_t rlen = strlen(resolved);
    struct strbuf value = {NULL, 0, 0};
    const char *auto_v = automatic(resolved, rlen, av);
    if (auto_v) {
        sb_puts(&value, auto_v);
    } else {
        struct var *v = find_var(resolved, rlen);
        if (v && !v->gone) {
            put_var_value(&value, v, av);
        }
    }
    const char *text = value.p ? value.p : "";
    if (!from) {
        sb_puts(out, text);
        return;
    }

    /* in each word, from at its end changed to to: patsubst, with a %
     * put before from where from names no part of the word itself */
    struct strbuf pattern = {NULL, 0, 0};
    if (!strchr(from, '%')) {
        sb_putc(&pattern, '%');
    }
    sb_puts(&pattern, from);
    struct word_cursor c = {text};
    const char *word;
    size_t wlen;
    bool first = true;
    while (next_word(&c, &word, &wlen)) {
        const char *stem;
        size_t stemlen;
        if (!first) {
            sb_putc(out, ' ');
        }
        first = false;
        char *w = xstrndup(word, wlen);
        if (pattern_match(pattern.p, w, &stem, &stemlen)) {
            put_pattern(out, to, stem, stemlen);
        } else {
            sb_putn(out, word, wlen);
        }
    }
}

static void expand_into(struct strbuf *out, const char *s, const struct auto_vars *av) {
    while (*s) {
        if (*s != '$') {
            const char *start = s;
            while (*s && *s != '$') {
                s++;
            }
            sb_putn(out, start, (size_t)(s - start));
            continue;
        }
        s++;
        if (*s == '\0') {
            sb_putc(out, '$');
            return;
        }
        if (*s == '$') {
            sb_putc(out, '$');
            s++;
            continue;
        }
        if (*s == '(' || *s == '{') {
            const char *close = skip_reference(s - 1);
            if (*close == '\0') {
                fatal("unterminated variable reference");
            }
            char *ref = xstrndup(s + 1, (size_t)(close - s - 1));
            expand_reference(out, ref, av);
            s = close + 1;
            continue;
        }
        /* $X: a reference by one character */
        char one[2] = {*s, '\0'};
        expand_reference(out, one, av);
        s++;
    }
}

/* ---- functions ---- */

/* The arguments of a function, cut at the commas that stand outside every
 * bracketed group in it: an empty one is an argument too */
static void split_args(const char *s, struct words *args) {
    int paren = 0;
    int brace = 0;
    const char *start = s;
    const char *p = s;
    for (; *p; p++) {
        if (*p == '$' && (p[1] == '(' || p[1] == '{')) {
            p = skip_reference(p);
            if (*p == '\0') {
                break;
            }
            continue;
        }
        if (*p == '(') {
            paren++;
        } else if (*p == ')') {
            if (paren > 0) {
                paren--;
            }
        } else if (*p == '{') {
            brace++;
        } else if (*p == '}') {
            if (brace > 0) {
                brace--;
            }
        } else if (*p == ',' && paren == 0 && brace == 0) {
            words_add(args, start, (size_t)(p - start));
            start = p + 1;
        }
    }
    words_add(args, start, (size_t)(p - start));
}

/* An argument as it reads here: a missing one reads as nothing */
static char *arg_text(const struct words *args, int i, const struct auto_vars *av) {
    if (i >= args->n) {
        return xstrdup("");
    }
    return expand_str(args->v[i], av);
}

/* A number, as a decimal word */
static void sb_putint(struct strbuf *out, long v) {
    char tmp[24];
    int n = 0;
    if (v < 0) {
        sb_putc(out, '-');
        v = -v;
    }
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0);
    while (n > 0) {
        sb_putc(out, tmp[--n]);
    }
}

static const char *find_str(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (n == 0) {
        return hay;
    }
    for (; *hay; hay++) {
        if (strncmp(hay, needle, n) == 0) {
            return hay;
        }
    }
    return NULL;
}

/* A list of words by the order of strcmp, by insertion: a makefile's lists
 * are short */
static void sort_words(struct words *w) {
    for (int i = 1; i < w->n; i++) {
        char *key = w->v[i];
        int j = i - 1;
        while (j >= 0 && strcmp(w->v[j], key) > 0) {
            w->v[j + 1] = w->v[j];
            j--;
        }
        w->v[j + 1] = key;
    }
}

/* The words of a text, each once, in the order of strcmp */
static void put_sorted(struct strbuf *out, const char *text) {
    struct words w = {NULL, 0, 0};
    split_words(&w, text);
    sort_words(&w);
    const char *last = NULL;
    for (int i = 0; i < w.n; i++) {
        if (last && strcmp(last, w.v[i]) == 0) {
            continue;
        }
        if (last) {
            sb_putc(out, ' ');
        }
        sb_puts(out, w.v[i]);
        last = w.v[i];
    }
}

/* The last dot of a path's own name, where its suffix begins: NULL when
 * it has none */
static const char *suffix_dot(const char *path) {
    return last_char(file_part(path), '.');
}

/* A path made absolute, with the ., the .. and the double slashes in it
 * gone, by the words of it alone: the disk is not asked */
static char *simplify_path(const char *path) {
    char *full;
    if (path[0] == '/') {
        full = xstrdup(path);
    } else {
        char cwd[PATH_MAX];
        cwd[0] = '\0';
        getcwd(cwd, sizeof(cwd));
        full = xstr3(cwd, "/", path);
    }
    /* the parts of it that stand */
    struct words parts = {NULL, 0, 0};
    const char *p = full;
    while (*p) {
        while (*p == '/') {
            p++;
        }
        const char *start = p;
        while (*p && *p != '/') {
            p++;
        }
        size_t n = (size_t)(p - start);
        if (n == 0 || (n == 1 && start[0] == '.')) {
            continue;
        }
        if (n == 2 && start[0] == '.' && start[1] == '.' && parts.n > 0) {
            parts.n--;
            continue;
        }
        words_add(&parts, start, n);
    }
    struct strbuf b = {NULL, 0, 0};
    for (int i = 0; i < parts.n; i++) {
        sb_putc(&b, '/');
        sb_puts(&b, parts.v[i]);
    }
    return b.p ? b.p : xstrdup("/");
}

enum {
    WORDS_DIR,
    WORDS_NOTDIR,
    WORDS_SUFFIX,
    WORDS_BASENAME,
    WORDS_ABSPATH,
};

/* A text word by word, each word changed as WHAT says: the directory it
 * is in, its own name, its suffix, its name without the suffix, or the
 * path it stands for made absolute */
static void put_words(struct strbuf *out, const char *text, int what) {
    struct word_cursor c = {text};
    const char *word;
    size_t len;
    bool first = true;
    while (next_word(&c, &word, &len)) {
        char *w = xstrndup(word, len);
        char *made = NULL;
        const char *put = w;
        if (what == WORDS_DIR) {
            const char *slash = last_char(w, '/');
            made = slash ? xstrndup(w, (size_t)(slash - w) + 1) : xstrdup("./");
            put = made;
        } else if (what == WORDS_NOTDIR) {
            put = file_part(w);
        } else if (what == WORDS_SUFFIX) {
            /* a word with no suffix is left out altogether, as in GNU make */
            const char *dot = suffix_dot(w);
            if (!dot) {
                continue;
            }
            put = dot;
        } else if (what == WORDS_BASENAME) {
            const char *dot = suffix_dot(w);
            if (dot) {
                made = xstrndup(w, (size_t)(dot - w));
                put = made;
            }
        } else if (what == WORDS_ABSPATH) {
            made = simplify_path(w);
            put = made;
        }
        if (!first) {
            sb_putc(out, ' ');
        }
        first = false;
        sb_puts(out, put);
    }
}

/* A name against a pattern: a * stands for any run of characters in it,
 * and a ? for one */
static bool glob_match(const char *pattern, const char *s) {
    while (*pattern) {
        if (*pattern == '*') {
            while (*pattern == '*') {
                pattern++;
            }
            if (*pattern == '\0') {
                return true;
            }
            for (const char *t = s;; t++) {
                if (glob_match(pattern, t)) {
                    return true;
                }
                if (*t == '\0') {
                    return false;
                }
            }
        }
        if (*s == '\0' || (*pattern != '?' && *pattern != *s)) {
            return false;
        }
        pattern++;
        s++;
    }
    return *s == '\0';
}

/* The files the patterns name: the patterns in their order, and the files
 * of each in the order of strcmp, as GNU make has it.  The directory of a
 * pattern is taken as it stands, and the last part of the pattern is
 * matched against the names in that directory.  A pattern with no
 * wildcard in it is a file's name, and is there if the file is */
static char *list_wildcards(const char *patterns) {
    struct words pats = {NULL, 0, 0};
    split_words(&pats, patterns);
    struct strbuf out = {NULL, 0, 0};
    for (int i = 0; i < pats.n; i++) {
        const char *pat = pats.v[i];
        const char *base = file_part(pat);
        size_t dirlen = (size_t)(base - pat);
        if (!strchr(base, '*') && !strchr(base, '?')) {
            struct malix_stat st;
            if (stat(pat, &st) == 0) {
                if (out.len) {
                    sb_putc(&out, ' ');
                }
                sb_puts(&out, pat);
            }
            continue;
        }
        /* the directory is the pattern up to its last slash */
        int fd = open(dirlen ? xstrndup(pat, dirlen - 1) : ".", O_RDONLY);
        if (fd < 0) {
            continue;
        }
        struct words found = {NULL, 0, 0};
        struct malix_dirent de;
        for (uint32_t k = 0; readdir(fd, k, &de) > 0; k++) {
            if (!glob_match(base, de.name)) {
                continue;
            }
            struct strbuf b = {NULL, 0, 0};
            sb_putn(&b, pat, dirlen);
            sb_puts(&b, de.name);
            words_add(&found, b.p, strlen(b.p));
        }
        close(fd);
        sort_words(&found);
        for (int k = 0; k < found.n; k++) {
            if (out.len) {
                sb_putc(&out, ' ');
            }
            sb_puts(&out, found.v[k]);
        }
    }
    return out.p ? out.p : xstrdup("");
}

/* An argument that must be a number, as the word functions take them.
 * WHICH names it, "first" or "second" */
static long arg_number(const struct words *args, int i, const char *fn, const char *which) {
    char *text = arg_text(args, i, NULL);
    const char *s = text;
    while (is_blank(*s)) {
        s++;
    }
    long sign = 1;
    if (*s == '-') {
        sign = -1;
        s++;
    } else if (*s == '+') {
        s++;
    }
    if (*s < '0' || *s > '9') {
        fatal(xstr3("non-numeric ", which, xstr3(" argument to '", fn, "' function")));
    }
    long v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    while (is_blank(*s)) {
        s++;
    }
    if (*s != '\0') {
        fatal(xstr3("non-numeric ", which, xstr3(" argument to '", fn, "' function")));
    }
    return sign * v;
}

enum {
    F_SUBST, F_PATSUBST, F_STRIP, F_FINDSTRING, F_FILTER, F_FILTER_OUT, F_SORT,
    F_WORD, F_WORDS, F_WORDLIST, F_FIRSTWORD, F_LASTWORD,
    F_DIR, F_NOTDIR, F_SUFFIX, F_BASENAME, F_ADDSUFFIX, F_ADDPREFIX, F_JOIN,
    F_WILDCARD, F_ABSPATH,
    F_IF, F_OR, F_AND, F_FOREACH,
    F_ERROR, F_WARNING, F_INFO,
};

static const struct {
    const char *name;
    int         id;
} functions[] = {
    {"subst", F_SUBST},       {"patsubst", F_PATSUBST},   {"strip", F_STRIP},
    {"findstring", F_FINDSTRING}, {"filter", F_FILTER},   {"filter-out", F_FILTER_OUT},
    {"sort", F_SORT},         {"word", F_WORD},           {"words", F_WORDS},
    {"wordlist", F_WORDLIST}, {"firstword", F_FIRSTWORD}, {"lastword", F_LASTWORD},
    {"dir", F_DIR},           {"notdir", F_NOTDIR},       {"suffix", F_SUFFIX},
    {"basename", F_BASENAME}, {"addsuffix", F_ADDSUFFIX}, {"addprefix", F_ADDPREFIX},
    {"join", F_JOIN},         {"wildcard", F_WILDCARD},   {"abspath", F_ABSPATH},
    {"if", F_IF},             {"or", F_OR},               {"and", F_AND},
    {"foreach", F_FOREACH},
    {"error", F_ERROR},       {"warning", F_WARNING},     {"info", F_INFO},
};

/* The functions of GNU make that have no place in this one: they run a
 * shell, or write the makefile as it is being read, or ask after things
 * this make does not keep */
static bool is_refused_function(const char *name, size_t namelen) {
    static const char *const refused[] = {
        "shell", "call", "eval", "origin", "flavor", "value", "realpath", "file", "guile",
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        if (strlen(refused[i]) == namelen && memcmp(refused[i], name, namelen) == 0) {
            return true;
        }
    }
    return false;
}

/* Whether NAME is a function here: one of this make's, or one of GNU
 * make's that this make refuses */
static bool is_function(const char *name, size_t namelen) {
    if (is_refused_function(name, namelen)) {
        return true;
    }
    for (size_t i = 0; i < sizeof(functions) / sizeof(functions[0]); i++) {
        if (strlen(functions[i].name) == namelen && memcmp(functions[i].name, name, namelen) == 0) {
            return true;
        }
    }
    return false;
}

/* Whether one of the PATTERNS, a % in it standing for a part, is a word */
static bool matches_any(const struct words *patterns, const char *word) {
    const char *stem;
    size_t stemlen;
    for (int i = 0; i < patterns->n; i++) {
        if (pattern_match(patterns->v[i], word, &stem, &stemlen)) {
            return true;
        }
    }
    return false;
}

/* The words of a list from FROM to TO, each counted from 0, the first of
 * them put first and a space between them */
static void put_word_list(struct strbuf *out, const struct words *w, int from, int to) {
    for (int i = from; i <= to && i < w->n; i++) {
        if (i > from) {
            sb_putc(out, ' ');
        }
        sb_puts(out, w->v[i]);
    }
}

/* A function called with ARGS: what it comes to is put in OUT.  NAME is a
 * function, as is_function says; one of GNU make's that this make refuses
 * is said so, and stops make */
static void call_function(struct strbuf *out, const char *name, size_t namelen, const char *args,
                          const struct auto_vars *av) {
    int fn = -1;
    for (size_t i = 0; i < sizeof(functions) / sizeof(functions[0]); i++) {
        if (strlen(functions[i].name) == namelen && memcmp(functions[i].name, name, namelen) == 0) {
            fn = functions[i].id;
        }
    }
    if (fn < 0) {
        fatal(xstr3("the '", xstrndup(name, namelen), "' function is not in this make"));
    }

    while (is_blank(*args)) {
        args++;
    }
    struct words a = {NULL, 0, 0};
    split_args(args, &a);

    char *t0;
    char *t1;
    struct words list = {NULL, 0, 0};
    struct words pats = {NULL, 0, 0};
    struct word_cursor c;
    const char *word;
    size_t len;
    const char *stem;
    size_t stemlen;
    switch (fn) {
    case F_SUBST: {
        /* what stands before each FROM changed to TO, an empty FROM
         * changing nothing */
        t0 = arg_text(&a, 0, av);
        t1 = arg_text(&a, 1, av);
        char *text = arg_text(&a, 2, av);
        const char *rest = text;
        if (*t0) {
            for (const char *hit = find_str(rest, t0); hit; hit = find_str(rest, t0)) {
                sb_putn(out, rest, (size_t)(hit - rest));
                sb_puts(out, t1);
                rest = hit + strlen(t0);
            }
        }
        sb_puts(out, rest);
        break;
    }
    case F_PATSUBST:
        t0 = arg_text(&a, 0, av);
        t1 = arg_text(&a, 1, av);
        c.p = arg_text(&a, 2, av);
        for (bool first = true; next_word(&c, &word, &len); first = false) {
            char *w = xstrndup(word, len);
            if (!first) {
                sb_putc(out, ' ');
            }
            if (pattern_match(t0, w, &stem, &stemlen)) {
                put_pattern(out, t1, stem, stemlen);
            } else {
                sb_puts(out, w);
            }
        }
        break;
    case F_STRIP:
        c.p = arg_text(&a, 0, av);
        for (bool first = true; next_word(&c, &word, &len); first = false) {
            if (!first) {
                sb_putc(out, ' ');
            }
            sb_putn(out, word, len);
        }
        break;
    case F_FINDSTRING:
        t0 = arg_text(&a, 0, av);
        if (find_str(arg_text(&a, 1, av), t0)) {
            sb_puts(out, t0);
        }
        break;
    case F_FILTER:
    case F_FILTER_OUT:
        split_words(&pats, arg_text(&a, 0, av));
        c.p = arg_text(&a, 1, av);
        for (bool first = true; next_word(&c, &word, &len);) {
            char *w = xstrndup(word, len);
            if (matches_any(&pats, w) != (fn == F_FILTER)) {
                continue;
            }
            if (!first) {
                sb_putc(out, ' ');
            }
            first = false;
            sb_puts(out, w);
        }
        break;
    case F_SORT:
        put_sorted(out, arg_text(&a, 0, av));
        break;
    case F_WORD: {
        long n = arg_number(&a, 0, "word", "first");
        if (n < 1) {
            fatal("first argument to 'word' function must be greater than 0");
        }
        split_words(&list, arg_text(&a, 1, av));
        if (n <= list.n) {
            sb_puts(out, list.v[n - 1]);
        }
        break;
    }
    case F_WORDS:
        split_words(&list, arg_text(&a, 0, av));
        sb_putint(out, list.n);
        break;
    case F_WORDLIST: {
        long from = arg_number(&a, 0, "wordlist", "first");
        long to = arg_number(&a, 1, "wordlist", "second");
        if (from < 1) {
            fatal("invalid first argument to 'wordlist' function");
        }
        split_words(&list, arg_text(&a, 2, av));
        put_word_list(out, &list, (int)from - 1, (int)to - 1);
        break;
    }
    case F_FIRSTWORD:
    case F_LASTWORD:
        split_words(&list, arg_text(&a, 0, av));
        if (list.n > 0) {
            sb_puts(out, list.v[fn == F_FIRSTWORD ? 0 : list.n - 1]);
        }
        break;
    case F_DIR:
        put_words(out, arg_text(&a, 0, av), WORDS_DIR);
        break;
    case F_NOTDIR:
        put_words(out, arg_text(&a, 0, av), WORDS_NOTDIR);
        break;
    case F_SUFFIX:
        put_words(out, arg_text(&a, 0, av), WORDS_SUFFIX);
        break;
    case F_BASENAME:
        put_words(out, arg_text(&a, 0, av), WORDS_BASENAME);
        break;
    case F_ADDSUFFIX:
    case F_ADDPREFIX:
        t0 = arg_text(&a, 0, av);
        c.p = arg_text(&a, 1, av);
        for (bool first = true; next_word(&c, &word, &len); first = false) {
            if (!first) {
                sb_putc(out, ' ');
            }
            if (fn == F_ADDPREFIX) {
                sb_puts(out, t0);
            }
            sb_putn(out, word, len);
            if (fn == F_ADDSUFFIX) {
                sb_puts(out, t0);
            }
        }
        break;
    case F_JOIN: {
        struct words right = {NULL, 0, 0};
        split_words(&list, arg_text(&a, 0, av));
        split_words(&right, arg_text(&a, 1, av));
        for (int i = 0; i < list.n || i < right.n; i++) {
            if (i > 0) {
                sb_putc(out, ' ');
            }
            if (i < list.n) {
                sb_puts(out, list.v[i]);
            }
            if (i < right.n) {
                sb_puts(out, right.v[i]);
            }
        }
        break;
    }
    case F_WILDCARD:
        sb_puts(out, list_wildcards(arg_text(&a, 0, av)));
        break;
    case F_ABSPATH:
        put_words(out, arg_text(&a, 0, av), WORDS_ABSPATH);
        break;
    case F_IF:
        /* the condition is read, and one only of the other two with it */
        t0 = arg_text(&a, 0, av);
        sb_puts(out, arg_text(&a, t0[0] ? 1 : 2, av));
        break;
    case F_OR:
        for (int i = 0; i < a.n; i++) {
            t0 = arg_text(&a, i, av);
            if (t0[0]) {
                sb_puts(out, t0);
                break;
            }
        }
        break;
    case F_AND:
        for (int i = 0; i < a.n; i++) {
            t0 = arg_text(&a, i, av);
            if (!t0[0]) {
                break;
            }
            if (i == a.n - 1) {
                sb_puts(out, t0);
            }
        }
        break;
    case F_FOREACH: {
        /* TEXT read once for each word of LIST, the variable standing for
         * that word; what the variable was is put back after */
        char *var = arg_text(&a, 0, av);
        size_t varlen = strlen(var);
        struct var *saved = find_var(var, varlen);
        bool had = saved && !saved->gone;
        struct var old;
        if (had) {
            old = *saved;
        }
        struct words items = {NULL, 0, 0};
        split_words(&items, arg_text(&a, 1, av));
        const char *text = a.n > 2 ? a.v[2] : "";
        for (int i = 0; i < items.n; i++) {
            set_var(var, varlen, xstrdup(items.v[i]), FLAVOR_SIMPLE, ORIGIN_AUTOMATIC);
            if (i > 0) {
                sb_putc(out, ' ');
            }
            expand_into(out, text, av);
        }
        if (had) {
            *saved = old;
        } else if (saved) {
            saved->gone = true;
        }
        break;
    }
    case F_ERROR:
        fatal(arg_text(&a, 0, av));
    case F_WARNING:
        dprintf(STDERR_FILENO, "%s:%d: %s\n", cur_file, cur_lineno, arg_text(&a, 0, av));
        break;
    case F_INFO:
        printf("%s\n", arg_text(&a, 0, av));
        break;
    }
}

/* ---- rules and files ---- */

struct ilist {
    int *v;
    int  n;
    int  cap;
};

static void ilist_add(struct ilist *l, int value) {
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 4;
        int *nv = (int *)xmalloc((size_t)cap * sizeof(int));
        if (l->v) {
            memcpy(nv, l->v, (size_t)l->n * sizeof(int));
        }
        l->v = nv;
        l->cap = cap;
    }
    l->v[l->n++] = value;
}

/* One line of a recipe, as it was written, with the line it stands on */
struct recipe_line {
    char *text;
    int   line;
};

struct rule {
    struct words targets;      /* as the makefile names them, read once here */
    struct words prereqs;      /* the normal prerequisites */
    struct words orderonly;    /* after the |: they only have to be there */
    struct recipe_line *recipe;
    int           nrecipe;
    int           reccap;
    const char   *file;        /* and the line of its targets, for what is said of it */
    int           line;
    bool          pattern;     /* a % in a target: one rule for every file that fits */
};

static struct rule **rules;
static int nrules;
static int caprules;

/* A file the makefile speaks of, as a target, as a prerequisite, or by being
 * asked after.  The rules are kept by number: the table of them grows */
struct file {
    char   *name;
    size_t  namelen;
    struct file *next;         /* the next file of its bucket */
    struct ilist rules;        /* the explicit rules that have it as a target */
    int     pattern_rule;      /* the pattern rule its recipe comes from, or -1 */
    char   *stem;              /* what that rule's % stood for */
    int     recipe_rule;       /* the rule its recipe comes from, or -1 */
    struct words prereqs;      /* of the rule with the recipe first, then the rest */
    struct words orderonly;
    struct words prereqs_all;  /* the same with a prerequisite named twice in it twice */
    struct words orderonly_all;
    bool    phony;
    bool    mentioned;         /* named by the makefile, and not only asked after */
    bool    prepared;
    bool    stat_done;
    bool    exists;
    uint64_t mtime;
    bool    remade;            /* its recipe ran in this make, or would have under -n */
    bool    failed_itself;     /* its own recipe failed, and not only a prerequisite's */
    int     state;             /* FS_ below */
};

enum {
    FS_UNKNOWN,
    FS_UPDATING,
    FS_UPDATED,
    FS_FAILED,
};

#define FILE_BUCKETS 1024

static struct file *file_table[FILE_BUCKETS];

static unsigned file_hash(const char *s, size_t n) {
    unsigned h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)s[i];
        h *= 16777619u;
    }
    return h & (FILE_BUCKETS - 1);
}

/* The file of a name, made a note of if there was none */
static struct file *file_get(const char *name, size_t namelen) {
    unsigned h = file_hash(name, namelen);
    for (struct file *f = file_table[h]; f; f = f->next) {
        if (f->namelen == namelen && memcmp(f->name, name, namelen) == 0) {
            return f;
        }
    }
    struct file *f = (struct file *)xmalloc(sizeof(*f));
    memset(f, 0, sizeof(*f));
    f->name = xstrndup(name, namelen);
    f->namelen = namelen;
    f->pattern_rule = -1;
    f->recipe_rule = -1;
    f->next = file_table[h];
    file_table[h] = f;
    return f;
}

static struct file *file_named(const char *name) {
    return file_get(name, strlen(name));
}

/* What is said of a file's time, and whether it is there */
static void file_stat(struct file *f) {
    struct malix_stat st;
    f->stat_done = true;
    if (stat(f->name, &st) == 0) {
        f->exists = true;
        f->mtime = st.mtime_ns;
    } else {
        f->exists = false;
        f->mtime = 0;
    }
}

/* The special targets, which say how other targets are made and are no
 * targets themselves */
enum {
    ST_PHONY, ST_SILENT, ST_IGNORE, ST_DELETE_ON_ERROR, ST_SUFFIXES,
    ST_SECONDARY, ST_PRECIOUS, ST_INTERMEDIATE, ST_NOTPARALLEL, ST_POSIX,
};

static const struct {
    const char *name;
    int         id;
} special_targets[] = {
    {".PHONY", ST_PHONY},           {".SILENT", ST_SILENT},
    {".IGNORE", ST_IGNORE},         {".DELETE_ON_ERROR", ST_DELETE_ON_ERROR},
    {".SUFFIXES", ST_SUFFIXES},     {".SECONDARY", ST_SECONDARY},
    {".PRECIOUS", ST_PRECIOUS},     {".INTERMEDIATE", ST_INTERMEDIATE},
    {".NOTPARALLEL", ST_NOTPARALLEL}, {".POSIX", ST_POSIX},
};

/* The special targets of GNU make that would mean something here and are
 * not in this make */
static bool is_refused_target(const char *name) {
    static const char *const refused[] = {
        ".DEFAULT", ".ONESHELL", ".EXPORT_ALL_VARIABLES", ".NOTINTERMEDIATE",
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        if (strcmp(refused[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static bool all_silent;           /* .SILENT with no prerequisites */
static bool delete_on_error;      /* .DELETE_ON_ERROR */

static int special_target(const char *name) {
    for (size_t i = 0; i < sizeof(special_targets) / sizeof(special_targets[0]); i++) {
        if (strcmp(special_targets[i].name, name) == 0) {
            return special_targets[i].id;
        }
    }
    return -1;
}

/* The first target of the makefile that is a goal to build by default */
static struct file *default_goal;
static bool default_goal_set;

/* The reader of the makefile being read, for a rule to say a recipe follows it, and
 * the rule whose recipe the next recipe lines are part of */
static struct reader *cur_reader;
static struct rule *open_rule;

/* The directives of GNU make that are not in this one: they bring in other
 * makefiles, or read lines by a condition, or name a variable in more
 * ways, or hand variables to a shell's children */
static bool is_refused_directive(const char *word) {
    static const char *const refused[] = {
        "include", "-include", "sinclude", "ifeq", "ifneq", "ifdef", "ifndef",
        "else", "endif", "define", "endef", "export", "unexport", "override",
        "undefine", "vpath", "load",
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        if (strcmp(refused[i], word) == 0) {
            return true;
        }
    }
    return false;
}

/* A line added to a rule's recipe.  A target that has a recipe from an
 * earlier rule keeps the later one, as in GNU make, and that is said */
static void add_recipe_line(struct rule *r, const char *text, int lineno) {
    /* a pattern rule is one of several that may make a file: the first
     * whose prerequisites are there is taken, and none overrides another */
    if (r->nrecipe == 0 && !r->pattern) {
        for (int i = 0; i < r->targets.n; i++) {
            struct file *f = file_named(r->targets.v[i]);
            for (int k = 0; k < f->rules.n; k++) {
                struct rule *other = rules[f->rules.v[k]];
                if (other != r && other->nrecipe > 0) {
                    dprintf(STDERR_FILENO, "%s:%d: warning: overriding recipe for target '%s'\n",
                            cur_file, cur_lineno, f->name);
                    dprintf(STDERR_FILENO, "%s:%d: warning: ignoring old recipe for target '%s'\n",
                            other->file, other->recipe[0].line, f->name);
                }
            }
        }
    }
    if (r->nrecipe == r->reccap) {
        int cap = r->reccap ? r->reccap * 2 : 4;
        struct recipe_line *nv = (struct recipe_line *)xmalloc((size_t)cap * sizeof(struct recipe_line));
        if (r->recipe) {
            memcpy(nv, r->recipe, (size_t)r->nrecipe * sizeof(struct recipe_line));
        }
        r->recipe = nv;
        r->reccap = cap;
    }
    r->recipe[r->nrecipe].text = xstrdup(text);
    r->recipe[r->nrecipe].line = lineno;
    r->nrecipe++;
}

/* A rule read: the line has its targets, a colon, its prerequisites, and
 * perhaps a first recipe line after a semicolon.  The targets and the
 * prerequisites are read now; the recipe is read when it runs */
static void parse_rule(const char *line, int lineno, bool has_semicolon, const char *first_recipe) {
    char *text = expand_str(line, NULL);
    size_t colon = top_level(text, ':');
    if (colon == NONE) {
        bool blank = true;
        for (const char *p = text; *p; p++) {
            if (!is_blank(*p)) {
                blank = false;
            }
        }
        if (blank) {
            return;
        }
        fatal("missing separator");
    }
    if (text[colon + 1] == ':') {
        fatal("double-colon rules are not in this make");
    }

    struct rule *r = (struct rule *)xmalloc(sizeof(*r));
    memset(r, 0, sizeof(*r));
    r->file = cur_file;
    r->line = lineno;
    split_words(&r->targets, xstrndup(text, colon));

    /* the prerequisites: the normal ones, and after a | the ones that only
     * order */
    const char *deps = text + colon + 1;
    size_t bar = 0;
    for (; deps[bar]; bar++) {
        if (deps[bar] == '|') {
            break;
        }
    }
    split_words(&r->prereqs, xstrndup(deps, bar));
    if (deps[bar] == '|') {
        split_words(&r->orderonly, deps + bar + 1);
    }

    bool any_pattern = false;
    for (int i = 0; i < r->targets.n; i++) {
        if (strchr(r->targets.v[i], '%')) {
            any_pattern = true;
        }
    }
    r->pattern = any_pattern;

    if (nrules == caprules) {
        caprules = caprules ? caprules * 2 : 32;
        struct rule **nv = (struct rule **)xmalloc((size_t)caprules * sizeof(struct rule *));
        if (rules) {
            memcpy(nv, rules, (size_t)nrules * sizeof(struct rule *));
        }
        rules = nv;
    }
    rules[nrules++] = r;

    for (int i = 0; i < r->targets.n; i++) {
        const char *t = r->targets.v[i];
        if (r->pattern) {
            /* no file of itself: found by the files that fit it */
            continue;
        }
        int st = special_target(t);
        if (st >= 0) {
            if (st == ST_PHONY) {
                for (int k = 0; k < r->prereqs.n; k++) {
                    file_named(r->prereqs.v[k])->phony = true;
                }
            } else if (st == ST_SUFFIXES && r->prereqs.n > 0) {
                fatal("suffix rules are not in this make");
            } else if (st == ST_SILENT && r->prereqs.n == 0) {
                all_silent = true;
            } else if (st == ST_DELETE_ON_ERROR) {
                delete_on_error = true;
            }
            /* .IGNORE, .SECONDARY, .PRECIOUS, .INTERMEDIATE and
             * .NOTPARALLEL keep files make would delete, or run at once,
             * or make again: this make does none of that to begin with */
            continue;
        }
        if (is_refused_target(t)) {
            fatal(xstr3("the '", t, "' target is not in this make"));
        }
        struct file *f = file_named(t);
        f->mentioned = true;
        ilist_add(&f->rules, nrules - 1);
        if (!default_goal_set && !r->pattern && t[0] != '.') {
            default_goal = f;
            default_goal_set = true;
        }
    }
    for (int i = 0; i < r->prereqs.n; i++) {
        file_named(r->prereqs.v[i])->mentioned = true;
    }
    for (int i = 0; i < r->orderonly.n; i++) {
        file_named(r->orderonly.v[i])->mentioned = true;
    }

    if (r->targets.n == 0) {
        return;
    }
    /* what a tab begins on the next line is a line of this rule's recipe */
    if (cur_reader) {
        cur_reader->in_recipe = true;
    }
    open_rule = r;
    if (has_semicolon) {
        add_recipe_line(r, first_recipe, lineno);
    }
}

/* A makefile read: each of its lines is a variable's assignment, a rule,
 * or a recipe line of the rule before it.  A line that is none of them is
 * read for what it says, as a line of function calls */
static void read_makefile(const char *name) {
    char *text = read_file(name);
    if (!text) {
        dprintf(STDERR_FILENO, "make: %s: No such file or directory\n", name);
        dprintf(STDERR_FILENO, "make: *** No rule to make target '%s'.  Stop.\n", name);
        leave_directory();
        exit(2);
    }
    char *list = expand_str("$(MAKEFILE_LIST)", NULL);
    set_var("MAKEFILE_LIST", strlen("MAKEFILE_LIST"),
            list[0] ? xstr3(list, " ", name) : xstrdup(name), FLAVOR_SIMPLE, ORIGIN_DEFAULT);

    cur_file = name;
    cur_lineno = 1;
    struct reader rd = {text, text + strlen(text), 1, false};
    cur_reader = &rd;
    open_rule = NULL;
    for (;;) {
        int lineno;
        bool recipe;
        char *line = next_line(&rd, &lineno, &recipe);
        if (!line) {
            break;
        }
        cur_lineno = lineno;
        if (recipe) {
            if (!open_rule) {
                fatal("recipe commences before first target");
            }
            add_recipe_line(open_rule, line, lineno);
            continue;
        }

        /* the first word may be a directive, unless a colon makes it a
         * target of that name */
        size_t w = (size_t)(first_blank(line) - line);
        char *word = xstrndup(line, w);
        if (line[w] != ':' && is_refused_directive(word)) {
            fatal(xstr3("the '", word, "' directive is not in this make"));
        }

        char *vname;
        char op;
        const char *value;
        if (parse_assignment(line, &vname, &op, &value)) {
            char *resolved = expand_str(vname, NULL);
            assign_variable(resolved, op, value, ORIGIN_FILE);
            continue;
        }

        /* a rule: what stands before a semicolon is the rule, and what
         * stands after it is the first line of its recipe */
        size_t semi = top_level(line, ';');
        if (semi == NONE) {
            parse_rule(line, lineno, false, NULL);
        } else {
            parse_rule(xstrndup(line, semi), lineno, true, line + semi + 1);
        }
    }
    cur_reader = NULL;
    open_rule = NULL;
}

/* ---- what makes a file ---- */

/* Whether a pattern with a % in it is a file's name, and what the % stood
 * for.  A pattern with a slash in it is taken against the whole name; one
 * without against the name's own part, and the directory before that part
 * is told of apart, to go before the prerequisites made from the pattern */
static bool target_match(const char *pattern, const char *name, const char **stem, size_t *stemlen,
                         size_t *dirlen) {
    *dirlen = 0;
    const char *against = name;
    if (!strchr(pattern, '/')) {
        against = file_part(name);
        *dirlen = (size_t)(against - name);
    }
    return pattern_match(pattern, against, stem, stemlen);
}

/* A prerequisite pattern with the stem where its % was: the stem as it is
 * when the pattern has a slash, and with the target's directory before it
 * when it has none */
static char *fill_pattern(const char *pattern, const char *stem, size_t stemlen, size_t dirlen,
                          const char *name) {
    struct strbuf b = {NULL, 0, 0};
    if (!strchr(pattern, '/')) {
        sb_putn(&b, name, dirlen);
    }
    put_pattern(&b, pattern, stem, stemlen);
    return b.p ? b.p : xstrdup("");
}

static bool can_make(const char *name, int depth);

/* The pattern rule that makes NAME: of the rules that fit, the one with
 * the shortest stem is taken first, and then the others in their order,
 * and the first whose prerequisites are there, or named by the makefile,
 * or made by a pattern rule of a step further, is the one.  What its
 * prerequisites come to, and its stem, are passed out to whoever asks.
 * -1 when no rule makes the file */
static int find_pattern_rule(const char *name, int depth, struct words *deps_out, struct words *order_out,
                             char **stem_out) {
    int *cand = (int *)xmalloc((size_t)(nrules + 1) * sizeof(int));
    size_t *stemlens = (size_t *)xmalloc((size_t)(nrules + 1) * sizeof(size_t));
    int n = 0;
    const char *stem;
    size_t stemlen;
    size_t dirlen;
    for (int i = 0; i < nrules; i++) {
        struct rule *r = rules[i];
        if (!r->pattern || r->nrecipe == 0) {
            continue;
        }
        for (int t = 0; t < r->targets.n; t++) {
            if (target_match(r->targets.v[t], name, &stem, &stemlen, &dirlen)) {
                cand[n] = i;
                stemlens[n] = stemlen;
                n++;
                break;
            }
        }
    }
    /* by the length of the stem, the rule read first among equals */
    for (int i = 1; i < n; i++) {
        int key = cand[i];
        size_t klen = stemlens[i];
        int j = i - 1;
        while (j >= 0 && stemlens[j] > klen) {
            cand[j + 1] = cand[j];
            stemlens[j + 1] = stemlens[j];
            j--;
        }
        cand[j + 1] = key;
        stemlens[j + 1] = klen;
    }

    for (int c = 0; c < n; c++) {
        struct rule *r = rules[cand[c]];
        for (int t = 0; t < r->targets.n; t++) {
            if (!target_match(r->targets.v[t], name, &stem, &stemlen, &dirlen)) {
                continue;
            }
            bool fits = true;
            struct words deps = {NULL, 0, 0};
            struct words order = {NULL, 0, 0};
            for (int k = 0; k < r->prereqs.n && fits; k++) {
                char *dep = fill_pattern(r->prereqs.v[k], stem, stemlen, dirlen, name);
                if (dep[0] == '\0') {
                    continue;
                }
                if (can_make(dep, depth + 1)) {
                    words_add(&deps, dep, strlen(dep));
                } else {
                    fits = false;
                }
            }
            if (!fits) {
                break;
            }
            for (int k = 0; k < r->orderonly.n; k++) {
                char *dep = fill_pattern(r->orderonly.v[k], stem, stemlen, dirlen, name);
                if (dep[0] != '\0') {
                    words_add(&order, dep, strlen(dep));
                }
            }
            if (deps_out) {
                for (int k = 0; k < deps.n; k++) {
                    words_add(deps_out, deps.v[k], strlen(deps.v[k]));
                }
            }
            if (order_out) {
                for (int k = 0; k < order.n; k++) {
                    words_add(order_out, order.v[k], strlen(order.v[k]));
                }
            }
            if (stem_out) {
                /* $*: the stem, with the target's directory before it when
                 * the pattern was taken against the name's own part */
                char *s = fill_pattern("%", stem, stemlen, dirlen, name);
                *stem_out = s;
            }
            return cand[c];
        }
    }
    return -1;
}

/* Whether a file can be counted on for a pattern rule to be taken: it is
 * on the disk, or the makefile names it, or a pattern rule makes it.  The
 * search for a rule stops a few steps down, where a rule would be found
 * only by making a file to make a file to make the file */
static bool can_make(const char *name, int depth) {
    struct file *f = file_named(name);
    if (!f->stat_done) {
        file_stat(f);
    }
    if (f->exists || f->mentioned) {
        return true;
    }
    if (depth >= 8) {
        return false;
    }
    return find_pattern_rule(name, depth, NULL, NULL, NULL) >= 0;
}

/* A prerequisite of a file's: once in the list the file is made from,
 * each time in the list that keeps the repeats */
static void add_prereq(struct file *f, const char *name, bool orderonly) {
    struct words *all = orderonly ? &f->orderonly_all : &f->prereqs_all;
    struct words *once = orderonly ? &f->orderonly : &f->prereqs;
    words_add(all, name, strlen(name));
    for (int i = 0; i < once->n; i++) {
        if (strcmp(once->v[i], name) == 0) {
            return;
        }
    }
    words_add(once, name, strlen(name));
}

/* What makes a file is settled once: the rule its recipe comes from, an
 * explicit rule's or a pattern rule's, and its prerequisites, the ones of
 * that rule first and then those of its other rules in their order */
static void prepare_file(struct file *f) {
    if (f->prepared) {
        return;
    }
    f->prepared = true;
    if (!f->stat_done) {
        file_stat(f);
    }

    /* the recipe: of the last of its rules that has one */
    for (int i = 0; i < f->rules.n; i++) {
        if (rules[f->rules.v[i]]->nrecipe > 0) {
            f->recipe_rule = f->rules.v[i];
        }
    }
    if (f->recipe_rule >= 0) {
        struct rule *r = rules[f->recipe_rule];
        for (int k = 0; k < r->prereqs.n; k++) {
            add_prereq(f, r->prereqs.v[k], false);
        }
        for (int k = 0; k < r->orderonly.n; k++) {
            add_prereq(f, r->orderonly.v[k], true);
        }
    } else if (!f->phony) {
        /* no recipe of its own, and not a target that is never a file: a
         * pattern rule may make it */
        struct words deps = {NULL, 0, 0};
        struct words order = {NULL, 0, 0};
        char *stem = NULL;
        int p = find_pattern_rule(f->name, 0, &deps, &order, &stem);
        if (p >= 0) {
            f->pattern_rule = p;
            f->recipe_rule = p;
            f->stem = stem;
            for (int k = 0; k < deps.n; k++) {
                add_prereq(f, deps.v[k], false);
            }
            for (int k = 0; k < order.n; k++) {
                add_prereq(f, order.v[k], true);
            }
        }
    }

    for (int i = 0; i < f->rules.n; i++) {
        int ri = f->rules.v[i];
        if (ri == f->recipe_rule && f->pattern_rule < 0) {
            continue;
        }
        struct rule *r = rules[ri];
        for (int k = 0; k < r->prereqs.n; k++) {
            add_prereq(f, r->prereqs.v[k], false);
        }
        for (int k = 0; k < r->orderonly.n; k++) {
            add_prereq(f, r->orderonly.v[k], true);
        }
    }
}

/* ---- making a file ---- */

static unsigned long remade_count;   /* the recipes run in this make, or printed under -n */
static bool question_yes;            /* under -q: something is out of date */
static bool some_failed;             /* under -k: something could not be made */

static volatile bool interrupted;
static volatile int interrupt_signal;

static void on_signal(int sig) {
    interrupted = true;
    interrupt_signal = sig;
}

/* What stops the making, said with make's own name; make says where it
 * leaves, and leaves */
static void build_fatal(const char *msg) __attribute__((noreturn));

static void build_fatal(const char *msg) {
    dprintf(STDERR_FILENO, "make: *** %s.  Stop.\n", msg);
    leave_directory();
    exit(2);
}

/* A target that no rule makes: it stops make, or under -k it is only said
 * of, and the file is left as one that could not be made */
static bool no_rule_for(const char *target, const char *needed_by) {
    char *msg = needed_by ? xstr3("No rule to make target '", target,
                                  xstr3("', needed by '", needed_by, "'"))
                          : xstr3("No rule to make target '", target, "'");
    if (opt_keep_going) {
        dprintf(STDERR_FILENO, "make: *** %s.\n", msg);
        return false;
    }
    build_fatal(msg);
}

/* Whether S stands on the break at the end of a line of a recipe line */
static bool is_line_break(const char *s) {
    return s[0] == '\\' && s[1] == '\n';
}

/* The words a recipe line runs as: cut where blanks stand outside quotes,
 * a quote keeping what is in it together, and a backslash before a
 * character keeping that character as it is.  The break at the end of a
 * line is as a shell takes it, in a quote or out: nothing */
static void split_command(const char *s, struct words *argv) {
    while (*s) {
        while (is_blank(*s) || is_line_break(s)) {
            s += is_line_break(s) ? 2 : 1;
        }
        /* a word beginning with # is a comment to the end of the line, as
         * the shell would read it */
        if (*s == '\0' || *s == '#') {
            break;
        }
        struct strbuf w = {NULL, 0, 0};
        while (*s && !is_blank(*s)) {
            if (*s == '\'') {
                s++;
                while (*s && *s != '\'') {
                    sb_putc(&w, *s++);
                }
                if (*s == '\'') {
                    s++;
                }
            } else if (*s == '"') {
                s++;
                while (*s && *s != '"') {
                    if (is_line_break(s)) {
                        s += 2;
                        continue;
                    }
                    if (*s == '\\' && (s[1] == '"' || s[1] == '\\' || s[1] == '$' || s[1] == '`')) {
                        s++;
                    }
                    sb_putc(&w, *s++);
                }
                if (*s == '"') {
                    s++;
                }
            } else if (is_line_break(s)) {
                s += 2;
            } else if (*s == '\\' && s[1] != '\0') {
                sb_putc(&w, s[1]);
                s += 2;
            } else {
                sb_putc(&w, *s++);
            }
        }
        words_add(argv, w.p ? w.p : "", strlen(w.p ? w.p : ""));
    }
}

/* The words that, first in a recipe line, a shell would read and no
 * program is: the commands built into it, and the words that begin and end
 * its compound commands */
static bool is_shell_word(const char *w) {
    static const char *const shell[] = {
        ".", ":", "[", "alias", "bg", "break", "case", "cd", "command", "continue",
        "eval", "exec", "exit", "export", "false", "fg", "fi", "for", "function",
        "if", "in", "jobs", "local", "read", "return", "set", "shift", "source",
        "test", "then", "trap", "true", "type", "umask", "unset", "until", "wait",
        "while",
    };
    for (size_t i = 0; i < sizeof(shell) / sizeof(shell[0]); i++) {
        if (strcmp(shell[i], w) == 0) {
            return true;
        }
    }
    return false;
}

/* A recipe line as a command to run, or the word of why it cannot be one
 * here: there is no shell to read a pipe, a redirection, a variable, a
 * directory changed in the middle, or several commands on one line */
static char *check_command(const struct words *argv) {
    static const char metachars[] = "|&;<>()`";
    for (int i = 0; i < argv->n; i++) {
        for (const char *p = argv->v[i]; *p; p++) {
            if (strchr(metachars, *p)) {
                return xstr3("'", xstrndup(p, 1), "' is for a shell, and recipes here run one command each, with no shell");
            }
            if (*p == '$') {
                return xstrdup("a $ in a recipe is read by a shell, and recipes here run with no shell");
            }
        }
    }
    const char *first = argv->v[0];
    for (const char *p = first; *p; p++) {
        if (*p == '=') {
            return xstr3("'", first, "' sets a variable of a shell, and recipes here run with no shell");
        }
    }
    if (is_shell_word(first)) {
        if (strcmp(first, "cd") == 0) {
            return xstrdup("'cd' is a command of the shell, and recipes here run with no shell: make -C DIR builds in DIR");
        }
        return xstr3("'", first, "' is a command of the shell, and recipes here run with no shell");
    }
    return NULL;
}

/* The line a recipe was written on, and the rule's file and target, as the
 * messages of a failed recipe name them */
static void say_recipe_error(const char *file, int line, const char *target, const char *what) {
    dprintf(STDERR_FILENO, "make: *** [%s:%d: %s] %s\n", file, line, target, what);
}

/* A file that a failed recipe had begun to write is taken away, so that
 * the next make makes it again, and not takes it for made */
static void delete_target_file(struct file *f, uint64_t mtime_before, bool existed_before) {
    struct malix_stat st;
    if (f->phony || stat(f->name, &st) != 0) {
        return;
    }
    if (existed_before && st.mtime_ns == mtime_before) {
        return;
    }
    if (unlink(f->name) == 0) {
        dprintf(STDERR_FILENO, "make: *** Deleting file '%s'\n", f->name);
    }
    file_stat(f);
}

/* How a program's death by a signal is said, as GNU make says it.  NULL
 * for a signal no one has named here: its number is said then */
static const char *signal_description(int sig) {
    switch (sig) {
    case SIGHUP:  return "Hangup";
    case SIGINT:  return "Interrupt";
    case SIGQUIT: return "Quit";
    case 4:       return "Illegal instruction";
    case 5:       return "Trace/breakpoint trap";
    case 6:       return "Aborted";
    case 7:       return "Bus error";
    case 8:       return "Floating point exception";
    case SIGKILL: return "Killed";
    case 10:      return "User defined signal 1";
    case SIGSEGV: return "Segmentation fault";
    case 12:      return "User defined signal 2";
    case SIGPIPE: return "Broken pipe";
    case 14:      return "Alarm clock";
    case SIGTERM: return "Terminated";
    default:      return NULL;
    }
}

/* The recipe of FILE run, a line at a time: false when one went wrong and
 * -k lets make go on.  The line that goes wrong is said of, and the file
 * is left as one that could not be made */
static bool run_recipe(struct file *f, const struct words *newer) {
    struct rule *r = rules[f->recipe_rule];
    struct auto_vars av;
    av.set = true;
    av.target = f->name;
    av.first = f->prereqs.n > 0 ? f->prereqs.v[0] : "";
    av.deps = join_words(&f->prereqs, " ");
    av.deps_all = join_words(&f->prereqs_all, " ");
    av.newer = join_words(newer, " ");
    av.stem = f->stem ? f->stem : "";
    av.orderonly = join_words(&f->orderonly, " ");
    bool silent = opt_silent || all_silent;

    for (int i = 0; i < r->nrecipe; i++) {
        struct recipe_line *rl = &r->recipe[i];
        cur_file = r->file;
        cur_lineno = rl->line;
        char *text = expand_str(rl->text, &av);

        /* what stands before the command says how the line is taken */
        const char *cmd = text;
        bool no_echo = false;
        bool ignore_errors = false;
        bool run_under_n = false;
        for (;;) {
            while (is_blank(*cmd)) {
                cmd++;
            }
            if (*cmd == '@') {
                no_echo = true;
            } else if (*cmd == '-') {
                ignore_errors = true;
            } else if (*cmd == '+') {
                run_under_n = true;
            } else {
                break;
            }
            cmd++;
        }
        if (*cmd == '\0') {
            continue;
        }
        /* a comment, which the shell a recipe goes to would pass over */
        if (*cmd == '#') {
            if (!silent && !no_echo && !opt_question) {
                printf("%s\n", cmd);
            }
            continue;
        }
        /* under -n every line is told of, the quiet ones too */
        if (!silent && (!no_echo || opt_dry_run) && !opt_question) {
            printf("%s\n", cmd);
        }
        if (opt_question || (opt_dry_run && !run_under_n)) {
            continue;
        }

        struct words argv = {NULL, 0, 0};
        split_command(cmd, &argv);
        char *why = argv.n > 0 ? check_command(&argv) : NULL;
        if (why) {
            dprintf(STDERR_FILENO, "make: %s\n", why);
            say_recipe_error(r->file, rl->line, f->name, "Error 2");
            return false;
        }
        if (argv.n == 0) {
            continue;
        }
        /* a program by its own name is one of /bin: there is no PATH */
        char **args = (char **)xmalloc((size_t)(argv.n + 1) * sizeof(char *));
        for (int k = 1; k < argv.n; k++) {
            args[k] = argv.v[k];
        }
        args[0] = strchr(argv.v[0], '/') ? argv.v[0] : xstr3("/bin/", argv.v[0], "");
        args[argv.n] = NULL;

        uint64_t mtime_before = f->mtime;
        bool existed_before = f->exists;
        pid_t pid = fork();
        if (pid == 0) {
            exec(args[0], args);
            dprintf(STDERR_FILENO, "make: %s: No such file or directory\n", argv.v[0]);
            exit(127);
        }
        if (pid < 0) {
            dprintf(STDERR_FILENO, "make: fork: not enough memory\n");
            exit(2);
        }
        int st = 0;
        while (waitpid(pid, &st, 0) < 0) {
        }
        int code;
        const char *signal_name = NULL;
        if (WIFEXITED(st)) {
            code = WEXITSTATUS(st);
        } else if (WIFSIGNALED(st)) {
            code = 128 + WTERMSIG(st);
            signal_name = signal_description(WTERMSIG(st));
        } else {
            code = 2;
        }

        if (interrupted) {
            /* Ctrl-C on the terminal reached make and its child alike: the
             * file the recipe had begun is taken away, and make stops */
            delete_target_file(f, mtime_before, existed_before);
            say_recipe_error(r->file, rl->line, f->name,
                             interrupt_signal == SIGTERM ? "Terminated" : "Interrupt");
            leave_directory();
            exit(2);
        }
        if (code == 0) {
            continue;
        }
        char *error;
        if (signal_name) {
            error = xstrdup(signal_name);
        } else {
            struct strbuf b = {NULL, 0, 0};
            sb_puts(&b, "Error ");
            sb_putint(&b, code);
            error = b.p ? b.p : xstrdup("Error");
        }
        if (ignore_errors) {
            dprintf(STDERR_FILENO, "make: [%s:%d: %s] %s (ignored)\n", r->file, rl->line, f->name, error);
            continue;
        }
        if (delete_on_error) {
            say_recipe_error(r->file, rl->line, f->name, error);
            delete_target_file(f, mtime_before, existed_before);
        } else {
            say_recipe_error(r->file, rl->line, f->name, error);
        }
        if (!opt_keep_going) {
            leave_directory();
            exit(2);
        }
        return false;
    }
    return true;
}

/* Bring FILE up to date, making what it is made from first: false when it
 * could not be.  NEEDED_BY is the file that asked for it, for what is said
 * when nothing makes it */
static bool update_file(struct file *f, const char *needed_by) {
    if (f->state == FS_UPDATED) {
        return true;
    }
    if (f->state == FS_FAILED) {
        return false;
    }
    if (f->state == FS_UPDATING) {
        /* the file asked for is waiting on the one asking: that
         * prerequisite is dropped, and the rest goes on */
        dprintf(STDERR_FILENO, "make: Circular %s <- %s dependency dropped.\n", needed_by, f->name);
        return true;
    }
    f->state = FS_UPDATING;
    prepare_file(f);

    if (f->recipe_rule < 0 && f->rules.n == 0 && f->prereqs.n == 0 && f->orderonly.n == 0) {
        if (!f->exists && !f->phony) {
            if (!no_rule_for(f->name, needed_by)) {
                f->state = FS_FAILED;
                f->failed_itself = true;
                some_failed = true;
                return false;
            }
        }
        /* a file that is there, or a target that is nothing but a name,
         * with nothing to make of it */
        f->state = FS_UPDATED;
        return true;
    }

    /* the prerequisites, each made first; the ones newer than the file
     * are remembered, as a file that does not exist has all of them newer */
    bool ok = true;
    struct words newer = {NULL, 0, 0};
    for (int i = 0; i < f->prereqs.n; i++) {
        struct file *p = file_named(f->prereqs.v[i]);
        if (!update_file(p, f->name)) {
            /* under -k the rest are made all the same, as much as can be */
            ok = false;
            continue;
        }
        if (p->remade || !p->exists || !f->exists || p->mtime > f->mtime) {
            words_add(&newer, p->name, strlen(p->name));
        }
    }
    for (int i = 0; i < f->orderonly.n && ok; i++) {
        struct file *p = file_named(f->orderonly.v[i]);
        if (!update_file(p, f->name)) {
            ok = false;
        }
    }
    if (!ok) {
        f->state = FS_FAILED;
        some_failed = true;
        return false;
    }

    bool must = f->phony || !f->exists || opt_always || newer.n > 0;
    if (opt_question) {
        if (must) {
            question_yes = true;
        }
    } else if (must && f->recipe_rule >= 0) {
        if (!run_recipe(f, &newer)) {
            f->state = FS_FAILED;
            f->failed_itself = true;
            some_failed = true;
            return false;
        }
        f->remade = true;
        remade_count++;
        if (!opt_dry_run) {
            file_stat(f);
        }
    }
    f->state = FS_UPDATED;
    return true;
}

/* ---- the goals ---- */

/* What is said of a goal when nothing came of it: a target with a recipe
 * was up to date, and one without had nothing to do */
static void say_nothing_done(const struct file *f) {
    if (opt_silent || opt_question) {
        return;
    }
    if (f->recipe_rule >= 0 && !f->phony) {
        printf("make: '%s' is up to date.\n", f->name);
    } else {
        printf("make: Nothing to be done for '%s'.\n", f->name);
    }
}

static void build_all_goals(void) {
    struct words goals = {NULL, 0, 0};
    if (cmdline_goals.n > 0) {
        for (int i = 0; i < cmdline_goals.n; i++) {
            words_add(&goals, cmdline_goals.v[i], strlen(cmdline_goals.v[i]));
        }
    } else {
        /* .DEFAULT_GOAL names the goal to build when none is named */
        struct var *g = find_var(".DEFAULT_GOAL", strlen(".DEFAULT_GOAL"));
        if (g && !g->gone) {
            char *text = expand_str("$(.DEFAULT_GOAL)", NULL);
            split_words(&goals, text);
        }
        if (goals.n == 0 && default_goal) {
            words_add(&goals, default_goal->name, strlen(default_goal->name));
        }
    }
    if (goals.n == 0) {
        build_fatal("No targets");
    }

    for (int i = 0; i < goals.n; i++) {
        struct file *f = file_named(goals.v[i]);
        if (f->state != FS_UNKNOWN) {
            /* made already, on the way to a goal before it */
            continue;
        }
        unsigned long before = remade_count;
        if (!update_file(f, NULL)) {
            /* a goal that failed in what it is made from is said of here;
             * one whose own recipe failed was said of where that happened */
            if (!f->failed_itself) {
                dprintf(STDERR_FILENO, "make: Target '%s' not remade because of errors.\n", f->name);
            }
        } else if (remade_count == before) {
            say_nothing_done(f);
        }
    }
}

int main(int argc, char **argv) {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    read_command_line(argc, argv);
    for (int i = 0; i < chdirs.n; i++) {
        if (chdir(chdirs.v[i]) != 0) {
            /* dying here, GNU make still tells of the directory it is in,
             * as -C has it tell of directories */
            enter_directory();
            leave_directory();
            dprintf(STDERR_FILENO, "make: *** %s: No such file or directory.  Stop.\n", chdirs.v[i]);
            return 2;
        }
    }
    enter_directory();

    /* what make knows of itself */
    cur_file = "<command line>";
    cur_lineno = 0;
    char cwd[PATH_MAX];
    cwd[0] = '\0';
    if (getcwd(cwd, sizeof(cwd)) != 0) {
        dprintf(STDERR_FILENO, "make: cannot find the current directory\n");
        leave_directory();
        return 2;
    }
    set_var("CURDIR", strlen("CURDIR"), xstrdup(cwd), FLAVOR_SIMPLE, ORIGIN_DEFAULT);
    set_var("MAKE", strlen("MAKE"), xstrdup("make"), FLAVOR_SIMPLE, ORIGIN_DEFAULT);
    set_var("MAKELEVEL", strlen("MAKELEVEL"), xstrdup("0"), FLAVOR_SIMPLE, ORIGIN_DEFAULT);
    set_var("MAKECMDGOALS", strlen("MAKECMDGOALS"), join_words(&cmdline_goals, " "),
            FLAVOR_SIMPLE, ORIGIN_DEFAULT);

    for (int i = 0; i < cmdline_vars.n; i++) {
        char *name;
        char op;
        const char *value;
        if (parse_assignment(cmdline_vars.v[i], &name, &op, &value)) {
            char *resolved = expand_str(name, NULL);
            assign_variable(resolved, op, value, ORIGIN_COMMAND_LINE);
        }
    }

    find_makefiles();
    for (int f = 0; f < makefiles.n; f++) {
        read_makefile(makefiles.v[f]);
    }

    build_all_goals();
    leave_directory();
    if (some_failed) {
        return 2;
    }
    if (question_yes) {
        return 1;
    }
    return 0;
}
