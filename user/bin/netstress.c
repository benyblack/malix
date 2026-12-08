#include "ulibc.h"

/* Traffic for the network suite (scripts/test_net_stress.py).  The host is
 * the other end of everything, and the numbers printed here are compared
 * with the host's own.
 *
 *   echo <host> <port> <piece>  send back what comes, in pieces of <piece>,
 *                               as fast as the socket takes them
 *   udp  <host> <port>          check numbered records, four at a time, each
 *                               one datagram that goes back as one: four back
 *                               let the next four go
 *   drain <host> <port> [pause] [hold]
 *                               read a download to the end of it, and sum
 *                               it; with a pause, sleep so many ms every 64
 *                               reads: a reader slower than the wire; with
 *                               a hold, that long away from the socket
 *                               before the first read and after the last
 *   push <host> <port> <bytes> [piece]
 *                               send that many bytes as fast as the socket
 *                               takes them, in pieces of that size (1400 if
 *                               none is given), and say how long that took
 *   fanout <host> <port> <n> <records>
 *                               n processes send records on one socket at
 *                               once, a round at a time: each record must
 *                               come back once, and whole
 *   clients <host> <port> <n> <rounds>
 *                               n processes connect to the host at once,
 *                               round after round, and each is echoed a line
 */

#define RECV_MAX 8192U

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

/* What comes is counted and summed to the end of the stream: the host
 * sends all it has and closes.  With a pause the reader is the slower of
 * the two, and nothing but the window keeps the bytes that wait for it.
 * With a hold the program has other work: it leaves the socket alone that
 * long when the data starts to come, and again once the last byte is in,
 * before it closes. */
#define DRAIN_READ 4096U
#define DRAIN_PAUSE_EVERY 64U

static int do_drain(uint32_t host, uint16_t port, uint32_t pause_ms, uint32_t hold_ms) {
    static uint8_t buf[DRAIN_READ];
    int fd = connect_to(host, port, SOCK_STREAM);
    if (fd < 0) {
        return 1;
    }
    uint64_t t0 = uptime_ms();
    if (hold_ms != 0U) {
        msleep(hold_ms);
    }
    uint64_t total = 0, reads = 0;
    uint32_t crc = 0xFFFFFFFFU;
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf));
        if (n < 0) {
            printf("netstress: drain: recv failed (%ld) after %lu bytes\n", (long)n, total);
            close(fd);
            return 1;
        }
        if (n == 0) {
            break;
        }
        crc = crc_feed(crc, buf, (size_t)n);
        total += (uint64_t)n;
        reads++;
        if (pause_ms != 0U && reads % DRAIN_PAUSE_EVERY == 0U) {
            msleep(pause_ms);
        }
    }
    printf("netstress: drain %lu bytes crc %08x in %lu ms\n",
           total, crc ^ 0xFFFFFFFFU, uptime_ms() - t0);
    if (hold_ms != 0U) {
        msleep(hold_ms);
    }
    close(fd);
    return 0;
}

/* A record is one datagram: 16 bytes of head (the magic, the number, the
 * length of the payload, two bytes of nothing, and the payload's sum) and
 * the payload.  The last record has no payload and the number that no
 * other record has.  What comes whole goes back as it came, in one
 * datagram, and the host holds the next four until four came back.
 *
 * A datagram that is not one whole record, or that did not come from where
 * the records come from, is a stray one. */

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
    static uint8_t buf[REC_HDR + REC_MAX];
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

    uint64_t good = 0, again = 0, broken = 0, stray = 0, lost = 0;
    uint32_t last = 0;
    bool have_last = false;
    bool done = false;
    while (!done) {
        uint32_t from_ip = 0;
        uint16_t from_port = 0;
        ssize_t n = recvfrom(fd, buf, sizeof(buf), &from_ip, &from_port);
        if (n <= 0) {
            printf("netstress: udp: recv gave %ld after %lu records\n", (long)n, good);
            close(fd);
            return 1;
        }
        if (from_ip != host || from_port != port || n < (ssize_t)REC_HDR) {
            stray++;
            continue;
        }
        uint32_t seq = ld32(buf + 4);
        uint32_t len = ld16(buf + 8);
        uint32_t sum = ld32(buf + 12);
        if (ld32(buf) != REC_MAGIC || len > REC_MAX || (seq == SEQ_END && len != 0U) ||
            (uint32_t)n != REC_HDR + len) {
            stray++; /* cut, or two in one, or not a record */
            continue;
        }
        if (seq == SEQ_END) {
            done = true;
        } else if (crc_of(buf + REC_HDR, len) != sum) {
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
        /* What came whole goes back whole: one datagram */
        if (send(fd, buf, (size_t)n) != n) {
            printf("netstress: udp: a record of %ld bytes did not go back, after %lu records\n",
                   (long)n, good);
            close(fd);
            return 1;
        }
    }

    uint8_t bye = 2;
    (void)send(fd, &bye, 1);
    close(fd);
    printf("netstress: udp %lu records, %lu again, %lu broken, %lu stray, %lu lost\n",
           good, again, broken, stray, lost);
    return 0;
}

/* Each byte of a push is a function of its place, so that the other end
 * can tell what came from what did not, and whether it came in order.  A
 * push goes in pieces of the size given, 1400 bytes if none is. */
#define PUSH_PIECE 1400U
#define PUSH_MAX   65536U

static uint8_t push_byte(uint32_t off) {
    return (uint8_t)(off * 7U + (off >> 8));
}

static int do_push(uint32_t host, uint16_t port, uint32_t bytes, uint32_t piece) {
    static uint8_t buf[PUSH_MAX];
    if (piece == 0U || piece > sizeof(buf)) {
        piece = PUSH_PIECE;
    }
    int fd = connect_to(host, port, SOCK_STREAM);
    if (fd < 0) {
        return 1;
    }
    uint64_t t0 = uptime_ms();
    uint32_t sent = 0;
    while (sent < bytes) {
        size_t n = bytes - sent;
        if (n > piece) {
            n = piece;
        }
        for (size_t i = 0; i < n; i++) {
            buf[i] = push_byte(sent + (uint32_t)i);
        }
        ssize_t s = send(fd, buf, n);
        if (s <= 0) {
            printf("netstress: push: send said %ld after %lu bytes, in %lu ms\n",
                   (long)s, (uint64_t)sent, uptime_ms() - t0);
            close(fd);
            return 1;
        }
        sent += (uint32_t)s;
    }
    uint64_t ms = uptime_ms() - t0;
    close(fd);
    printf("netstress: push %lu bytes in %lu ms\n", (uint64_t)sent, ms);
    return 0;
}

/* --- several processes on one socket, and several connecting at once --- */

#define PROCS_MAX 8U

static void st32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* A decimal number into buf: how many characters it took */
static size_t put_uint(char *buf, uint32_t v) {
    char tmp[10];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v != 0U);
    for (size_t i = 0; i < n; i++) {
        buf[i] = tmp[n - 1U - i];
    }
    return n;
}

/* A record of the fanout: 20 bytes of head (the magic, who sends, its
 * number, the length of the payload, the payload's sum) and its payload.
 * A write of a socket is a segment of its own up to 1400 bytes: so a
 * record is 256 bytes, written in one write, one segment, and what
 * several processes send at once interleaves by the record.  Each must
 * come once, and whole. */

#define FAN_MAGIC   0x314E4146U
#define FAN_HEAD    20U
#define FAN_RECORD  256U
#define FAN_PAYLOAD (FAN_RECORD - FAN_HEAD)

static void fan_record(uint8_t *rec, uint32_t who, uint32_t seq) {
    st32(rec, FAN_MAGIC);
    st32(rec + 4, who);
    st32(rec + 8, seq);
    st32(rec + 12, FAN_PAYLOAD);
    for (uint32_t i = 0; i < FAN_PAYLOAD; i++) {
        rec[FAN_HEAD + i] = (uint8_t)(who * 37U + seq * 11U + i * 7U);
    }
    st32(rec + 16, crc_of(rec + FAN_HEAD, FAN_PAYLOAD));
}

/* Whether a record that came back is one that went, and whole */
static bool fan_whole(const uint8_t *rec, uint32_t procs, uint32_t records) {
    return ld32(rec) == FAN_MAGIC && ld32(rec + 4) < procs && ld32(rec + 8) < records &&
           ld32(rec + 12) == FAN_PAYLOAD &&
           crc_of(rec + FAN_HEAD, FAN_PAYLOAD) == ld32(rec + 16);
}

/* n processes share one socket.  Each sends its record when a byte comes to
 * it on a pipe, and the bytes go out n at a time, when the n before came
 * back: so the n send together, and no more is with the host than they
 * hold.  The parent reads what comes back, and lets the next n go. */
static int do_fanout(uint32_t host, uint16_t port, uint32_t procs, uint32_t records) {
    if (procs == 0 || procs > PROCS_MAX || records == 0) {
        dprintf(STDERR_FILENO, "netstress: fanout takes 1 to 8 processes and some records\n");
        return 2;
    }
    static uint8_t buf[2U * FAN_RECORD];
    int fd = connect_to(host, port, SOCK_STREAM);
    if (fd < 0) {
        return 1;
    }
    int tick[2], word[2];
    if (pipe(tick) != 0 || pipe(word) != 0) {
        printf("netstress: fanout: no pipes\n");
        return 1;
    }

    pid_t pid[PROCS_MAX];
    for (uint32_t i = 0; i < procs; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            close(tick[1]);
            close(word[0]);
            for (uint32_t seq = 0; seq < records; seq++) {
                uint8_t token;
                if (read(tick[0], &token, 1) != 1) {
                    break; /* the parent is gone */
                }
                fan_record(buf, i, seq);
                if (send(fd, buf, FAN_RECORD) != (ssize_t)FAN_RECORD) {
                    break;
                }
            }
            uint8_t done = 1;
            (void)write(word[1], &done, 1);
            close(fd);
            exit(0);
        }
        if (pid[i] < 0) {
            printf("netstress: fanout: fork failed\n");
            return 1;
        }
    }
    close(tick[0]);
    close(word[1]);

    const uint64_t total = (uint64_t)procs * records;
    uint64_t back = 0, broken = 0, let = 0, done = 0;
    size_t have = 0;
    struct pollfd fds[2];
    fds[0].fd = fd;
    fds[0].events = POLLIN;
    fds[0].revents = 0;
    fds[1].fd = word[0];
    fds[1].events = POLLIN;
    fds[1].revents = 0;
    int stuck = 0;
    while (back + broken < total && !stuck) {
        /* The last echoes are still on the way when the last process says
         * done: what counts is what comes back.  Five seconds without a
         * word from anyone says the rest never will. */
        if (let < total && let == back + broken) {
            /* All that was let go came back: the next round goes, together */
            uint8_t go = 1;
            while (let < total && let - (back + broken) < procs) {
                if (write(tick[1], &go, 1) != 1) {
                    stuck = 1;
                    break;
                }
                let++;
            }
        }
        int n = poll(fds, 2, 5000);
        if (n <= 0) {
            stuck = 1;
            break;
        }
        if (fds[1].revents & POLLIN) {
            uint8_t words[PROCS_MAX];
            ssize_t k = read(word[0], words, procs);
            if (k > 0) {
                done += (uint64_t)k;
            }
        }
        if (fds[0].revents & POLLIN) {
            ssize_t k = recv(fd, buf + have, sizeof(buf) - have);
            if (k <= 0) {
                break;
            }
            have += (size_t)k;
            while (have >= FAN_RECORD) {
                if (fan_whole(buf, procs, records)) {
                    back++;
                } else {
                    broken++;
                }
                memmove(buf, buf + FAN_RECORD, have - FAN_RECORD);
                have -= FAN_RECORD;
            }
        }
    }

    /* No more tokens: those still waiting for one find the pipe closed, and
     * go */
    close(tick[1]);
    for (uint32_t i = 0; i < procs; i++) {
        int status;
        waitpid(pid[i], &status, 0);
    }
    close(fd);
    if (back != total || broken != 0) {
        printf("netstress: fanout: %lu of %lu came back, %lu broken\n", back, total, broken);
        return 1;
    }
    printf("netstress: fanout %lu records by %lu processes, %lu came back\n",
           total, (uint64_t)procs, back);
    return 0;
}

/* Round after round, n processes connect to the host at once, each is
 * echoed a line, and each closes.  A process makes its socket first and
 * waits for a byte on a pipe; the n are let go with one write of n bytes,
 * which wakes them all together. */
static int do_clients(uint32_t host, uint16_t port, uint32_t procs, uint32_t rounds) {
    if (procs == 0 || procs > PROCS_MAX || rounds == 0) {
        dprintf(STDERR_FILENO, "netstress: clients takes 1 to 8 processes and some rounds\n");
        return 2;
    }
    int go[2], verdict[2];
    if (pipe(go) != 0 || pipe(verdict) != 0) {
        printf("netstress: clients: no pipes\n");
        return 1;
    }
    uint64_t failed = 0;
    int forks_failed = 0;
    for (uint32_t round = 0; round < rounds; round++) {
        pid_t pid[PROCS_MAX];
        uint32_t forked = 0;
        for (; forked < procs; forked++) {
            pid[forked] = fork();
            if (pid[forked] == 0) {
                close(go[1]);
                close(verdict[0]);
                uint8_t v = 0;
                int fd = socket(AF_INET, SOCK_STREAM, 0);
                uint8_t token;
                if (read(go[0], &token, 1) != 1) {
                    v = 'g';
                }
                if (v == 0 && (fd < 0 || connect(fd, host, port) < 0)) {
                    v = 'c';
                }
                char line[64];
                strcpy(line, "hi ");
                size_t len = strlen(line);
                line[len++] = ' ';
                len += put_uint(line + len, round);
                line[len++] = ' ';
                len += put_uint(line + len, forked);
                line[len++] = ' ';
                len += put_uint(line + len, (uint32_t)getpid());
                line[len++] = '\n';
                if (v == 0) {
                    if (send(fd, line, len) != (ssize_t)len) {
                        v = 's';
                    }
                }
                if (v == 0) {
                    char back[64];
                    size_t have = 0;
                    while (have < len) {
                        ssize_t k = recv(fd, back + have, len - have);
                        if (k <= 0) {
                            break;
                        }
                        have += (size_t)k;
                    }
                    if (have != len || memcmp(back, line, len) != 0) {
                        v = 'e';
                    }
                }
                if (fd >= 0) {
                    close(fd);
                }
                (void)write(verdict[1], &v, 1);
                exit(0);
            }
            if (pid[forked] < 0) {
                break;
            }
        }
        if (forked < procs) {
            forks_failed = 1;
        }
        /* One write wakes them all at once: they are to connect together */
        uint8_t tokens[PROCS_MAX];
        memset(tokens, 1, forked);
        (void)write(go[1], tokens, forked);
        for (uint32_t i = 0; i < forked; i++) {
            uint8_t v = 'v';
            if (read(verdict[0], &v, 1) == 1 && v != 0) {
                failed++;
            }
        }
        for (uint32_t i = 0; i < forked; i++) {
            int status;
            waitpid(pid[i], &status, 0);
        }
    }
    close(go[0]);
    close(go[1]);
    close(verdict[0]);
    close(verdict[1]);
    uint64_t tried = (uint64_t)procs * rounds;
    if (failed != 0 || forks_failed) {
        printf("netstress: clients: %lu of %lu failed\n", failed + (forks_failed ? 1U : 0U), tried);
        return 1;
    }
    printf("netstress: clients %lu rounds of %lu: 0 failed of %lu\n",
           (uint64_t)rounds, (uint64_t)procs, tried);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        dprintf(STDERR_FILENO,
                "usage: netstress echo <host> <port> <piece>\n"
                "       netstress udp <host> <port>\n"
                "       netstress drain <host> <port> [pause] [hold]\n"
                "       netstress push <host> <port> <bytes> [piece]\n"
                "       netstress fanout <host> <port> <n> <records>\n"
                "       netstress clients <host> <port> <n> <rounds>\n");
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
        if (piece == 0 || piece > RECV_MAX) {
            dprintf(STDERR_FILENO, "netstress: a piece is 1 to 8192 bytes\n");
            return 2;
        }
        return do_echo(host, port, piece);
    }
    if (strcmp(argv[1], "udp") == 0 && argc == 4) {
        return do_udp(host, port);
    }
    if (strcmp(argv[1], "drain") == 0 && (argc == 4 || argc == 5 || argc == 6)) {
        return do_drain(host, port, argc >= 5 ? (uint32_t)atoi(argv[4]) : 0U,
                        argc == 6 ? (uint32_t)atoi(argv[5]) : 0U);
    }
    if (strcmp(argv[1], "push") == 0 && (argc == 5 || argc == 6)) {
        uint32_t bytes = (uint32_t)atoi(argv[4]);
        if (bytes == 0U) {
            dprintf(STDERR_FILENO, "netstress: a push is of some bytes\n");
            return 2;
        }
        return do_push(host, port, bytes, argc == 6 ? (uint32_t)atoi(argv[5]) : 0U);
    }
    if ((strcmp(argv[1], "fanout") == 0 || strcmp(argv[1], "clients") == 0) && argc == 6) {
        uint32_t procs = (uint32_t)atoi(argv[4]);
        uint32_t count = (uint32_t)atoi(argv[5]);
        if (strcmp(argv[1], "fanout") == 0) {
            return do_fanout(host, port, procs, count);
        }
        return do_clients(host, port, procs, count);
    }

    dprintf(STDERR_FILENO, "netstress: unknown command\n");
    return 2;
}
