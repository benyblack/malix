#include "ulibc.h"

/* Traffic for the network suite (scripts/test_net_stress.py).  The host is
 * the other end of everything, and the numbers printed here are compared
 * with the host's own.
 *
 *   echo <host> <port> <piece>  send back what comes, in pieces of <piece>
 *   sink <host> <port>          count what comes, and sum it; a byte goes
 *                               back for every 2 KiB taken
 *   udp  <host> <port>          check a stream of numbered records, four at
 *                               a time: a datagram back lets the next four go
 */

#define RECV_MAX 8192U /* what a socket holds at the most */

/* CRC-32 as zlib computes it: a sum both sides take of the same bytes */
static uint32_t crc_table[256];

static void crc_init(void) {
    for (uint32_t i = 0; i < 256U; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        }
        crc_table[i] = c;
    }
}

static uint32_t crc_feed(uint32_t crc, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        crc = crc_table[(crc ^ p[i]) & 0xFFU] ^ (crc >> 8);
    }
    return crc;
}

static uint32_t crc_of(const uint8_t *p, size_t n) {
    return crc_feed(0xFFFFFFFFU, p, n) ^ 0xFFFFFFFFU;
}

static int connect_to(uint32_t host, uint16_t port, int type) {
    int fd = socket(AF_INET, type, 0);
    if (fd < 0) {
        printf("netstress: socket failed (%d)\n", fd);
        return -1;
    }
    int rc = connect(fd, host, port);
    if (rc < 0) {
        printf("netstress: connect failed (%d)\n", rc);
        close(fd);
        return -1;
    }
    return fd;
}

static int do_echo(uint32_t host, uint16_t port, uint32_t piece) {
    static uint8_t buf[RECV_MAX];
    int fd = connect_to(host, port, SOCK_STREAM);
    if (fd < 0) {
        return 1;
    }
    uint64_t total = 0, pieces = 0;
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf));
        if (n < 0) {
            printf("netstress: echo: recv failed (%ld) after %lu bytes\n", (long)n, total);
            close(fd);
            return 1;
        }
        if (n == 0) {
            break;
        }
        size_t off = 0;
        while (off < (size_t)n) {
            size_t take = (size_t)n - off;
            if (take > piece) {
                take = piece;
            }
            ssize_t s = send(fd, buf + off, take);
            if (s <= 0) {
                printf("netstress: echo: send failed (%ld) after %lu bytes\n", (long)s, total);
                close(fd);
                return 1;
            }
            off += (size_t)s;
            pieces++;
        }
        total += (uint64_t)n;
    }
    close(fd);
    printf("netstress: echo %lu bytes in %lu pieces\n", total, pieces);
    return 0;
}

/* A byte goes back for every SINK_CREDIT bytes taken.  A socket holds what
 * it holds, and what comes over that is dropped: so the host sends no more
 * than a few of these before a byte says they were taken. */
#define SINK_CREDIT 2048U

static int do_sink(uint32_t host, uint16_t port) {
    static uint8_t buf[RECV_MAX];
    int fd = connect_to(host, port, SOCK_STREAM);
    if (fd < 0) {
        return 1;
    }
    uint64_t total = 0, credited = 0;
    uint32_t crc = 0xFFFFFFFFU;
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf));
        if (n < 0) {
            printf("netstress: sink: recv failed (%ld) after %lu bytes\n", (long)n, total);
            close(fd);
            return 1;
        }
        if (n == 0) {
            break;
        }
        crc = crc_feed(crc, buf, (size_t)n);
        total += (uint64_t)n;
        while (total - credited >= SINK_CREDIT) {
            uint8_t tick = 1;
            if (send(fd, &tick, 1) != 1) {
                printf("netstress: sink: a byte back did not go, after %lu bytes\n", total);
                close(fd);
                return 1;
            }
            credited += SINK_CREDIT;
        }
    }
    close(fd);
    printf("netstress: sink %lu bytes crc %08x\n", total, crc ^ 0xFFFFFFFFU);
    return 0;
}

/* A record is 16 bytes of head and a payload: the magic, the number, the
 * length of the payload, two bytes of nothing, and the payload's sum.  The
 * last record has no payload and the number that no other record has.  The
 * socket gives a stream of bytes, not datagrams, so a record is found by its
 * magic: bytes that are not the start of one came from a record cut short.
 *
 * The socket holds 8 KiB and drops over that, as a stream socket does: the
 * host sends four records and waits for a datagram back, which goes for
 * every four taken. */

#define REC_MAGIC 0x53545231U
#define REC_HDR   16U
#define REC_MAX   1000U
#define SEQ_END   0xFFFFFFFFU
#define UDP_BURST 4U

static uint32_t ld32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t ld16(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static int do_udp(uint32_t host, uint16_t port) {
    static uint8_t buf[4U * RECV_MAX];
    int fd = connect_to(host, port, SOCK_DGRAM);
    if (fd < 0) {
        return 1;
    }

    /* The host learns from this datagram where the answers go */
    uint8_t word = 1;
    if (send(fd, &word, 1) != 1) {
        printf("netstress: udp: the hello did not go\n");
        close(fd);
        return 1;
    }

    size_t have = 0;
    uint64_t good = 0, again = 0, broken = 0, stray = 0, lost = 0;
    uint32_t last = 0;
    uint32_t taken = 0; /* records since the last word back */
    bool have_last = false;
    bool done = false;
    while (!done) {
        ssize_t n = recv(fd, buf + have, sizeof(buf) - have);
        if (n <= 0) {
            printf("netstress: udp: recv gave %ld after %lu records\n", (long)n, good);
            close(fd);
            return 1;
        }
        have += (size_t)n;

        size_t pos = 0;
        while (have - pos >= REC_HDR) {
            if (ld32(buf + pos) != REC_MAGIC) {
                pos++;
                stray++;
                continue;
            }
            uint32_t seq = ld32(buf + pos + 4);
            uint32_t len = ld16(buf + pos + 8);
            uint32_t sum = ld32(buf + pos + 12);
            if (len > REC_MAX || (seq == SEQ_END && len != 0)) {
                pos += 4;
                broken++;
                continue;
            }
            if (have - pos < REC_HDR + len) {
                break; /* the rest of the record is still to come */
            }
            if (seq == SEQ_END) {
                done = true;
            } else if (crc_of(buf + pos + REC_HDR, len) != sum) {
                broken++;
            } else {
                good++;
                if (have_last) {
                    if (seq <= last) {
                        again++;
                    } else if (seq - last > 1U) {
                        lost += seq - last - 1U;
                    }
                }
                last = seq;
                have_last = true;
            }
            pos += REC_HDR + len;
            taken++;
            if (taken == UDP_BURST) {
                /* Four taken: the next four may come */
                uint8_t go = 3;
                if (send(fd, &go, 1) != 1) {
                    printf("netstress: udp: a word back did not go, after %lu records\n", good);
                    close(fd);
                    return 1;
                }
                taken = 0;
            }
        }
        memmove(buf, buf + pos, have - pos);
        have -= pos;
        if (have == sizeof(buf)) {
            /* A full buffer and not one record in it: the stream is not
             * what was sent.  It is dropped, and counted. */
            stray += have;
            have = 0;
        }
    }

    uint8_t bye = 2;
    (void)send(fd, &bye, 1);
    close(fd);
    printf("netstress: udp %lu records, %lu again, %lu broken, %lu stray, %lu lost\n",
           good, again, broken, stray, lost);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        dprintf(STDERR_FILENO,
                "usage: netstress echo <host> <port> <piece>\n"
                "       netstress sink <host> <port>\n"
                "       netstress udp <host> <port>\n");
        return 2;
    }
    crc_init();

    uint32_t host = 0;
    uint16_t port = 0;
    if (argc >= 4) {
        if (!parse_ipv4(argv[2], &host)) {
            dprintf(STDERR_FILENO, "netstress: invalid IPv4 '%s'\n", argv[2]);
            return 2;
        }
        port = (uint16_t)atoi(argv[3]);
        if (port == 0) {
            dprintf(STDERR_FILENO, "netstress: invalid port '%s'\n", argv[3]);
            return 2;
        }
    }

    if (strcmp(argv[1], "echo") == 0 && argc == 5) {
        uint32_t piece = (uint32_t)atoi(argv[4]);
        if (piece == 0 || piece > 1400U) {
            dprintf(STDERR_FILENO, "netstress: a piece is 1 to 1400 bytes\n");
            return 2;
        }
        return do_echo(host, port, piece);
    }
    if (strcmp(argv[1], "sink") == 0 && argc == 4) {
        return do_sink(host, port);
    }
    if (strcmp(argv[1], "udp") == 0 && argc == 4) {
        return do_udp(host, port);
    }

    dprintf(STDERR_FILENO, "netstress: unknown command\n");
    return 2;
}
