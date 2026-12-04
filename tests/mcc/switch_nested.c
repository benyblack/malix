/* nested switches; switch on char/long/unsigned/enum types */
#include <ulibc.h>
#include <stdbool.h>

static void pi(const char *tag, long v) {
    printf("%s=%ld\n", tag, v);
}

enum Color {
    RED,
    GREEN,
    BLUE = 10,
    WHITE
};

int main(void) {
    /* nested switch */
    int a, b;
    for (a = 0; a < 3; a++) {
        for (b = 0; b < 3; b++) {
            switch (a) {
            case 0:
                switch (b) {
                case 0:
                    pi("00", 0);
                    break;
                case 1:
                    pi("01", 1);
                    break;
                default:
                    pi("0x", 2);
                    break;
                }
                break;
            case 1:
                switch (b) {
                case 0:
                    pi("10", 10);
                    break;
                default:
                    pi("1x", 11);
                    break;
                }
                break;
            default:
                switch (b) {
                case 2:
                    pi("22", 22);
                    break;
                default:
                    pi("2x", 23);
                    break;
                }
                break;
            }
        }
    }

    /* switch on char values (index with int per -Wchar-subscripts) */
    char cval;
    int letters = 0, digits = 0;
    const char *s = "a1b2c3";
    for (cval = 0; s[(int)cval]; cval++) {
        switch (s[(int)cval]) {
        case 'a':
        case 'b':
        case 'c':
            letters++;
            break;
        case '1':
        case '2':
        case '3':
            digits++;
            break;
        default:
            pi("other", s[(int)cval]);
            break;
        }
    }
    pi("letters", letters);
    pi("digits", digits);

    /* switch on long with big case values */
    long l;
    for (l = 0; l < 4; l++) {
        switch (l) {
        case 0:
            pi("L0", 0);
            break;
        case 1:
            pi("L1", 1);
            break;
        case 4294967296L:
            pi("Lbig", 2);
            break;
        default:
            pi("Ld", (long)l);
            break;
        }
    }

    /* switch on unsigned with huge values */
    unsigned long u;
    for (u = 0; u < 3; u++) {
        unsigned long val = u * 0x100000000UL;
        switch (val) {
        case 0:
            pi("U0", 0);
            break;
        case 0x100000000UL:
            pi("U1", 1);
            break;
        default:
            pi("Ud", 2);
            break;
        }
    }

    /* switch on enum */
    enum Color col;
    for (col = RED; col <= WHITE; col++) {
        switch (col) {
        case RED:
            pi("red", RED);
            break;
        case GREEN:
            pi("green", GREEN);
            break;
        case BLUE:
            pi("blue", BLUE);
            break;
        case WHITE:
            pi("white", WHITE);
            break;
        }
    }

    /* switch on bool */
    bool flag = true;
    switch (flag) {
    case true:
        pi("bt", 1);
        break;
    case false:
        pi("bf", 0);
        break;
    }

    /* switch on unsigned int with negative-derived value */
    unsigned x = (unsigned)-1;
    switch (x) {
    case 0xffffffffu:
        pi("umax", 1);
        break;
    default:
        pi("umax", 0);
        break;
    }
    return 0;
}
