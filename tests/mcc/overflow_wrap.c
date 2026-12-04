/* unsigned wrap-around arithmetic (no signed overflow anywhere) */
#include <ulibc.h>

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

int main(void) {
    unsigned u = 4294967295u;
    u = u + 1u;
    pi("wrap32", (long)u);
    u = u - 1u;
    pi("unwrap32", (long)u);
    u = 10u;
    u -= 20u;
    pu("subwrap", u);
    u = u * 3u;
    pu("mulwrap", u);
    pu("mulwrap2", 3000000000u * 3u);

    unsigned long ul = 18446744073709551615UL;
    ul += 1UL;
    pu("wrap64", ul);
    ul -= 1UL;
    pu("unwrap64", ul);
    ul = 0xdeadbeefcafe0000UL;
    ul <<= 16;
    pu("shlwrap", ul);

    /* hash mixing idiom: multiply+xor+shift on 64-bit */
    unsigned long h = 14695981039346656037UL;
    const char *s = "wrap";
    int i;
    for (i = 0; s[i]; i++) {
        h ^= (unsigned long)(unsigned char)s[i];
        h *= 1099511628211UL;
    }
    pu("fnv1a", h);

    /* int wrap via unsigned storage */
    int si = 2147483647;
    unsigned ub = (unsigned)si + 1u;
    pi("intbump", (long)(int)ub);
    pi("negres", (long)((int)(0u - 5u)));
    return 0;
}
