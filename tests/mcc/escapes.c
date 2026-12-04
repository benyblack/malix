/* character escapes: every simple escape, octal and hex escapes */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    pi("e_a", '\a');
    pi("e_b", '\b');
    pi("e_f", '\f');
    pi("e_n", '\n');
    pi("e_r", '\r');
    pi("e_t", '\t');
    pi("e_v", '\v');
    pi("e_bs", '\\');
    pi("e_q", '\'');
    pi("e_dq", '\"');
    pi("e_qm", '\?');
    /* octal escapes: \o, \oo, \ooo */
    pi("o0", '\0');
    pi("o7", '\7');
    pi("o10", '\10');
    pi("o101", '\101');
    pi("o176", '\176');
    pi("o377", '\377');
    pi("o0_terminated", '\60');
    /* hex escapes */
    pi("x0", '\x0');
    pi("x1", '\x1');
    pi("x41", '\x41');
    pi("x7e", '\x7e');
    pi("xff", '\xff');
    pi("xff_u", (long)(unsigned char)'\xff');
    /* escape values in arithmetic */
    pi("tab_minus", '\t' - '\n');
    pi("A_a", 'a' - '\141');
    pi("mix", '\x31' + 1);
    /* strings containing escapes: print via strlen and strcmp */
    char buf[32];
    strcpy(buf, "a\tb\nc\\d\"e");
    pi("esc_len", (long)strlen(buf));
    pi("esc_eq", (long)(strcmp(buf, "a\tb\nc\\d\"e") == 0));
    pi("esc_ne", (long)(strcmp(buf, "a\tb\nc\\d\"f") == 0));
    /* each char of the escaped string */
    int i;
    for (i = 0; i < 9; i++) {
        printf("s%d=%ld\n", i, (long)buf[i]);
    }
    return 0;
}
