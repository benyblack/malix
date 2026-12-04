/* char arrays with string initializers; string literals as pointers */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static char g_exact[6] = "exact";
static char g_shorter[12] = "short";
static char g_partial[8] = {'p', 'a', 'r', 't'};
static char g_chars[5] = {'c', 'h', 'a', 'r', 0};
static const char *g_sp = "pointer";

int main(void) {
    /* exact-size: "exact" needs 6 bytes incl. NUL */
    printf("e=%s\n", g_exact);
    pi("e5", g_exact[5]);
    pi("esz", (long)sizeof(g_exact));

    /* shorter string in a bigger array: rest must be zero */
    printf("s=%s\n", g_shorter);
    pi("s5", g_shorter[5]);
    pi("s6", g_shorter[6]);
    pi("ssz", (long)sizeof(g_shorter));

    /* partial char-by-char init: rest zero */
    pi("p0", g_partial[0]);
    pi("p3", g_partial[3]);
    pi("p4", g_partial[4]);
    printf("p=%s\n", g_partial);

    /* char list with explicit NUL */
    printf("c=%s\n", g_chars);
    pi("csz", (long)sizeof(g_chars));

    /* string literal pointer vs array */
    printf("sp=%s\n", g_sp);
    pi("sp_len", (long)strlen(g_sp));
    pi("sp_idx", g_sp[2]);
    pi("sp_eq", strcmp(g_sp, "pointer") == 0);

    /* local arrays */
    char l1[10] = "local";
    char l2[10] = {'x', 'y'};
    char l3[] = "sized";            /* size deduced: 6 */
    pi("l1", (long)sizeof(l1));
    pi("l1c", l1[1]);
    pi("l2", (long)sizeof(l2));
    pi("l2c", l2[1]);
    pi("l2n", l2[2]);
    pi("l3", (long)sizeof(l3));
    printf("l3=%s\n", l3);

    /* modify local copy of a string */
    strcpy(l1, "abcdefg");
    l1[0] = 'A';
    printf("l1=%s\n", l1);
    pi("mod", strcmp(l1, "Abcdefg") == 0);

    /* escapes inside array initializers */
    char esc[8] = "a\tb\n";
    pi("esc0", esc[0]);
    pi("esc1", esc[1]);
    pi("esc3", esc[3]);
    pi("esc4", esc[4]);
    char hex[4] = "\x41\x42";
    pi("hex0", hex[0]);
    pi("hex1", hex[1]);
    pi("hex2", hex[2]);

    /* array of char initialized with char literals incl 0 */
    char bin[4] = {0x01, 0x02, 0x00, 0x03};
    pi("bin0", bin[0]);
    pi("bin2", bin[2]);
    pi("bin3", bin[3]);
    return 0;
}
