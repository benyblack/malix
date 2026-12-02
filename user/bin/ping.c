#include "ulibc.h"

int main(int argc, char **argv) {
    if (argc < 2) {
        dprintf(STDERR_FILENO, "usage: ping <ipv4> [count]\n");
        return 1;
    }

    uint32_t ip = 0;
    if (!parse_ipv4(argv[1], &ip)) {
        dprintf(STDERR_FILENO, "ping: invalid IPv4 address '%s'\n", argv[1]);
        return 1;
    }

    int count = (argc >= 3) ? atoi(argv[2]) : 4;
    if (count <= 0) count = 1;

    printf("PING %s: 32 data bytes\n", argv[1]);
    int ok = 0;
    for (int seq = 1; seq <= count; seq++) {
        int rtt = net_ping(ip, (uint16_t)seq);
        if (rtt >= 0) {
            printf("40 bytes from %s: icmp_seq=%d time=%d ms\n", argv[1], seq, rtt);
            ok++;
        } else {
            printf("Request timeout for icmp_seq %d (err=%d)\n", seq, rtt);
        }
        if (seq < count) {
            msleep(100);
        }
    }
    printf("--- %s ping statistics: %d transmitted, %d received ---\n", argv[1], count, ok);
    return ok > 0 ? 0 : 1;
}
