#include "ulibc.h"

static bool parse_u64(const char *s, uint64_t *out) {
    if (!s || !*s) {
        return false;
    }
    uint64_t v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        v = v * 10UL + (uint64_t)(*p - '0');
    }
    *out = v;
    return true;
}

int main(int argc, char **argv) {
    if (argc == 2) {
        uint64_t sec = 0;
        if (!parse_u64(argv[1], &sec)) {
            dprintf(STDERR_FILENO, "sleep: invalid seconds '%s'\n", argv[1]);
            return 1;
        }
        msleep(sec * 1000UL);
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "-m") == 0) {
        uint64_t ms = 0;
        if (!parse_u64(argv[2], &ms)) {
            dprintf(STDERR_FILENO, "sleep: invalid milliseconds '%s'\n", argv[2]);
            return 1;
        }
        msleep(ms);
        return 0;
    }
    dprintf(STDERR_FILENO, "usage: sleep <seconds> | sleep -m <ms>\n");
    return 1;
}
