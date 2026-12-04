/* integer conversions: truncation, sign extension, narrowing, widening */
#include <ulibc.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

static void pu(const char *tag, unsigned long v) {
    printf("%s=%lu\n", tag, v);
}

int main(void) {
    int i = 300;
    char c = (char)i;                /* truncate to 8 bits */
    pi("trunc8", (long)c);
    short s = (short)70000;          /* truncate to 16 bits */
    pi("trunc16", (long)s);
    unsigned char uc = (unsigned char)(-1);
    pi("trunc8u", (long)uc);
    unsigned short us = (unsigned short)65535;
    pi("u16max", (long)us);
    us = (unsigned short)65536;
    pi("u16wrap", (long)us);

    char sc = -1;
    pi(" sextc", (long)sc);          /* sign extend to int/long */
    unsigned char ucc = -1;
    pi("zextc", (long)ucc);
    short ss = -2;
    pi("sexts", (long)ss);
    unsigned short uss = -2;
    pi("zexts", (long)uss);
    pu("zexts_u", (unsigned long)uss);
    unsigned uu = 0xffffffffu;
    pi("zexti", (long)uu);
    pi("widenl", (long)(int)-5);
    pi("uintneg", (long)(unsigned)-5);

    /* implicit conversions on assignment and in arithmetic */
    int fromc = sc;
    pi("fromc", fromc);
    int fromuc = ucc;
    pi("fromuc", fromuc);
    long fromi = uu;                 /* unsigned int -> long: zero extend */
    pi("fromu", fromi);
    long fromneg = (unsigned)-3;     /* huge unsigned -> long */
    pi("fromnegu", fromneg);

    /* mixed-width arithmetic */
    pi("cmul", sc * ucc);
    pi("sadd", ss + uss);
    pi("imix", -1 + uu);
    char acc = 100;
    acc = (char)(acc + 100);         /* 200 wraps in 8-bit signed */
    pi("acc", (long)acc);
    unsigned char accu = 200;
    accu = (unsigned char)(accu + 100);
    pi("accu", (long)accu);
    pi("convcmp", (long)((char)256 == 0));
    pi("shrinkl", (long)(int)4294967296L);
    return 0;
}
