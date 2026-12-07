/* What tcc is for: a program of C compiled by it, run, and compared with the
   same compiled by gcc.  Nothing in the output depends on where it ran. */
#include <ctype.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct point { int x, y; };
struct pair { struct point a, b; };

static struct point add(struct point a, struct point b) { struct point r = { a.x + b.x, a.y + b.y }; return r; }
static struct pair swap(struct pair p) { struct pair r = { p.b, p.a }; return r; }

typedef int (*cmp_t)(const void *, const void *);
static int by_len(const void *pa, const void *pb) {
    const char *a = *(const char *const *)pa, *b = *(const char *const *)pb;
    int d = (int)strlen(a) - (int)strlen(b);
    return d ? d : strcmp(a, b);
}

static int sum(int n, ...) {
    va_list ap;
    int s = 0;
    va_start(ap, n);
    while (n--) s += va_arg(ap, int);
    va_end(ap);
    return s;
}

static int counter(void) { static int n = 0; return ++n; }

static jmp_buf back;
static volatile int jumped;
static void deep(int level) { if (jumped) return; if (level > 0) { deep(level - 1); return; } jumped = 1; longjmp(back, 42); }

enum colour { RED, GREEN = 5, BLUE };
union u { unsigned int i; unsigned char c[4]; };

static unsigned long long fib(unsigned long long n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

int main(int argc, char **argv) {
    (void)argv;
    struct pair p = swap((struct pair){ { 1, 2 }, { 30, 40 } });
    struct point s = add(p.a, p.b);
    unsigned long long acc = 0;
    printf("structs %d %d %d %d %zu %zu %zu\n", p.a.x, p.a.y, p.b.x, p.b.y, sizeof p, sizeof(struct point), sizeof(struct pair));

    printf("math %.6f %.3f %.0f %.10f %g %g %lld %lld\n", sqrt(2.0), exp(1.0), pow(2.0, 10.0), sin(1.0),
           floor(-2.5), ceil(-2.5), (long long)llround(2.5), (long long)(log(1024.0) / log(2.0) + 0.5));
    printf("ints %d %d %d %u %lld %llu %d %d\n", -7 / 2, -7 % 2, (int)(7u - 9u), 4000000000u + 2u,
           (long long)1 << 40, fib(25), 1 << (int)(sizeof(int) * 8 - 1) == (1 << 31), (unsigned)(-1) == 0xffffffffu);
    printf("bits %d %d %d %d %d\n", 0xf0 & 0x3c, 0xf0 | 0x0f, 0xff ^ 0x0f, ~0, 5 >> 1);

    const char *words[] = { "pear", "fig", "banana", "kiwi", "apple", "date", "plum" };
    qsort(words, 7, sizeof words[0], by_len);
    for (int i = 0; i < 7; i++) printf("%s%s", words[i], i == 6 ? "\n" : " ");
    const char *key = "kiwi";
    const char **found = bsearch(&key, words, 7, sizeof words[0], (cmp_t)by_len);
    printf("bsearch %s\n", *found);

    char buf[128];
    snprintf(buf, sizeof buf, "%s|%5d|%-6s|%08.3f|%c|%s|%%", "x", 42, "ab", 3.14159, 'Z', "end");
    printf("format %s (%zu)\n", buf, strlen(buf));
    char *tok, *save, line[] = "a,bb,,ccc";
    int ntok = 0;
    for (tok = strtok_r(line, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) ntok += printf("[%s]", tok);
    printf(" %d\n", ntok);
    printf("string %d %d %d %s %s %d %d %d\n", strcmp("abc", "abd") < 0, strncmp("abc", "abd", 2), memcmp("\x80", "\x7f", 1) > 0,
           strstr("hello world", "wor"), strrchr("/a/b/c", '/') + 1, (int)strcspn("hello", "l"), !!isalpha('Q'), !!isdigit('7'));
    int letters = 0;
    for (const char *q = "The Quick, Brown Fox! 42"; *q; q++) letters += !!isalpha((unsigned char)*q);
    printf("ctype %d %d %d\n", letters, toupper('a'), tolower('Z'));

    printf("varargs %d %d\n", sum(0), sum(5, 1, 2, 3, 4, 5));
    int c1 = counter(), c2 = counter(), c3 = counter();
    printf("statics %d %d %d\n", c1, c2, c3);
    if (setjmp(back) == 0) deep(1000);
    printf("longjmp returned\n");

    enum colour c = BLUE;
    union u uu;
    uu.i = 0x01020304u;
    printf("enum union %d %d %d %d %zu\n", (int)c, RED, GREEN, (int)(uu.c[0] == 4), sizeof uu);

    int *mem = calloc(10, sizeof *mem);
    for (int i = 0; i < 10; i++) mem[i] = i * i;
    mem = realloc(mem, 20 * sizeof *mem);
    memset(mem + 10, 0, 10 * sizeof *mem);
    long total = 0;
    for (int i = 0; i < 20; i++) { mem[i] += i; total += mem[i]; }
    free(mem);
    printf("heap %ld\n", total);

    for (int i = 0; i < s.x; i++) acc += i;
    printf("sums %llu %d\n", acc, s.y);
    printf("args %d\n", argc - 1);
    return 0;
}
