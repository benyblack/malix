#include "ulibc.h"

int main(void) {
    int64_t ms = uptime_ms();
    if (ms < 0) {
        dprintf(STDERR_FILENO, "uptime: syscall failed\n");
        return 1;
    }
    uint64_t total_s = (uint64_t)ms / 1000UL;
    uint64_t rem_ms  = (uint64_t)ms % 1000UL;
    uint64_t mins    = total_s / 60UL;
    uint64_t secs    = total_s % 60UL;

    printf("up %lum %lu.%03lus (%ld ms)\n", mins, secs, rem_ms, ms);
    return 0;
}
