/* putchar and puts: character-level output */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    putchar('H');
    putchar('e');
    putchar('l');
    putchar('l');
    putchar('o');
    putchar('\n');

    puts("via puts");
    puts("");

    /* loop of putchars */
    char c;
    for (c = 'a'; c <= 'f'; c++) {
        putchar(c);
    }
    putchar('\n');

    /* digits via computed chars */
    int i;
    for (i = 0; i < 10; i++) {
        putchar((char)('0' + i));
    }
    putchar('\n');

    /* escapes through putchar */
    putchar('\t');
    putchar('\\');
    putchar('\n');
    puts("tab\there");

    /* chars beyond 127 */
    putchar((char)200);
    putchar('\n');
    pi("end", 1);
    return 0;
}
