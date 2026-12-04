/* integer literals: hex, octal, decimal, suffixes, values near limits */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

int main(void) {
    pi("dec", 12345);
    pi("hex", 0x1F2E3D);
    pi("hexu", 0XaBcD);
    pi("oct", 0755);
    pi("octz", 00);
    pi("hexbig", 0xdeadbeef);
    pi("hexl", 0x7fffffffffffffffL);
    pi("hexul", 0xffffffffffffffffUL);
    pi("hexu32", 0xffffffffu);
    pi("decl", 2147483647L);
    pi("decl2", 123456789012345L);
    pi("oct64", 0777777777777777777777L);
    pi("bin_like", 0x1010);
    pi("suffix", 42UL);
    pi("suffixl", 42L);
    pi("suffixu", 42u);
    pi("suffixmix", 0xffffffffUL);

    /* literal arithmetic folding across widths */
    pi("hx", 0xff + 1);
    pi("hx2", 0xffffffffu + 1u);
    pi("hx3", (long)(0xffffffffu + 1u));
    pi("octneg", -010);
    pi("hexneg", -0x10);
    pu("hexmask", 0xdeadbeefUL & 0xffffUL);

    /* char literals as integers */
    pi("cA", 'A');
    pi("cz", 'z');
    pi("cdigit", '0');
    pi("cspace", ' ');
    pi("ctilde", '~');
    pi("cnull", '\0');
    pi("ctilde_plus", '~' + 1);
    pi("cdot", '.');
    pi("cquot", '\'');
    /* arithmetic on char literals */
    pi("cconv", 'a' - 'A');
    pi("cnum", '5' - '0');
    return 0;
}
