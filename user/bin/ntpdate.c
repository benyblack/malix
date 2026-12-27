#include "ulibc.h"

/* ntpdate: the clock set from a time server, by the simple network time
 * protocol (SNTP, RFC 4330).
 *
 *   ntpdate <ipv4 of the server>
 *
 * One request of forty-eight bytes goes to the server on UDP port 123, and
 * its answer says when the server got the request and when it answered.
 * With when the request went from here and when the answer came, and taking
 * the road there to be as long as the road back, the clock of this machine
 * is off by half of what the two roads took together beyond the server's
 * own time between the two.  The clock is set to what it says, and the clock
 * of the machine is told as well where it has one.  Three tries, a second
 * apart, when nothing answers.  The server is named by its address: the
 * kernel has no name server to ask. */

#define NTP_PORT    123
#define NTP_LEN     48
#define NTP_TRIES   3
/* the seconds from the first of January 1900, where the protocol counts
 * from, to the epoch */
#define NTP_TO_UNIX 2208988800UL

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* A time of the protocol, thirty-two bits of seconds since 1900 and thirty-two
 * of the fraction of one, in nanoseconds since the epoch.  The seconds turn
 * over in 2036: a count too small for a time since the epoch is one from
 * after that turn. */
static uint64_t ntp_to_ns(const uint8_t *p) {
    uint32_t ntp = get_be32(p);
    uint64_t s = (uint64_t)ntp + (ntp < NTP_TO_UNIX ? (1ULL << 32) : 0U);
    return (s - NTP_TO_UNIX) * 1000000000UL +
           (((uint64_t)get_be32(p + 4) * 1000000000UL) >> 32);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        dprintf(STDERR_FILENO, "usage: ntpdate <ipv4 of the time server>\n");
        return 2;
    }
    uint32_t ip = 0;
    if (!parse_ipv4(argv[1], &ip)) {
        dprintf(STDERR_FILENO, "ntpdate: invalid IPv4 address '%s'\n", argv[1]);
        return 2;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "ntpdate: no socket (%d)\n", fd);
        return 1;
    }
    int rc = connect(fd, ip, NTP_PORT);
    if (rc < 0) {
        dprintf(STDERR_FILENO, "ntpdate: cannot reach %s (%d)\n", argv[1], rc);
        close(fd);
        return 1;
    }

    for (int attempt = 1; attempt <= NTP_TRIES; attempt++) {
        uint8_t req[NTP_LEN];
        memset(req, 0, sizeof(req));
        req[0] = 0x23U; /* no warning, version 4, a client */

        /* when the request goes, in the count of this clock, which may be
         * wrong by years: the two roads are measured on it the same */
        uint64_t t1 = walltime_ns();
        uint64_t t1s = t1 / 1000000000UL;
        put_be32(req + 40, (uint32_t)(t1s + NTP_TO_UNIX));
        put_be32(req + 44, (uint32_t)(((t1 % 1000000000UL) << 32) / 1000000000UL));

        if (send(fd, req, sizeof(req)) != (ssize_t)sizeof(req)) {
            dprintf(STDERR_FILENO, "ntpdate: the request did not go\n");
            close(fd);
            return 1;
        }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int ready = poll(&pfd, 1, 1000);
        if (ready <= 0) {
            continue; /* nothing answered in a second */
        }
        uint8_t rep[NTP_LEN + 16];
        uint32_t from_ip = 0;
        uint16_t from_port = 0;
        ssize_t n = recvfrom(fd, rep, sizeof(rep), &from_ip, &from_port);
        uint64_t t4 = walltime_ns();
        if (n < (ssize_t)NTP_LEN || from_ip != ip || (rep[0] & 0x07U) != 0x04U) {
            continue; /* too short, another's, or not a server's answer */
        }
        if (rep[1] == 0) {
            dprintf(STDERR_FILENO, "ntpdate: %s says to go away (stratum 0)\n", argv[1]);
            close(fd);
            return 1;
        }
        /* the answer is to this request: it carries the time we sent */
        if (get_be32(rep + 24) != get_be32(req + 40) || get_be32(rep + 28) != get_be32(req + 44)) {
            continue;
        }
        uint64_t t2 = ntp_to_ns(rep + 32); /* when the server got it */
        uint64_t t3 = ntp_to_ns(rep + 40); /* when the server answered */
        int64_t off = ((int64_t)t2 - (int64_t)t1 + ((int64_t)t3 - (int64_t)t4)) / 2;
        /* the road there and back: what the round trip took beyond the server's own */
        int64_t road = ((int64_t)t4 - (int64_t)t1) - ((int64_t)t3 - (int64_t)t2);
        if (road < 0) {
            road = 0;
        }
        uint64_t set = (uint64_t)((int64_t)walltime_ns() + off);
        if (settime_ns(set) < 0) {
            dprintf(STDERR_FILENO, "ntpdate: %s says a time that is no year from 2000 to 2105\n", argv[1]);
            close(fd);
            return 1;
        }
        char was[32];
        int64_t ms = off < 0 ? -off : off;
        struct tm tm;
        gmtime(set, &tm);
        strftime(was, sizeof(was), "%Y-%m-%d %H:%M:%S", &tm);
        printf("ntpdate: the clock set from %s to %s: it was %s%ld.%03ld s off, "
               "and the round trip took %ld ms\n",
               argv[1], was, off < 0 ? "-" : "", (long)(ms / 1000000UL), (long)((ms % 1000000UL) / 1000UL),
               (long)(road / 1000000UL));
        close(fd);
        return 0;
    }
    dprintf(STDERR_FILENO, "ntpdate: no answer from %s in %d tries\n", argv[1], NTP_TRIES);
    close(fd);
    return 1;
}
