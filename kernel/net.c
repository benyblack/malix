#include "net.h"
#include "arch.h"
#include "board.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "pci.h"
#include "poll.h"
#include "proc.h"
#include "smp.h"
#include "spinlock.h"
#include "timer.h"
#include "virtio_net.h"

static struct spinlock net_lock = SPINLOCK_INIT;

/* True while the CPU this runs on holds net_lock: each way of taking it
 * says which CPU did. */
static bool net_lock_held_by_me(void) {
    return net_lock.owner_cpu == (int)smp_cpu_id();
}

/* Default QEMU user-mode SLIRP IPv4 config (fallback when DHCP is unavailable) */
#define NET_LOCAL_IP    IPV4_ADDR(10, 0, 2, 15)
#define NET_NETMASK_IP  IPV4_ADDR(255, 255, 255, 0)
#define NET_GATEWAY_IPV IPV4_ADDR(10, 0, 2, 2)

#define SOCK_RAW      3 /* Linux socket(2) kind of AF_NETLINK sockets */
#define SOCK_NETLINK  4 /* kernel-internal socket kind (see netlink_send) */
#ifndef AF_NETLINK
#define AF_NETLINK    16
#endif
#define NETLINK_ROUTE 0

#define ETH_TYPE_IPV4  0x0800U
#define ETH_TYPE_ARP   0x0806U

#define IP_PROTO_ICMP  1U
#define IP_PROTO_TCP   6U
#define IP_PROTO_UDP   17U

#define DHCP_SERVER_PORT 67U
#define DHCP_CLIENT_PORT 68U
#define DHCP_MAGIC_COOKIE 0x63825363U

#define DHCP_MSG_DISCOVER 1U
#define DHCP_MSG_OFFER    2U
#define DHCP_MSG_REQUEST  3U
#define DHCP_MSG_ACK      5U

#define DHCP_OPT_SUBNET    1U
#define DHCP_OPT_ROUTER    3U
#define DHCP_OPT_MSG_TYPE  53U
#define DHCP_OPT_REQ_IP    50U
#define DHCP_OPT_SERVER_ID 54U
#define DHCP_OPT_PARAM_REQ 55U
#define DHCP_OPT_END       255U

#define DHCP_TIMEOUT_MS 1500U

#define TCP_FIN        0x01U
#define TCP_SYN        0x02U
#define TCP_RST        0x04U
#define TCP_PSH        0x08U
#define TCP_ACK        0x10U

#define MAX_SOCKETS    32
/* What a socket's ring holds, a power of two bytes.  A unix socket and a
 * netlink one have 8 KiB.  A socket of the Internet has more, for what
 * came and was not read yet waits in it, and the sender is told how much
 * room is left.  A window says up to 64 KiB and no more, without the
 * option that scales it. */
#define SOCK_RX_CAP    8192U
#define INET_RX_CAP    32768U
#define TCP_MSS        1400U  /* the most one segment carries */
#define DG_HEAD         8U     /* a datagram's head in a socket's ring */
#define ACCEPT_Q_CAP   8
#define ARP_CACHE_CAP  16

struct eth_hdr {
    uint8_t  dst[6];
    uint8_t  src[6];
    uint16_t ethertype;
} __attribute__((packed));

struct arp_pkt {
    uint16_t htype;
    uint16_t ptype;
    uint8_t  hlen;
    uint8_t  plen;
    uint16_t oper;
    uint8_t  sha[6];
    uint32_t spa;
    uint8_t  tha[6];
    uint32_t tpa;
} __attribute__((packed));

struct ipv4_hdr {
    uint8_t  ver_ihl;
    uint8_t  tos;
    uint16_t total_len;
    uint16_t id;
    uint16_t frag_off;
    uint8_t  ttl;
    uint8_t  proto;
    uint16_t checksum;
    uint32_t src_ip;
    uint32_t dst_ip;
} __attribute__((packed));

struct icmp_hdr {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    uint16_t id;
    uint16_t seq;
} __attribute__((packed));

struct udp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t len;
    uint16_t checksum;
} __attribute__((packed));

struct dhcp_pkt {
    uint8_t  op;
    uint8_t  htype;
    uint8_t  hlen;
    uint8_t  hops;
    uint32_t xid;
    uint16_t secs;
    uint16_t flags;
    uint32_t ciaddr;
    uint32_t yiaddr;
    uint32_t siaddr;
    uint32_t giaddr;
    uint8_t  chaddr[16];
    uint8_t  sname[64];
    uint8_t  file[128];
    uint32_t magic;
    uint8_t  opts[64];
} __attribute__((packed));

struct tcp_hdr {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq;
    uint32_t ack;
    uint8_t  data_off;
    uint8_t  flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent;
} __attribute__((packed));

enum tcp_state {
    TCP_CLOSED = 0,
    TCP_LISTEN,
    TCP_SYN_SENT,
    TCP_SYN_RCVD,
    TCP_ESTABLISHED,
    TCP_CLOSE_WAIT,
    TCP_FIN_WAIT,   /* closed by the app, our FIN sent, waiting for the peer's */
    TCP_TIME_WAIT,  /* both FINs seen: the slot lingers briefly for retransmits */
};

struct socket {
    bool           used;
    int            type; /* SOCK_STREAM, SOCK_DGRAM or SOCK_UNIX */
    enum tcp_state state;
    uint32_t       local_ip;
    uint16_t       local_port;
    uint32_t       remote_ip;
    uint16_t       remote_port;

    /* AF_UNIX socketpair / named sockets: bidirectional byte channel to
     * the peer, plus the name while a bound (listening) socket holds it */
    struct socket *unix_peer;
    bool           peer_dead; /* peer closed its end */
    char           unix_path[UNIX_PATH_MAX];
    bool           unix_named;

    uint32_t       snd_nxt; /* past what has gone out at least once */
    uint32_t       rcv_nxt;
    uint32_t       wnd_told; /* the room the peer was last told of, which
                              * says whether it is waiting on this socket */
    bool           peer_closed;
    bool           reset;

    /* The sender.  What the program wrote stays in a ring of the socket's,
     * by sequence number, until the peer says it came: from snd_una, the
     * oldest not acknowledged, to tx_end, past the last byte queued and
     * the FIN when close queued one.  A segment goes when the peer's window
     * (snd_wnd, the room it last said it had) and the sender's own count
     * (cwnd) leave it room; the oldest goes again when the peer has not
     * spoken of it for rto_ms. */
    uint8_t       *tx_buf;
    uint32_t       tx_cap;
    uint32_t       tx_mask;
    uint32_t       snd_una;
    uint32_t       tx_end;
    bool           fin_queued;
    uint32_t       snd_wnd;
    uint32_t       snd_wl1;  /* the last segment allowed to move the window: */
    uint32_t       snd_wl2;  /*   its sequence and its acknowledgement */
    uint32_t       cwnd;
    uint32_t       ssthresh;
    uint32_t       cwnd_acked; /* bytes acknowledged since the count last grew */
    uint64_t       rto_at;   /* the tick the oldest goes again, 0 while none is out */
    uint32_t       rto_ms;
    uint8_t        retries;
    uint32_t       srtt_ms;
    uint32_t       rttvar_ms;
    uint64_t       sent_ms;  /* when the oldest in flight went */
    bool           rtt_fresh; /* and only once, so its time is worth keeping */
    bool           timed_out;

    uint8_t       *rx_buf;
    uint32_t       rx_cap;  /* the ring's size, and ... */
    uint32_t       rx_mask; /* one less than it: the ring wraps by a mask */
    uint32_t       rx_rpos;
    uint32_t       rx_wpos;

    uint32_t       nl_pid; /* AF_NETLINK port id (0 until bound) */

    /* Lingering close: the app dropped the socket, the slot stays until the
     * peer has answered our FIN (see sock_close) or close_tick times out */
    bool           closing;
    uint64_t       close_tick;

    /* Pending accepted child sockets (for TCP_LISTEN) */
    struct socket *accept_q[ACCEPT_Q_CAP];
    uint32_t       accept_head;
    uint32_t       accept_tail;
};

struct arp_entry {
    bool     valid;
    uint32_t ip;
    uint8_t  mac[6];
};

static uint8_t          my_mac[6];
static uint32_t         my_ip = NET_LOCAL_IP;
static uint32_t         net_netmask = NET_NETMASK_IP;
static uint32_t         net_gateway = NET_GATEWAY_IPV;
static struct arp_entry arp_cache[ARP_CACHE_CAP];
static struct socket    sockets[MAX_SOCKETS];
static uint16_t         ip_ident = 1;
static uint16_t         ephemeral_port = 49152;
static uint32_t         tcp_isn = 0x10203040U;

/* Pending DHCP replies (filled from RX path, consumed by the DHCP client) */
/* A reply comes no smaller than a BOOTP packet, 548 bytes: servers pad it
 * to that.  The buffer held 384, and every reply of QEMU's server was
 * dropped over it, so each boot there waited out two timeouts and took the
 * address of the fallback. */
static uint8_t  dhcp_rx_buf[548];
static uint32_t dhcp_rx_len;
static int      dhcp_chan;
static bool     dhcp_active;

static uint64_t net_now_ms(void) {
    uint64_t freq = 0, cnt = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (freq >= 1000UL) {
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(cnt));
        return cnt / (freq / 1000UL);
    }
    return timer_uptime_ms();
}

/* The echo replies that came, the last PING_REPLIES of them: a ping waits
 * for the one with its number, and the number is the ping's process.  One
 * expectation for the whole machine would do for one ping at a time, and
 * two at once took each other's reply for their own. */
#define PING_REPLIES 8U
static struct {
    uint16_t id;
    uint16_t seq;
}              ping_replies[PING_REPLIES];
static uint32_t ping_reply_n; /* how many came, all told */
static int      ping_chan;
static int      arp_chan;

static inline uint16_t htons(uint16_t v) {
    return (uint16_t)((v >> 8) | (v << 8));
}
static inline uint16_t ntohs(uint16_t v) {
    return htons(v);
}
static inline uint32_t htonl(uint32_t v) {
    return ((v & 0x000000FFU) << 24) |
           ((v & 0x0000FF00U) << 8)  |
           ((v & 0x00FF0000U) >> 8)  |
           ((v & 0xFF000000U) >> 24);
}
static inline uint32_t ntohl(uint32_t v) {
    return htonl(v);
}

static uint16_t checksum16(const void *data, size_t len, uint32_t acc) {
    const uint8_t *p = (const uint8_t *)data;
    while (len >= 2) {
        acc += ((uint32_t)p[0] << 8) | (uint32_t)p[1];
        p += 2;
        len -= 2;
    }
    if (len == 1) {
        acc += (uint32_t)p[0] << 8;
    }
    while (acc >> 16) {
        acc = (acc & 0xFFFFU) + (acc >> 16);
    }
    return (uint16_t)(~acc & 0xFFFFU);
}

static uint16_t transport_checksum(uint32_t src_ip, uint32_t dst_ip, uint8_t proto,
                                   const void *seg, size_t len) {
    uint32_t acc = 0;
    acc += (src_ip >> 16) & 0xFFFFU;
    acc += src_ip & 0xFFFFU;
    acc += (dst_ip >> 16) & 0xFFFFU;
    acc += dst_ip & 0xFFFFU;
    acc += (uint32_t)proto;
    acc += (uint32_t)len;
    return checksum16(seg, len, acc);
}

static void arp_learn(uint32_t ip, const uint8_t mac[6]) {
    for (int i = 0; i < ARP_CACHE_CAP; i++) {
        if (arp_cache[i].valid && arp_cache[i].ip == ip) {
            memcpy(arp_cache[i].mac, mac, 6);
            proc_wakeup(&arp_chan);
            return;
        }
    }
    for (int i = 0; i < ARP_CACHE_CAP; i++) {
        if (!arp_cache[i].valid) {
            arp_cache[i].valid = true;
            arp_cache[i].ip = ip;
            memcpy(arp_cache[i].mac, mac, 6);
            proc_wakeup(&arp_chan);
            return;
        }
    }
    arp_cache[0].valid = true;
    arp_cache[0].ip = ip;
    memcpy(arp_cache[0].mac, mac, 6);
    proc_wakeup(&arp_chan);
}

/* net_lock held */
static bool arp_lookup(uint32_t ip, uint8_t mac_out[6]) {
    for (int i = 0; i < ARP_CACHE_CAP; i++) {
        if (arp_cache[i].valid && arp_cache[i].ip == ip) {
            memcpy(mac_out, arp_cache[i].mac, 6);
            return true;
        }
    }
    return false;
}

/* The cache is read with net_lock, which arp_learn writes it under: a
 * thread on another CPU would read an entry half replaced, the address of
 * one host over the hardware address of another. */
static bool arp_find(uint32_t ip, uint8_t mac_out[6]) {
    if (net_lock_held_by_me()) {
        return arp_lookup(ip, mac_out);
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    bool found = arp_lookup(ip, mac_out);
    spin_unlock_irqrestore(&net_lock, daif);
    return found;
}

static void send_arp(uint16_t oper, uint32_t target_ip, const uint8_t target_mac[6]) {
    uint8_t frame[sizeof(struct eth_hdr) + sizeof(struct arp_pkt)];
    struct eth_hdr *eth = (struct eth_hdr *)frame;
    struct arp_pkt *arp = (struct arp_pkt *)(frame + sizeof(struct eth_hdr));

    memcpy(eth->dst, target_mac, 6);
    memcpy(eth->src, my_mac, 6);
    eth->ethertype = htons(ETH_TYPE_ARP);

    arp->htype = htons(1);
    arp->ptype = htons(ETH_TYPE_IPV4);
    arp->hlen  = 6;
    arp->plen  = 4;
    arp->oper  = htons(oper);
    memcpy(arp->sha, my_mac, 6);
    arp->spa   = htonl(my_ip);
    memcpy(arp->tha, target_mac, 6);
    arp->tpa   = htonl(target_ip);

    virtio_net_tx(frame, sizeof(frame));
}

static bool arp_resolve(uint32_t dst_ip, uint8_t mac_out[6]) {
    static const uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    if (dst_ip == 0xFFFFFFFFU) {
        memcpy(mac_out, bcast, 6);
        return true;
    }

    uint32_t hop_ip = ((dst_ip & net_netmask) == (my_ip & net_netmask)) ? dst_ip : net_gateway;
    if (arp_find(hop_ip, mac_out)) {
        return true;
    }

    /* A packet being received is answered with net_lock held and the
     * interrupts masked (net_rx_frame): a wait here would poll the queue of
     * frames under the lock it holds, for a tick that never comes to end
     * it.  The address is asked for and the answer is dropped: the next
     * packet finds the address, or asks again. */
    if (net_lock_held_by_me()) {
        send_arp(1, hop_ip, bcast);
        return false;
    }

    for (int attempt = 0; attempt < 4; attempt++) {
        send_arp(1, hop_ip, bcast);
        uint64_t deadline = timer_ticks() + 25; /* 250 ms */
        while (timer_ticks() < deadline) {
            virtio_net_poll();
            if (arp_find(hop_ip, mac_out)) {
                return true;
            }
            if (proc_current()) {
                proc_sleep_ticks(2);
            }
        }
    }
    return false;
}

static int tcp_send_seg(uint32_t dst_ip, uint16_t sport, uint16_t dport,
                        uint32_t seq, uint32_t ack, uint8_t flags, uint16_t win,
                        const void *data, size_t len);
static void handle_tcp(uint32_t src_ip, const uint8_t *pkt, size_t len);
static void handle_udp(uint32_t src_ip, const uint8_t *pkt, size_t len,
                       const struct ipv4_hdr *orig_ip);
static void handle_icmp(uint32_t src_ip, const uint8_t *pkt, size_t len);

/* Whether a packet to this address is dealt with here and now, and never
 * reaches the wire: send_ipv4 hands it to the handlers itself */
static bool send_stays_here(uint32_t dst_ip) {
    return dst_ip == my_ip || dst_ip == IPV4_ADDR(127, 0, 0, 1);
}

static int send_ipv4(uint32_t dst_ip, uint8_t proto, const void *payload, size_t plen) {
    if (!virtio_net_present() || plen > 1480U) {
        return -EINVAL;
    }
    /* Hairpin: datagrams addressed to ourselves (loopback 127.0.0.1 or our
     * own address) are delivered straight back into the RX path.  The peer
     * sees the address the sender really talked to (a client that connected
     * to 127.0.0.1 only accepts replies from 127.0.0.1).  The recursion
     * terminates: ACKs and echo replies elicit no further reply.  Callers
     * may hold net_lock; the handlers do not re-acquire it. */
    if (send_stays_here(dst_ip) &&
        (proto == IP_PROTO_TCP || proto == IP_PROTO_UDP || proto == IP_PROTO_ICMP)) {
        uint32_t src = (dst_ip == IPV4_ADDR(127, 0, 0, 1)) ? IPV4_ADDR(127, 0, 0, 1) : my_ip;
        if (proto == IP_PROTO_TCP) {
            handle_tcp(src, (const uint8_t *)payload, plen);
        } else if (proto == IP_PROTO_UDP) {
            struct ipv4_hdr hdr;
            memset(&hdr, 0, sizeof(hdr));
            hdr.ver_ihl   = 0x45U;
            hdr.total_len = htons((uint16_t)(sizeof(hdr) + plen));
            hdr.ttl       = 64;
            hdr.proto     = proto;
            hdr.src_ip    = htonl(src);
            hdr.dst_ip    = htonl(dst_ip);
            handle_udp(src, (const uint8_t *)payload, plen, &hdr);
        } else {
            handle_icmp(src, (const uint8_t *)payload, plen);
        }
        return 0;
    }
    uint8_t dst_mac[6];
    if (!arp_resolve(dst_ip, dst_mac)) {
        return -EIO;
    }

    uint8_t frame[1520];
    struct eth_hdr  *eth = (struct eth_hdr *)frame;
    struct ipv4_hdr *ip  = (struct ipv4_hdr *)(frame + sizeof(struct eth_hdr));

    memcpy(eth->dst, dst_mac, 6);
    memcpy(eth->src, my_mac, 6);
    eth->ethertype = htons(ETH_TYPE_IPV4);

    ip->ver_ihl   = 0x45U;
    ip->tos       = 0;
    ip->total_len = htons((uint16_t)(sizeof(struct ipv4_hdr) + plen));
    ip->id        = htons(ip_ident++);
    ip->frag_off  = htons(0x4000U); /* DF */
    ip->ttl       = 64;
    ip->proto     = proto;
    ip->checksum  = 0;
    ip->src_ip    = htonl(my_ip);
    ip->dst_ip    = htonl(dst_ip);
    ip->checksum  = htons(checksum16(ip, sizeof(struct ipv4_hdr), 0));

    memcpy(frame + sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr), payload, plen);
    return virtio_net_tx(frame, sizeof(struct eth_hdr) + sizeof(struct ipv4_hdr) + plen);
}

/* What a thread sends goes with net_lock held, the way a frame in hand is
 * answered: the handlers of the stack run under it, and when the other end
 * is on this machine a send walks straight into them.  Nothing waits under
 * the lock, so the address of the far end is had before it is taken: under
 * the lock it could only be asked for, and the answer dropped. */
static bool arp_ready(uint32_t dst_ip) {
    uint8_t mac[6];
    return send_stays_here(dst_ip) || arp_resolve(dst_ip, mac);
}

static int send_from_thread(uint32_t dst_ip, uint8_t proto, const void *payload, size_t plen) {
    if (!arp_ready(dst_ip)) {
        return -EIO;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    int rc = send_ipv4(dst_ip, proto, payload, plen);
    spin_unlock_irqrestore(&net_lock, daif);
    return rc;
}

/* The room a socket has for more, which is what its segments say.  A
 * socket whose program has let go of it has none: what would come into it
 * is dropped. */
static uint32_t tcp_rx_room(const struct socket *s) {
    if (s->closing) {
        return 0;
    }
    return s->rx_cap - (s->rx_wpos - s->rx_rpos);
}

/* --- The sender ----------------------------------------------------------
 * A segment of the socket's own data comes straight out of the send ring,
 * so that nothing is copied twice and what goes again is what went. */

#define TCP_TX_CAP        32768U /* of what is sent and not acknowledged */
#define TCP_IW_SEGS       4U     /* a connection starts with these in flight */
#define TCP_SSTHRESH_INIT (1024U * 1024U) /* until a loss says otherwise */
#define TCP_RTO_MIN_MS    200U
#define TCP_RTO_MAX_MS    5000U
#define TCP_MAX_RETX      7U     /* times the oldest goes again, then -ETIMEDOUT */
#define TCP_MAX_PROBES    120U   /* asks at a window that stays shut, then too */

/* Sequence numbers count round: one is before another by the way their
 * difference reads as signed */
static inline bool seq_before(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) < 0;
}
static inline bool seq_after(uint32_t a, uint32_t b) {
    return (int32_t)(b - a) < 0;
}

/* True while a segment of data is on its way out: the other end may be on
 * this machine, and its handler runs inside the send.  A reply is always
 * sent (an acknowledgement ends a chain of them); data goes out only from
 * the outermost sender, or two sockets with data on both sides would walk
 * down each other's stacks for as long as either had bytes to send. */
static int net_sending;

/* Bytes into the send ring at the sequence `seq`, which wraps by a mask */
static void tcp_ring_put(struct socket *s, uint32_t seq, const uint8_t *src, size_t n) {
    size_t at = seq & s->tx_mask;
    size_t first = s->tx_cap - at;
    if (first > n) {
        first = n;
    }
    memcpy(s->tx_buf + at, src, first);
    memcpy(s->tx_buf, src + first, n - first);
}

static void tcp_fill_hdr(uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
                         uint8_t flags, uint16_t win, struct tcp_hdr *th) {
    th->src_port = htons(sport);
    th->dst_port = htons(dport);
    th->seq      = htonl(seq);
    th->ack      = htonl(ack);
    th->data_off = (uint8_t)((sizeof(struct tcp_hdr) / 4U) << 4);
    th->flags    = flags;
    th->window   = htons(win);
    th->checksum = 0;
    th->urgent   = 0;
}

/* Sends a segment whose head is filled, `total` bytes of it with the
 * head: the checksum over it, and the way out.  net_lock held. */
static int tcp_send_built(uint32_t dst_ip, uint8_t *seg, size_t total) {
    struct tcp_hdr *th = (struct tcp_hdr *)seg;
    th->checksum = htons(transport_checksum(my_ip, dst_ip, IP_PROTO_TCP, seg, total));
    return send_ipv4(dst_ip, IP_PROTO_TCP, seg, total);
}

/* A segment of the socket's own data: `len` bytes of the send ring from the
 * sequence `seq`, with the socket's acknowledgement and the room it has.
 * net_lock held. */
static int tcp_emit(struct socket *s, uint32_t seq, uint8_t flags, size_t len) {
    s->wnd_told = tcp_rx_room(s);
    uint8_t seg[sizeof(struct tcp_hdr) + TCP_MSS];
    tcp_fill_hdr(s->local_port, s->remote_port, seq, s->rcv_nxt, flags,
                 (uint16_t)s->wnd_told, (struct tcp_hdr *)seg);
    uint8_t *payload = seg + sizeof(struct tcp_hdr);
    size_t at = seq & s->tx_mask;
    size_t first = s->tx_cap - at;
    if (first > len) {
        first = len;
    }
    memcpy(payload, s->tx_buf + at, first);
    memcpy(payload + first, s->tx_buf, len - first);
    net_sending++;
    int rc = tcp_send_built(s->remote_ip, seg, sizeof(struct tcp_hdr) + len);
    net_sending--;
    return rc;
}

/* The ring a connection's sender keeps, for a socket about to have one */
static int tcp_tx_alloc(struct socket *s) {
    s->tx_buf = (uint8_t *)kmalloc(TCP_TX_CAP);
    if (!s->tx_buf) {
        return -ENOMEM;
    }
    s->tx_cap = TCP_TX_CAP;
    s->tx_mask = TCP_TX_CAP - 1U;
    return 0;
}

/* The round trip of the oldest in flight, kept as RFC 6298 keeps it: a
 * smoothed time and its variation, and the wait before a retransmission
 * from the two, never under a fifth of a second. */
static void tcp_rtt_sample(struct socket *s, uint32_t ms) {
    if (s->srtt_ms == 0U) {
        s->srtt_ms = ms ? ms : 1U;
        s->rttvar_ms = s->srtt_ms / 2U;
    } else {
        uint32_t diff = s->srtt_ms > ms ? s->srtt_ms - ms : ms - s->srtt_ms;
        s->rttvar_ms = (3U * s->rttvar_ms + diff) / 4U;
        s->srtt_ms = (7U * s->srtt_ms + ms) / 8U;
    }
    uint32_t rto = s->srtt_ms + 4U * s->rttvar_ms;
    s->rto_ms = rto < TCP_RTO_MIN_MS ? TCP_RTO_MIN_MS : rto;
}

/* Arms the timer for what is out there, from now: the wait in ticks of the
 * clock, which are ten milliseconds. */
static void tcp_arm_timer(struct socket *s, uint64_t now) {
    s->rto_at = now + (uint64_t)((s->rto_ms + 9U) / 10U);
    s->sent_ms = net_now_ms();
    s->rtt_fresh = true;
}

/* A connection's numbers at its start: the SYN takes the first, and is
 * out there until the peer answers it.  net_lock held. */
static void tcp_new_sender(struct socket *s, uint32_t iss) {
    s->snd_una = iss;
    s->snd_nxt = iss + 1U;
    s->tx_end = iss + 1U;
    s->fin_queued = false;
    s->snd_wnd = 0U;
    s->snd_wl1 = 0U;
    s->snd_wl2 = 0U;
    s->cwnd = TCP_IW_SEGS * TCP_MSS;
    s->ssthresh = TCP_SSTHRESH_INIT;
    s->cwnd_acked = 0U;
    s->srtt_ms = 0U;
    s->rttvar_ms = 0U;
    s->rto_ms = TCP_RTO_MIN_MS;
    s->retries = 0U;
    s->timed_out = false;
    tcp_arm_timer(s, timer_ticks());
}

/* The peer has not said for long enough that what is out there came: the
 * connection is given up, and the program's next call on the socket says
 * so.  net_lock held. */
static void tcp_abort(struct socket *s) {
    s->state = TCP_CLOSED;
    s->rto_at = 0U;
    s->timed_out = true;
    s->peer_closed = true;
    proc_wakeup(s);
    poll_wake();
}

/* The oldest of what is out there, again: a segment's worth from snd_una,
 * with the FIN when it comes to its number.  net_lock held. */
static void tcp_resend(struct socket *s) {
    bool last_is_fin = (s->fin_queued && s->snd_nxt == s->tx_end);
    uint32_t data_end = s->snd_nxt - (last_is_fin ? 1U : 0U);
    uint32_t avail = data_end - s->snd_una;
    uint32_t len = avail < TCP_MSS ? avail : TCP_MSS;
    bool fin = (last_is_fin && len == avail);
    tcp_emit(s, s->snd_una, TCP_ACK | (len > 0U ? TCP_PSH : 0U) | (fin ? TCP_FIN : 0U), len);
}

static bool tcp_output_step(struct socket *s);

/* The tick of a socket whose time has come (net_tick, net_lock held).
 * With nothing of the socket's out there, the tick is about the peer's
 * window: shut, with bytes waiting, one goes past the window's edge, a
 * probe, which every receiver answers with its window; open, what could not
 * go when it was tried goes now.  With something out there, the oldest of
 * it goes again, with the wait doubled each time, seven times at the most,
 * and then the connection is given up.  A loss is the count's business as
 * well: half of what was in flight becomes the count's ceiling, and the
 * count starts again from one segment. */
static void tcp_timer(struct socket *s, uint64_t now) {
    bool open = (s->state == TCP_ESTABLISHED || s->state == TCP_FIN_WAIT ||
                 s->state == TCP_CLOSE_WAIT);
    if (s->snd_una == s->snd_nxt) {
        uint32_t left = s->tx_end - s->snd_nxt; /* what has not gone, the FIN counted as one */
        if (!open || left == 0U) {
            s->rto_at = 0U;
            return;
        }
        if (s->snd_wnd != 0U) {
            tcp_output_step(s);
            tcp_output_step(s);
            if (s->snd_una != s->snd_nxt || s->tx_end == s->snd_nxt) {
                return; /* out there with its timer armed, or all gone */
            }
            s->rto_at = now + (TCP_RTO_MIN_MS / 10U);
            return;
        }
        s->retries++;
        if (s->retries > TCP_MAX_PROBES) {
            tcp_abort(s);
            return;
        }
        bool fin = (left == 1U && s->fin_queued); /* the FIN alone is what waits */
        tcp_emit(s, s->snd_nxt, TCP_ACK | (fin ? TCP_FIN : 0U), fin ? 0U : 1U);
        s->rtt_fresh = false;
        s->rto_ms = s->rto_ms * 2U < TCP_RTO_MAX_MS ? s->rto_ms * 2U : TCP_RTO_MAX_MS;
        s->rto_at = now + (uint64_t)((s->rto_ms + 9U) / 10U);
        return;
    }

    if (s->retries >= TCP_MAX_RETX) {
        tcp_abort(s);
        return;
    }
    s->retries++;
    uint32_t half = (s->snd_nxt - s->snd_una) / 2U;
    s->ssthresh = half > 2U * TCP_MSS ? half : 2U * TCP_MSS;
    s->cwnd = TCP_MSS;
    s->cwnd_acked = 0U;
    s->wnd_told = tcp_rx_room(s);
    if (s->state == TCP_SYN_SENT) {
        tcp_send_seg(s->remote_ip, s->local_port, s->remote_port, s->snd_una, 0,
                     TCP_SYN, (uint16_t)s->wnd_told, NULL, 0);
    } else if (s->state == TCP_SYN_RCVD) {
        tcp_send_seg(s->remote_ip, s->local_port, s->remote_port, s->snd_una, s->rcv_nxt,
                     TCP_SYN | TCP_ACK, (uint16_t)s->wnd_told, NULL, 0);
    } else {
        tcp_resend(s);
    }
    s->rtt_fresh = false;
    s->rto_ms = s->rto_ms * 2U < TCP_RTO_MAX_MS ? s->rto_ms * 2U : TCP_RTO_MAX_MS;
    s->rto_at = now + (uint64_t)((s->rto_ms + 9U) / 10U);
}

/* The peer's window is shut, nothing of this socket's is out there to
 * bring a word on it back, and bytes wait: the clock asks about the
 * window, in its time.  net_lock held. */
static void tcp_probe_when_shut(struct socket *s) {
    if (s->rto_at == 0U && s->snd_una == s->snd_nxt && s->snd_wnd == 0U &&
        s->tx_end != s->snd_nxt) {
        s->retries = 0U;
        s->rto_ms = TCP_RTO_MIN_MS;
        tcp_arm_timer(s, timer_ticks());
    }
}

/* Sends the next segment of the connection if the peer's window and this
 * sender's own count leave one room, and says whether another could go
 * after it.  One segment at a time, because a segment is a round trip of
 * the device under the lock: a thread lets the lock go between two, and
 * the receive path lets two go for each acknowledgement that comes, which
 * is what lets the count grow.  A segment is whole, 1400 bytes or the end
 * of what is queued, unless it is the peer's window that holds it; held
 * by this sender's own count, it waits whole for the next acknowledgement.
 * Asked from inside another socket's send, it waits for the clock's next
 * tick.  net_lock held. */
static bool tcp_output_step(struct socket *s) {
    if (net_sending != 0) {
        /* Another socket's send of this machine is on the stack, with its
         * peer's handler in it: the clock gives this socket its turn */
        if (s->tx_end != s->snd_nxt && s->rto_at == 0U) {
            s->rto_at = timer_ticks() + 1U;
        }
        return false;
    }
    if (s->state != TCP_ESTABLISHED && s->state != TCP_FIN_WAIT &&
        s->state != TCP_CLOSE_WAIT) {
        return false;
    }
    uint32_t left = s->tx_end - s->snd_nxt; /* what has not gone, the FIN counted as one */
    if (left == 0U) {
        return false;
    }
    uint32_t flight = s->snd_nxt - s->snd_una;
    uint32_t limit = s->snd_wnd < s->cwnd ? s->snd_wnd : s->cwnd;
    uint32_t room = flight < limit ? limit - flight : 0U;
    uint32_t data_left = left - (s->fin_queued ? 1U : 0U);
    uint32_t len = data_left < TCP_MSS ? data_left : TCP_MSS;
    if (len > room) {
        /* Not room for the whole of it.  Where the peer's window is what
         * holds it, a part goes once that is more than half a segment: a
         * sender that dribbles the last of a window out makes the receiver
         * say its room back in as little pieces.  Where this sender's own
         * count holds it, the segment waits whole. */
        if (s->cwnd < s->snd_wnd || room <= TCP_MSS / 2U) {
            if (flight == 0U && s->snd_wnd == 0U) {
                tcp_probe_when_shut(s);
            }
            return false;
        }
        len = room;
    }
    bool fin = (s->fin_queued && len == data_left && room >= len + 1U);
    if (len == 0U && !fin) {
        if (flight == 0U && s->snd_wnd == 0U) {
            tcp_probe_when_shut(s);
        }
        return false;
    }
    uint32_t seq = s->snd_nxt;
    bool was_idle = (flight == 0U);
    /* The number moves first: on this machine the answer comes back from
     * inside the send, and must find this segment among those sent */
    s->snd_nxt = seq + len + (fin ? 1U : 0U);
    s->sent_ms = net_now_ms();
    int rc = tcp_emit(s, seq, TCP_ACK | TCP_PSH | (fin ? TCP_FIN : 0U), len);
    if (rc < 0) {
        s->snd_nxt = seq;
        if (was_idle) {
            s->rto_at = timer_ticks() + (TCP_RTO_MIN_MS / 10U); /* tried again by the clock */
        }
        return false;
    }
    if (was_idle && s->snd_una != s->snd_nxt) {
        /* Nothing else of this socket's was out there: the wait begins now */
        s->retries = 0U;
        tcp_arm_timer(s, timer_ticks());
    }
    return s->tx_end != s->snd_nxt;
}

/* What a thread lets go before it returns from a call: every segment that
 * can go now, the lock let go between two. */
static void tcp_flush(struct socket *s) {
    for (;;) {
        uint64_t daif = spin_lock_irqsave(&net_lock);
        bool more = tcp_output_step(s);
        spin_unlock_irqrestore(&net_lock, daif);
        if (!more) {
            return;
        }
    }
}

/* What an acknowledgement says.  It is of this socket's bytes only if its
 * number is not before the oldest unacknowledged and not past the newest
 * sent.  The room the peer has moves with the newest word on it: a segment
 * from before the last that was allowed to say does not take it back.  Of
 * the bytes it says came, the timer is armed again for the rest, or put
 * out with none; the round trip is kept from the oldest, when it went but
 * once; and the count grows, by what came while it is under ssthresh, and
 * by a segment's worth for a round trip's worth of what came after.
 * net_lock held. */
static void tcp_got_ack(struct socket *s, uint32_t ack, uint32_t seq, uint16_t window) {
    if (seq_after(ack, s->snd_nxt) || seq_before(ack, s->snd_una)) {
        return;
    }
    if (seq_after(seq, s->snd_wl1) || (seq == s->snd_wl1 && !seq_before(ack, s->snd_wl2))) {
        s->snd_wnd = window;
        s->snd_wl1 = seq;
        s->snd_wl2 = ack;
    }
    if (ack == s->snd_una) {
        tcp_probe_when_shut(s);
        return;
    }
    uint32_t newly = ack - s->snd_una;
    s->snd_una = ack;
    if (s->snd_una == s->snd_nxt) {
        s->rto_at = 0U; /* nothing of this socket's is out there */
    } else {
        if (s->rtt_fresh) {
            tcp_rtt_sample(s, (uint32_t)(net_now_ms() - s->sent_ms));
        }
        tcp_arm_timer(s, timer_ticks());
        s->retries = 0U;
    }
    if (s->cwnd < s->ssthresh) {
        s->cwnd += newly;
    } else {
        s->cwnd_acked += newly;
        if (s->cwnd_acked >= s->cwnd) {
            s->cwnd_acked = 0U;
            s->cwnd += TCP_MSS;
        }
    }
    /* A thread waiting for room in the ring, or for the end of what it
     * wrote to be said to have come */
    proc_wakeup(s);
    tcp_probe_when_shut(s);
}

/* A socket the app has let go of, whose FIN was said to have come: with the
 * peer's FIN in as well the connection is closed, and the slot stays a
 * moment for a FIN of the peer's that comes again.  net_lock held. */
static void tcp_fin_done(struct socket *s, uint64_t now) {
    if (s->fin_queued && s->snd_una == s->tx_end && s->peer_closed &&
        s->state == TCP_FIN_WAIT) {
        s->state = TCP_TIME_WAIT;
        s->close_tick = now;
    }
}

/* net_lock held by the caller.  The window is the caller's to give: it is
 * the receiver's word to the sender, and no business of the sender's. */
static int tcp_send_seg(uint32_t dst_ip, uint16_t sport, uint16_t dport,
                        uint32_t seq, uint32_t ack, uint8_t flags, uint16_t win,
                        const void *data, size_t len) {
    if (len > TCP_MSS) {
        len = TCP_MSS;
    }
    uint8_t seg[sizeof(struct tcp_hdr) + TCP_MSS];
    tcp_fill_hdr(sport, dport, seq, ack, flags, win, (struct tcp_hdr *)seg);
    if (len > 0 && data) {
        memcpy(seg + sizeof(struct tcp_hdr), data, len);
    }
    return tcp_send_built(dst_ip, seg, sizeof(struct tcp_hdr) + len);
}

/* The segment a socket sends on its own connection: its numbers and the
 * room it has.  net_lock held. */
static int tcp_send_on(struct socket *s, uint8_t flags, const void *data, size_t len) {
    s->wnd_told = tcp_rx_room(s);
    return tcp_send_seg(s->remote_ip, s->local_port, s->remote_port,
                        s->snd_nxt, s->rcv_nxt, flags, (uint16_t)s->wnd_told, data, len);
}

/* A thread that read from a socket says what room that made, so that a
 * sender left with none goes on.  The address had first, then the segment
 * under net_lock, and only while the connection is still one to tell. */
static void tcp_tell_room(struct socket *s) {
    if (!arp_ready(s->remote_ip)) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    if (s->used && (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT)) {
        tcp_send_on(s, TCP_ACK, NULL, 0);
    }
    spin_unlock_irqrestore(&net_lock, daif);
}

static ssize_t sock_send_internal(struct socket *s, const void *buf, size_t len,
                                  bool nonblock);

/* What a program writes on a connection goes into the send ring and the
 * call returns once it is there, with as much of it gone as the peer's
 * window and the sender's count let go at the time.  On a connection the
 * peer has not said yes to yet it waits in the ring for that.  A blocking
 * send waits for room in the ring; a non-blocking one says how much went
 * in.  A place is always left for the FIN that close will queue. */
static ssize_t tcp_send_stream(struct socket *s, const void *buf, size_t len, bool nonblock) {
    size_t done = 0;
    for (;;) {
        uint64_t daif = spin_lock_irqsave(&net_lock);
        if (!s->used) {
            spin_unlock_irqrestore(&net_lock, daif);
            return done > 0 ? (ssize_t)done : -EBADF;
        }
        if (s->timed_out) {
            spin_unlock_irqrestore(&net_lock, daif);
            return done > 0 ? (ssize_t)done : -ETIMEDOUT;
        }
        if (s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT &&
            s->state != TCP_SYN_RCVD) {
            spin_unlock_irqrestore(&net_lock, daif);
            return done > 0 ? (ssize_t)done : -EPIPE;
        }
        uint32_t room = (s->tx_cap - 1U) - (s->tx_end - s->snd_una);
        if (done < len && room != 0U) {
            uint32_t n = (uint32_t)(len - done) < room ? (uint32_t)(len - done) : room;
            tcp_ring_put(s, s->tx_end, (const uint8_t *)buf + done, n);
            s->tx_end += n;
            done += n;
            spin_unlock_irqrestore(&net_lock, daif);
            tcp_flush(s);
            if (nonblock) {
                return (ssize_t)done;
            }
            continue;
        }
        if (done == len) {
            spin_unlock_irqrestore(&net_lock, daif);
            return (ssize_t)done;
        }
        struct proc *p = proc_current();
        if (nonblock) {
            spin_unlock_irqrestore(&net_lock, daif);
            return done > 0 ? (ssize_t)done : -EAGAIN;
        }
        if (p && sig_actionable_mask(p) != 0) {
            spin_unlock_irqrestore(&net_lock, daif);
            return done > 0 ? (ssize_t)done : -EINTR;
        }
        /* Until an acknowledgement makes room in the ring, or the
         * connection is given up */
        proc_sleep_unlock(s, &net_lock);
        spin_unlock_irqrestore(&net_lock, daif);
    }
}
static ssize_t sock_recv_internal(struct socket *s, void *buf, size_t len,
                                  bool nonblock);
static ssize_t sock_recv_datagram(struct socket *s, void *buf, size_t len,
                                  uint32_t *from_ip, uint16_t *from_port, bool nonblock);

#define TCP_FIN_WAIT_TICKS 600UL  /* give up on a peer that never finishes */
#define TCP_TIME_WAIT_TICKS 20UL  /* 200 ms: enough for retransmitted FINs */

/* Free a socket slot that the app already closed (net_lock held or single
 * threaded caller). */
static void sock_reap_closed(struct socket *s) {
    uint8_t *rx_buf = s->rx_buf;
    uint8_t *tx_buf = s->tx_buf;
    memset(s, 0, sizeof(*s));
    if (rx_buf) {
        kfree(rx_buf);
    }
    if (tx_buf) {
        kfree(tx_buf);
    }
}

/* Retire lingering sockets whose time is up.  Callers may hold net_lock. */
static void net_reap_closed(void) {
    uint64_t now = timer_ticks();
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct socket *s = &sockets[i];
        if (!s->used || !s->closing) {
            continue;
        }
        uint64_t limit = (s->state == TCP_TIME_WAIT) ? TCP_TIME_WAIT_TICKS
                                                     : TCP_FIN_WAIT_TICKS;
        /* What was sent and not said to have come is the timer's to give
         * up on, in its own time: the slot stays until it does */
        bool out_there = (s->rto_at != 0U && s->snd_una != s->snd_nxt);
        if (s->state == TCP_CLOSED || (!out_there && now - s->close_tick >= limit)) {
            sock_reap_closed(s);
        }
    }
}

/* The stack's share of the clock's tick, from the timer's interrupt on the
 * first CPU: for every socket whose oldest in flight has waited its fill,
 * that goes again; and the slots the programs have let go of are given
 * back in their time.  The lock is taken as every other way in takes it. */
void net_tick(void) {
    uint64_t daif = spin_lock_irqsave(&net_lock);
    uint64_t now = timer_ticks();
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct socket *s = &sockets[i];
        if (s->used && s->rto_at != 0U && (int64_t)(now - s->rto_at) >= 0) {
            tcp_timer(s, now);
        }
    }
    net_reap_closed();
    spin_unlock_irqrestore(&net_lock, daif);
}

static struct socket *alloc_sock(int type) {
    net_reap_closed();
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (!sockets[i].used) {
            struct socket *s = &sockets[i];
            memset(s, 0, sizeof(*s));
            s->used = true;
            s->type = type;
            s->rx_cap = (type == SOCK_STREAM || type == SOCK_DGRAM) ? INET_RX_CAP : SOCK_RX_CAP;
            s->rx_mask = s->rx_cap - 1U;
            s->rx_buf = (uint8_t *)kmalloc(s->rx_cap);
            if (!s->rx_buf) {
                s->used = false;
                return NULL;
            }
            return s;
        }
    }
    /* Full: a connection the app closed longest ago yields its slot */
    struct socket *oldest = NULL;
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct socket *s = &sockets[i];
        if (s->used && s->closing && (!oldest || s->close_tick < oldest->close_tick)) {
            oldest = s;
        }
    }
    if (oldest) {
        sock_reap_closed(oldest);
        return alloc_sock(type);
    }
    return NULL;
}

/* Bytes into a socket's ring at `pos` of its counting, which goes on past
 * its end: the ring is a power of two long and wraps at a mask.  net_lock
 * held. */
static void sock_ring_put(struct socket *s, uint32_t pos, const uint8_t *src, size_t n) {
    size_t at = pos & s->rx_mask;
    size_t first = s->rx_cap - at;
    if (first > n) {
        first = n;
    }
    memcpy(s->rx_buf + at, src, first);
    memcpy(s->rx_buf, src + first, n - first);
}

static void sock_ring_get(struct socket *s, uint32_t pos, uint8_t *dst, size_t n) {
    size_t at = pos & s->rx_mask;
    size_t first = s->rx_cap - at;
    if (first > n) {
        first = n;
    }
    memcpy(dst, s->rx_buf + at, first);
    memcpy(dst + first, s->rx_buf, n - first);
}

/* A datagram whole into the ring of a socket, behind a head that says how
 * long it is and who sent it; or not at all, when the ring has not the
 * room for the whole of it.  A datagram is not a piece of a stream, and
 * half of one is worth nothing.  Says whether it went in.  net_lock held. */
static bool sock_rx_put_datagram(struct socket *s, uint32_t from_ip, uint16_t from_port,
                                 const uint8_t *data, size_t len) {
    if (s->rx_cap - (s->rx_wpos - s->rx_rpos) < DG_HEAD + len) {
        return false;
    }
    uint8_t head[DG_HEAD];
    head[0] = (uint8_t)(len >> 8);
    head[1] = (uint8_t)len;
    head[2] = (uint8_t)(from_ip >> 24);
    head[3] = (uint8_t)(from_ip >> 16);
    head[4] = (uint8_t)(from_ip >> 8);
    head[5] = (uint8_t)from_ip;
    head[6] = (uint8_t)(from_port >> 8);
    head[7] = (uint8_t)from_port;
    sock_ring_put(s, s->rx_wpos, head, DG_HEAD);
    sock_ring_put(s, s->rx_wpos + DG_HEAD, data, len);
    s->rx_wpos += (uint32_t)(DG_HEAD + len);
    proc_wakeup(s);
    sock_notify_poll();
    return true;
}

/* Puts in the ring what fits of `len` bytes, and says how many that was:
 * the rest was not kept, and so must not be said to have come.  What fits
 * is counted from the room there was and from what this has kept so far:
 * a segment may come whole past the edge of the window, on an older word
 * on the room, and the ring takes of it no more than it has.  net_lock
 * held. */
static size_t sock_rx_push(struct socket *s, const uint8_t *data, size_t len) {
    size_t kept = 0;
    while (kept < len && s->rx_wpos + (uint32_t)kept - s->rx_rpos < s->rx_cap) {
        s->rx_buf[(s->rx_wpos + (uint32_t)kept) & s->rx_mask] = data[kept];
        kept++;
    }
    s->rx_wpos += (uint32_t)kept;
    proc_wakeup(s);
    sock_notify_poll();
    return kept;
}

static void handle_arp(const uint8_t *pkt, size_t len) {
    if (len < sizeof(struct arp_pkt)) {
        return;
    }
    const struct arp_pkt *arp = (const struct arp_pkt *)pkt;
    if (ntohs(arp->htype) != 1 || ntohs(arp->ptype) != ETH_TYPE_IPV4) {
        return;
    }
    uint32_t spa = ntohl(arp->spa);
    uint32_t tpa = ntohl(arp->tpa);
    arp_learn(spa, arp->sha);

    if (ntohs(arp->oper) == 1 && tpa == my_ip) {
        send_arp(2, spa, arp->sha);
    }
}

static void handle_icmp(uint32_t src_ip, const uint8_t *pkt, size_t len) {
    if (len < sizeof(struct icmp_hdr)) {
        return;
    }
    const struct icmp_hdr *ih = (const struct icmp_hdr *)pkt;
    if (ih->type == 8 && ih->code == 0) {
        /* Echo Request -> send Echo Reply */
        if (len > 1400U) return;
        uint8_t reply[1400];
        memcpy(reply, pkt, len);
        struct icmp_hdr *rh = (struct icmp_hdr *)reply;
        rh->type = 0;
        rh->checksum = 0;
        rh->checksum = htons(checksum16(reply, len, 0));
        send_ipv4(src_ip, IP_PROTO_ICMP, reply, len);
    } else if (ih->type == 0 && ih->code == 0) {
        ping_replies[ping_reply_n % PING_REPLIES].id  = ntohs(ih->id);
        ping_replies[ping_reply_n % PING_REPLIES].seq = ntohs(ih->seq);
        ping_reply_n++;
        proc_wakeup(&ping_chan);
    } else if (ih->type == 3 && len >= 8U + 20U + sizeof(struct udp_hdr)) {
        /* Destination unreachable (port closed, usually): the datagram that
         * triggered it is quoted after the 8-byte header.  Report the error
         * on the UDP socket that sent it, as Linux does (ECONNREFUSED). */
        const struct ipv4_hdr *orig = (const struct ipv4_hdr *)(pkt + 8);
        uint32_t ihl = (uint32_t)(orig->ver_ihl & 0x0FU) * 4U;
        if (orig->proto != IP_PROTO_UDP || ihl < 20U || len < 8U + ihl + sizeof(struct udp_hdr)) {
            return;
        }
        const struct udp_hdr *ouh = (const struct udp_hdr *)(pkt + 8U + ihl);
        uint16_t lport = ntohs(ouh->src_port);
        uint16_t rport = ntohs(ouh->dst_port);
        uint32_t rip   = ntohl(orig->dst_ip);
        for (int i = 0; i < MAX_SOCKETS; i++) {
            struct socket *s = &sockets[i];
            if (s->used && s->type == SOCK_DGRAM && s->local_port == lport &&
                s->remote_port == rport && s->remote_ip == rip) {
                s->reset = true;
                proc_wakeup(s);
                poll_wake();
                break;
            }
        }
    }
}

static void handle_udp(uint32_t src_ip, const uint8_t *pkt, size_t len,
                       const struct ipv4_hdr *orig_ip) {
    if (len < sizeof(struct udp_hdr)) {
        return;
    }
    const struct udp_hdr *uh = (const struct udp_hdr *)pkt;
    uint16_t dport = ntohs(uh->dst_port);
    uint16_t sport = ntohs(uh->src_port);
    size_t ulen = ntohs(uh->len);
    if (ulen < sizeof(struct udp_hdr) || ulen > len) {
        return;
    }
    const uint8_t *payload = pkt + sizeof(struct udp_hdr);
    size_t plen = ulen - sizeof(struct udp_hdr);

    /* DHCP replies are consumed by the built-in DHCP client */
    if (dport == DHCP_CLIENT_PORT) {
        if (plen <= sizeof(dhcp_rx_buf)) {
            memcpy(dhcp_rx_buf, payload, plen);
            dhcp_rx_len = (uint32_t)plen;
            proc_wakeup(&dhcp_chan);
        }
        return;
    }

    bool bound = false;
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct socket *s = &sockets[i];
        if (!s->used || s->type != SOCK_DGRAM || s->local_port != dport) {
            continue;
        }
        bound = true;
        /* A socket connected to one peer hears from that peer alone */
        if (s->state == TCP_ESTABLISHED &&
            (s->remote_ip != src_ip || s->remote_port != sport)) {
            continue;
        }
        /* Whole or not at all: a datagram the ring has no room for is
         * dropped here, as one might be on the way */
        sock_rx_put_datagram(s, src_ip, sport, payload, plen);
        return;
    }
    if (bound) {
        return; /* the port is somebody's, and that one talks to another */
    }

    /* Nobody bound to this port: tell the sender (ICMP destination
     * unreachable / port), quoting the IP header and the UDP header */
    if (orig_ip) {
        uint8_t icmp[8 + 20 + sizeof(struct udp_hdr)];
        memset(icmp, 0, sizeof(icmp));
        icmp[0] = 3;
        icmp[1] = 3;
        memcpy(icmp + 8, orig_ip, 20);
        memcpy(icmp + 8 + 20, pkt, sizeof(struct udp_hdr));
        uint16_t ck = htons(checksum16(icmp, sizeof(icmp), 0));
        memcpy(icmp + 2, &ck, sizeof(ck));
        send_ipv4(src_ip, IP_PROTO_ICMP, icmp, sizeof(icmp));
    }
}

static void handle_tcp(uint32_t src_ip, const uint8_t *pkt, size_t len) {
    if (len < sizeof(struct tcp_hdr)) {
        return;
    }
    const struct tcp_hdr *th = (const struct tcp_hdr *)pkt;
    uint32_t hdr_len = (uint32_t)(th->data_off >> 4) * 4U;
    if (hdr_len < sizeof(struct tcp_hdr) || hdr_len > len) {
        return;
    }

    uint16_t sport = ntohs(th->src_port);
    uint16_t dport = ntohs(th->dst_port);
    uint32_t seq   = ntohl(th->seq);
    uint32_t ack   = ntohl(th->ack);
    uint8_t  flags = th->flags;
    uint16_t window = ntohs(th->window);
    const uint8_t *payload = pkt + hdr_len;
    size_t plen = len - hdr_len;
    uint32_t fin_seq = seq + (uint32_t)plen; /* the number the FIN takes, if there is one */
    uint32_t seg_seq = seq; /* the segment's own number, before what was seen is cut off it */

    /* 1. Exact 4-tuple match */
    struct socket *match = NULL;
    struct socket *listener = NULL;
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct socket *s = &sockets[i];
        if (!s->used || s->type != SOCK_STREAM) {
            continue;
        }
        if (s->state == TCP_LISTEN) {
            if (s->local_port == dport) {
                listener = s;
            }
            continue;
        }
        if (s->local_port == dport && s->remote_ip == src_ip && s->remote_port == sport) {
            match = s;
            break;
        }
    }

    /* 2. Incoming SYN to listening socket: a connection.  It is answered
     * at once and is half made until the answer is acknowledged; a SYN
     * come again finds it below, and the answer goes again. */
    if (!match && listener && (flags & TCP_SYN) && !(flags & TCP_ACK)) {
        uint32_t qcount = listener->accept_tail - listener->accept_head;
        if (qcount >= ACCEPT_Q_CAP) {
            return;
        }
        struct socket *child = alloc_sock(SOCK_STREAM);
        if (!child) {
            return;
        }
        if (tcp_tx_alloc(child) < 0) {
            sock_reap_closed(child);
            return;
        }
        child->local_ip    = my_ip;
        child->local_port  = dport;
        child->remote_ip   = src_ip;
        child->remote_port = sport;
        child->rcv_nxt = seq + 1U;
        uint32_t iss = tcp_isn;
        tcp_isn += 64000U;
        tcp_new_sender(child, iss);
        child->snd_wnd = window; /* the room the SYN says of */
        child->snd_wl1 = seq;
        child->state   = TCP_SYN_RCVD;

        /* Send SYN+ACK, with the room the child has */
        tcp_send_seg(src_ip, dport, sport, iss, child->rcv_nxt,
                     TCP_SYN | TCP_ACK, (uint16_t)tcp_rx_room(child), NULL, 0);

        listener->accept_q[listener->accept_tail % ACCEPT_Q_CAP] = child;
        listener->accept_tail++;
        proc_wakeup(listener);
        poll_wake();
        return;
    }

    if (!match) {
        if (!(flags & TCP_RST)) {
            tcp_send_seg(src_ip, dport, sport, ack, seq + (uint32_t)plen + 1U, TCP_RST | TCP_ACK, 0,
                         NULL, 0);
        }
        return;
    }

    if (flags & TCP_RST) {
        match->reset = true;
        match->peer_closed = true;
        match->state = TCP_CLOSED;
        match->rto_at = 0U;
        proc_wakeup(match);
        poll_wake();
        return;
    }
    struct socket *s = match;

    /* What came before this socket's number is not kept again.  Of a
     * segment that begins before it and ends after, the part in order is
     * kept; the rest is said not to have come by the acknowledgement. */
    bool had_data = (plen > 0);
    if (plen > 0 && seq_before(seq, s->rcv_nxt)) {
        uint32_t seen = s->rcv_nxt - seq;
        if (seen >= (uint32_t)plen) {
            payload += plen;
            plen = 0;
        } else {
            payload += seen;
            plen -= seen;
            seq += seen;
        }
    }

    /* 3. The answer to a SYN this socket sent */
    if (s->state == TCP_SYN_SENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) && ack == s->snd_nxt) {
            s->rcv_nxt = seq + 1U;
            s->state = TCP_ESTABLISHED;
            s->snd_wnd = window;
            s->snd_wl1 = seq;
            s->snd_wl2 = ack;
            s->cwnd = TCP_IW_SEGS * TCP_MSS;
            tcp_got_ack(s, ack, seg_seq, window);
            tcp_send_on(s, TCP_ACK, NULL, 0);
            proc_wakeup(s);
            poll_wake();
        }
        return;
    }

    if (s->state == TCP_SYN_RCVD) {
        if ((flags & TCP_SYN) && !(flags & TCP_ACK)) {
            /* The SYN come again: its answer was lost on the way */
            tcp_send_seg(src_ip, dport, sport, s->snd_una, s->rcv_nxt,
                         TCP_SYN | TCP_ACK, (uint16_t)tcp_rx_room(s), NULL, 0);
            tcp_arm_timer(s, timer_ticks());
            return;
        }
        if (!(flags & TCP_ACK) || ack != s->snd_nxt) {
            return; /* not the answer to the SYN|ACK: the connection is not made */
        }
        s->state = TCP_ESTABLISHED;
        s->cwnd = TCP_IW_SEGS * TCP_MSS;
    }

    bool need_ack = false;
    if (s->closing) {
        /* The app is gone: the closing of the connection is finished for
         * it.  What is in order is acknowledged and kept by nobody, and
         * the number moves for that and for a FIN that is next, and for
         * nothing else: a segment from before, come again, does not take
         * the number back with it.  A FIN come again is answered as often
         * as it comes. */
        if (had_data) {
            if (plen > 0 && seq == s->rcv_nxt) {
                s->rcv_nxt += (uint32_t)plen;
            }
            need_ack = true;
        }
        if (flags & TCP_FIN) {
            if (fin_seq == s->rcv_nxt) {
                s->rcv_nxt += 1U;
                s->peer_closed = true;
            }
            need_ack = true;
        }
        if (flags & TCP_ACK) {
            tcp_got_ack(s, ack, seg_seq, window);
        }
        if (need_ack) {
            tcp_send_on(s, TCP_ACK, NULL, 0);
        }
        /* The FIN may have waited for the peer's window to open */
        tcp_output_step(s);
        tcp_output_step(s);
        tcp_fin_done(s, timer_ticks());
        return;
    }

    if (s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT) {
        return;
    }

    /* 4. Established: data in order goes to the program, the number moves
     * by what the ring kept and by nothing else, a FIN in order ends what
     * comes, and an acknowledgement lets more go. */
    if (plen > 0 && seq == s->rcv_nxt) {
        s->rcv_nxt += (uint32_t)sock_rx_push(s, payload, plen);
    }
    need_ack = had_data;
    if (flags & TCP_FIN) {
        if (fin_seq == s->rcv_nxt) {
            s->rcv_nxt += 1U;
            s->peer_closed = true;
            if (s->state == TCP_ESTABLISHED) {
                s->state = TCP_CLOSE_WAIT;
            }
            proc_wakeup(s);
            poll_wake();
        }
        need_ack = true;
    }
    if (flags & TCP_ACK) {
        tcp_got_ack(s, ack, seg_seq, window);
    }
    if (need_ack) {
        tcp_send_on(s, TCP_ACK, NULL, 0);
    }
    tcp_output_step(s);
    tcp_output_step(s);
}

void net_rx_frame(const uint8_t *frame, size_t len) {
    if (len < sizeof(struct eth_hdr)) {
        return;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    const struct eth_hdr *eth = (const struct eth_hdr *)frame;
    uint16_t etype = ntohs(eth->ethertype);
    const uint8_t *payload = frame + sizeof(struct eth_hdr);
    size_t plen = len - sizeof(struct eth_hdr);

    if (etype == ETH_TYPE_ARP) {
        handle_arp(payload, plen);
        spin_unlock_irqrestore(&net_lock, daif);
        return;
    }
    if (etype != ETH_TYPE_IPV4 || plen < sizeof(struct ipv4_hdr)) {
        spin_unlock_irqrestore(&net_lock, daif);
        return;
    }

    const struct ipv4_hdr *ip = (const struct ipv4_hdr *)payload;
    uint32_t ihl = (uint32_t)(ip->ver_ihl & 0x0FU) * 4U;
    if ((ip->ver_ihl >> 4) != 4 || ihl < sizeof(struct ipv4_hdr) || ihl > plen) {
        spin_unlock_irqrestore(&net_lock, daif);
        return;
    }
    uint16_t ip_len = ntohs(ip->total_len);
    if (ip_len < ihl || ip_len > plen) {
        spin_unlock_irqrestore(&net_lock, daif);
        return;
    }

    uint32_t src_ip = ntohl(ip->src_ip);
    uint32_t dst_ip = ntohl(ip->dst_ip);
    arp_learn(src_ip, eth->src);

    if (dst_ip != my_ip && dst_ip != 0xFFFFFFFFU && !dhcp_active) {
        spin_unlock_irqrestore(&net_lock, daif);
        return;
    }

    const uint8_t *l4 = payload + ihl;
    size_t l4_len = ip_len - ihl;

    if (ip->proto == IP_PROTO_ICMP) {
        handle_icmp(src_ip, l4, l4_len);
    } else if (ip->proto == IP_PROTO_TCP) {
        handle_tcp(src_ip, l4, l4_len);
    } else if (ip->proto == IP_PROTO_UDP) {
        handle_udp(src_ip, l4, l4_len, ip);
    }
    net_reap_closed();
    spin_unlock_irqrestore(&net_lock, daif);
}

/* Parse a DHCP reply; returns the message type (0 on malformed/xid mismatch) */
static uint32_t dhcp_parse_reply(const uint8_t *pkt, size_t len, uint32_t xid,
                                 uint32_t *yiaddr, uint32_t *subnet, uint32_t *router,
                                 uint32_t *server_id) {
    if (len < sizeof(struct dhcp_pkt) - sizeof(((struct dhcp_pkt *)0)->opts)) {
        return 0;
    }
    const struct dhcp_pkt *dp = (const struct dhcp_pkt *)pkt;
    if (dp->op != 2U || ntohl(dp->xid) != xid || ntohl(dp->magic) != DHCP_MAGIC_COOKIE) {
        return 0;
    }

    *yiaddr = ntohl(dp->yiaddr);
    *subnet = 0;
    *router = 0;
    *server_id = 0;

    const uint8_t *o = dp->opts;
    size_t olen = len - (sizeof(struct dhcp_pkt) - sizeof(((struct dhcp_pkt *)0)->opts));
    size_t i = 0;
    uint32_t msg_type = 0;
    while (i < olen) {
        uint8_t opt = o[i];
        if (opt == DHCP_OPT_END) {
            break;
        }
        if (opt == 0) { /* pad */
            i++;
            continue;
        }
        if (i + 1 >= olen) {
            break;
        }
        uint8_t olen_opt = o[i + 1];
        if (i + 2U + olen_opt > olen) {
            break;
        }
        const uint8_t *v = o + i + 2;
        if (opt == DHCP_OPT_MSG_TYPE && olen_opt >= 1) {
            msg_type = v[0];
        } else if (opt == DHCP_OPT_SUBNET && olen_opt == 4) {
            *subnet = ntohl(*(const uint32_t *)(const void *)v);
        } else if (opt == DHCP_OPT_ROUTER && olen_opt >= 4) {
            *router = ntohl(*(const uint32_t *)(const void *)v);
        } else if (opt == DHCP_OPT_SERVER_ID && olen_opt == 4) {
            *server_id = ntohl(*(const uint32_t *)(const void *)v);
        }
        i += 2U + olen_opt;
    }
    return msg_type;
}

static int dhcp_send_msg(uint8_t op_type, uint32_t xid, uint32_t req_ip, uint32_t server_id) {
    struct dhcp_pkt dp;
    memset(&dp, 0, sizeof(dp));
    dp.op    = 1U; /* BOOTREQUEST */
    dp.htype = 1U; /* Ethernet */
    dp.hlen  = 6U;
    dp.xid   = htonl(xid);
    dp.flags = htons(0x8000U); /* broadcast reply requested */
    memcpy(dp.chaddr, my_mac, 6);
    dp.magic = htonl(DHCP_MAGIC_COOKIE);

    uint8_t *o = dp.opts;
    size_t   n = 0;
    o[n++] = DHCP_OPT_MSG_TYPE;  o[n++] = 1; o[n++] = op_type;
    /* Option 61: Client Identifier (type 1 = Ethernet + 6-byte MAC) */
    o[n++] = 61; o[n++] = 7; o[n++] = 1;
    memcpy(o + n, my_mac, 6); n += 6;
    if (req_ip != 0) {
        uint32_t rip = htonl(req_ip);
        o[n++] = DHCP_OPT_REQ_IP; o[n++] = 4;
        memcpy(o + n, &rip, 4); n += 4;
    }
    if (server_id != 0) {
        uint32_t sid = htonl(server_id);
        o[n++] = DHCP_OPT_SERVER_ID; o[n++] = 4;
        memcpy(o + n, &sid, 4); n += 4;
    }
    o[n++] = DHCP_OPT_PARAM_REQ; o[n++] = 3;
    o[n++] = DHCP_OPT_SUBNET; o[n++] = DHCP_OPT_ROUTER; o[n++] = 6; /* dns, unused */
    o[n++] = DHCP_OPT_END;
    /* Zero-pad to 4-byte alignment for cleanliness */
    while (n & 3U) {
        o[n++] = 0;
    }

    struct udp_hdr uh;
    memset(&uh, 0, sizeof(uh));
    uh.src_port = htons(DHCP_CLIENT_PORT);
    uh.dst_port = htons(DHCP_SERVER_PORT);
    uh.len      = htons((uint16_t)(sizeof(uh) + sizeof(dp) - sizeof(dp.opts) + n));
    uh.checksum = 0;

    uint8_t pkt[sizeof(uh) + sizeof(dp) - sizeof(dp.opts) + 64];
    memset(pkt, 0, sizeof(pkt));
    memcpy(pkt, &uh, sizeof(uh));
    memcpy(pkt + sizeof(uh), &dp, sizeof(dp) - sizeof(dp.opts) + n);
    size_t total = sizeof(uh) + sizeof(dp) - sizeof(dp.opts) + n;

    struct udp_hdr *uh_out = (struct udp_hdr *)pkt;
    uint16_t csum = transport_checksum(my_ip, 0xFFFFFFFFU, IP_PROTO_UDP, pkt, total);
    uh_out->checksum = htons(csum ? csum : 0xFFFFU);

    return send_ipv4(0xFFFFFFFFU, IP_PROTO_UDP, pkt, total);
}

static bool dhcp_wait(uint32_t xid, uint8_t want_type, uint32_t *yiaddr, uint32_t *subnet,
                      uint32_t *router, uint32_t *server_id, uint64_t deadline_ms) {
    while (net_now_ms() < deadline_ms) {
        virtio_net_poll();
        if (dhcp_rx_len != 0) {
            uint32_t y = 0, s = 0, r = 0, sid = 0;
            uint32_t type = dhcp_parse_reply(dhcp_rx_buf, dhcp_rx_len, xid,
                                             &y, &s, &r, &sid);
            dhcp_rx_len = 0;
            if (type == want_type) {
                *yiaddr = y;
                *subnet = s;
                *router = r;
                *server_id = sid;
                return true;
            }
        }
        __asm__ volatile("yield" ::: "memory");
    }
    dhcp_rx_len = 0;
    return false;
}

/* Run DISCOVER/OFFER/REQUEST/ACK against the local NAT gateway (Apple vmnet).
 * Returns true and updates my_ip/net_netmask/net_gateway on success. */
static bool net_dhcp_discover(void) {
    static uint32_t xid = 0x4D414C49U; /* "MALI" + rotating salt */
    xid += (uint32_t)net_now_ms() | 1U;

    uint32_t yiaddr = 0, subnet = 0, router = 0, server_id = 0;

    /* DHCP DISCOVER is sent from 0.0.0.0; allow unicast replies during handshake */
    my_ip = 0;
    dhcp_active = true;

    for (int attempt = 0; attempt < 2; attempt++) {
        dhcp_rx_len = 0;
        if (dhcp_send_msg(DHCP_MSG_DISCOVER, xid, 0, 0) < 0) {
            continue;
        }
        uint64_t deadline = net_now_ms() + DHCP_TIMEOUT_MS;
        if (!dhcp_wait(xid, DHCP_MSG_OFFER, &yiaddr, &subnet, &router, &server_id, deadline)) {
            continue;
        }

        if (dhcp_send_msg(DHCP_MSG_REQUEST, xid, yiaddr, server_id) < 0) {
            continue;
        }
        deadline = net_now_ms() + DHCP_TIMEOUT_MS;
        if (!dhcp_wait(xid, DHCP_MSG_ACK, &yiaddr, &subnet, &router, &server_id, deadline)) {
            continue;
        }

        if (yiaddr == 0) {
            break;
        }
        my_ip = yiaddr;
        if (subnet != 0) {
            net_netmask = subnet;
        }
        if (router != 0) {
            net_gateway = router;
        }
        dhcp_active = false;
        return true;
    }
    dhcp_active = false;
    my_ip = NET_LOCAL_IP;
    return false;
}

static void format_ipv4(char *out, uint32_t ip) {
    /* "%u.%u.%u.%u" worst case: 3+1+3+1+3+1+3 + NUL = 16 bytes */
    size_t n = 0;
    for (int i = 3; i >= 0; i--) {
        uint32_t byte = (ip >> (i * 8)) & 0xFFU;
        char tmp[4];
        size_t t = 0;
        if (byte == 0) {
            tmp[t++] = '0';
        } else {
            char digits[4];
            size_t d = 0;
            while (byte > 0) {
                digits[d++] = (char)('0' + (byte % 10U));
                byte /= 10U;
            }
            while (d > 0) {
                tmp[t++] = digits[--d];
            }
        }
        for (size_t j = 0; j < t; j++) {
            out[n++] = tmp[j];
        }
        if (i > 0) {
            out[n++] = '.';
        }
    }
    out[n] = '\0';
}

void net_init(void) {
    spin_init(&net_lock);
    memset(arp_cache, 0, sizeof(arp_cache));
    memset(sockets, 0, sizeof(sockets));
    if (!virtio_net_present()) {
        return;
    }
    virtio_net_get_mac(my_mac);

    my_ip      = NET_LOCAL_IP;
    net_netmask = NET_NETMASK_IP;
    net_gateway = NET_GATEWAY_IPV;

    char ip_s[16], nm_s[16], gw_s[16];
    if (pci_has_ecam() && net_dhcp_discover()) {
        format_ipv4(ip_s, my_ip);
        format_ipv4(nm_s, net_netmask);
        format_ipv4(gw_s, net_gateway);
        kprintf("[net]  DHCP lease %s/%s gw %s\n", ip_s, nm_s, gw_s);
        kprintf("[net]  IPv4 stack initialized (ip=%s gw=%s)\n", ip_s, gw_s);
    } else {
        format_ipv4(ip_s, my_ip);
        format_ipv4(nm_s, net_netmask);
        format_ipv4(gw_s, net_gateway);
        kprintf("[net]  IPv4 stack initialized (ip=%s/24 gw=%s)\n", ip_s, gw_s);
    }
}

/* Whether the reply with this number came since the `seen`-th reply:
 * net_lock held */
static bool ping_came(uint16_t id, uint16_t seq, uint32_t seen) {
    uint32_t oldest = ping_reply_n > PING_REPLIES ? ping_reply_n - PING_REPLIES : 0;
    for (uint32_t i = seen > oldest ? seen : oldest; i < ping_reply_n; i++) {
        if (ping_replies[i % PING_REPLIES].id == id && ping_replies[i % PING_REPLIES].seq == seq) {
            return true;
        }
    }
    return false;
}

int net_ping(uint32_t dst_ip, uint16_t seq, uint32_t *rtt_ms_out) {
    if (!virtio_net_present()) {
        return -EIO;
    }

    uint8_t pkt[sizeof(struct icmp_hdr) + 32];
    struct icmp_hdr *ih = (struct icmp_hdr *)pkt;
    ih->type     = 8; /* Echo Request */
    ih->code     = 0;
    ih->checksum = 0;
    /* The number of the ping is its process and its count: a reply is then
     * the reply to one ping, whoever else is pinging */
    struct proc *me = proc_current();
    uint16_t id = (uint16_t)(me ? me->pid : 0);
    ih->id       = htons(id);
    ih->seq      = htons(seq);
    for (int i = 0; i < 32; i++) {
        pkt[sizeof(struct icmp_hdr) + i] = (uint8_t)(0x41 + (i % 26));
    }
    ih->checksum = htons(checksum16(pkt, sizeof(pkt), 0));

    uint64_t daif = spin_lock_irqsave(&net_lock);
    uint32_t seen = ping_reply_n; /* the replies before this request are not its */
    spin_unlock_irqrestore(&net_lock, daif);

    uint64_t t0 = timer_uptime_ms();
    int rc = send_from_thread(dst_ip, IP_PROTO_ICMP, pkt, sizeof(pkt));
    if (rc < 0) {
        return rc;
    }

    bool got = false;
    uint64_t deadline = timer_ticks() + 200; /* 2 s timeout */
    while (timer_ticks() < deadline) {
        virtio_net_poll();
        daif = spin_lock_irqsave(&net_lock);
        got = ping_came(id, seq, seen);
        spin_unlock_irqrestore(&net_lock, daif);
        if (got) {
            break;
        }
        struct proc *p = proc_current();
        if (p && sig_actionable_mask(p) != 0) {
            return -EINTR;
        }
        proc_sleep_ticks(1);
    }

    if (!got) {
        return -EAGAIN;
    }
    if (rtt_ms_out) {
        *rtt_ms_out = (uint32_t)(timer_uptime_ms() - t0);
    }
    return 0;
}

/* True when an address/lease was obtained (connect attempts can proceed) */
bool net_has_link(void) {
    return my_ip != 0;
}

struct socket *sock_create(int domain, int type, int proto) {
    /* AF_UNIX: an unconnected end, ready for bind/connect or socketpair
     * (domain < 0 keeps working as the internal "just a unix socket"). */
    bool unix_dom = (domain < 0 || domain == AF_UNIX);
    if (!unix_dom && domain != AF_INET && domain != AF_NETLINK) {
        return NULL;
    }
    if (domain == AF_NETLINK) {
        /* NETLINK_ROUTE only; the kind is SOCK_RAW in the kernel's terms */
        if (type != SOCK_RAW || proto != NETLINK_ROUTE) {
            return NULL;
        }
        type = SOCK_NETLINK;
    } else if (unix_dom) {
        type = SOCK_UNIX; /* stream semantics; DGRAM is accepted and ignored */
    } else if (type != SOCK_STREAM && type != SOCK_DGRAM) {
        return NULL;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    struct socket *s = alloc_sock(type);
    spin_unlock_irqrestore(&net_lock, daif);
    return s;
}

void sock_close(struct socket *s) {
    if (!s) {
        return;
    }

    uint64_t daif = spin_lock_irqsave(&net_lock);
    if (!s->used) {
        spin_unlock_irqrestore(&net_lock, daif);
        return;
    }
    if (s->type == SOCK_STREAM &&
        (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT)) {
        /* The FIN is queued as the last byte of the stream, and goes with
         * what is still to go as the peer's window lets it, and again
         * until the peer says it came.  The slot stays for the rest of the
         * handshake: the peer's ACK and FIN must still find this
         * connection, or they would be answered with an RST that can
         * discard the data the peer has not read yet. */
        s->fin_queued = true;
        s->tx_end += 1U;
        s->closing = true;
        s->close_tick = timer_ticks();
        s->state = TCP_FIN_WAIT;
        s->rx_rpos = s->rx_wpos; /* unread data goes with the descriptor */
        spin_unlock_irqrestore(&net_lock, daif);
        /* Nobody will read what might come, and the window says so; and a
         * thread of another kind, asleep in recv on this socket, hears
         * that the program is done with it */
        proc_wakeup(s);
        tcp_flush(s);
        return;
    }
    /* A listener takes its unanswered connections with it: they have no
     * descriptor of their own, so their slots go free here and the clients
     * that made them learn that nobody will ever accept */
    struct socket *stale[ACCEPT_Q_CAP];
    struct socket *orphans[ACCEPT_Q_CAP];
    uint32_t nstale = 0, norphans = 0;
    if (s->type == SOCK_UNIX && s->state == TCP_LISTEN) {
        while (s->accept_head != s->accept_tail && nstale < ACCEPT_Q_CAP) {
            struct socket *child = s->accept_q[s->accept_head % ACCEPT_Q_CAP];
            struct socket *client = child->unix_peer;
            s->accept_head++;
            child->unix_peer = NULL;
            child->used = false;
            stale[nstale++] = child;
            if (client) {
                client->peer_dead = true;
                client->unix_peer = NULL;
                orphans[norphans++] = client;
            }
        }
    }
    struct socket *peer = (s->type == SOCK_UNIX) ? s->unix_peer : NULL;
    if (peer) {
        peer->peer_dead = true;
        s->unix_peer = NULL;
    }
    uint8_t *rx_buf = s->rx_buf;
    uint8_t *tx_buf = s->tx_buf;
    s->rx_buf = NULL;
    s->tx_buf = NULL;
    s->rto_at = 0U;
    s->used = false;
    s->state = TCP_CLOSED;
    spin_unlock_irqrestore(&net_lock, daif);
    if (peer) {
        proc_wakeup(peer);
    }
    /* Also wake sleepers parked on the closing socket itself: a unix
     * writer blocks on the peer's channel (recv frees the space there)
     * and accept blocks on the listener, so both would hang if their
     * counterpart just closed */
    proc_wakeup(s);
    poll_wake();
    for (uint32_t i = 0; i < nstale; i++) {
        proc_wakeup(stale[i]); /* a client parked in send on an unanswered end */
    }
    for (uint32_t i = 0; i < norphans; i++) {
        proc_wakeup(orphans[i]);
    }

    if (rx_buf) {
        kfree(rx_buf);
    }
    if (tx_buf) {
        kfree(tx_buf);
    }
    for (uint32_t i = 0; i < nstale; i++) {
        if (stale[i]->rx_buf) {
            kfree(stale[i]->rx_buf);
            stale[i]->rx_buf = NULL;
        }
    }
}

/* AF_UNIX SOCK_STREAM socketpair: both ends share a bidirectional pipe
 * implemented with each end's rx buffer (send pushes into the peer). */
int sock_pair_create(struct socket **a_out, struct socket **b_out) {
    uint64_t daif = spin_lock_irqsave(&net_lock);
    struct socket *a = alloc_sock(SOCK_UNIX);
    struct socket *b = alloc_sock(SOCK_UNIX);
    if (!a || !b) {
        if (a) {
            a->used = false;
            kfree(a->rx_buf);
        }
        if (b) {
            b->used = false;
            kfree(b->rx_buf);
        }
        spin_unlock_irqrestore(&net_lock, daif);
        return -ENOMEM;
    }
    a->unix_peer = b;
    b->unix_peer = a;
    a->type = SOCK_UNIX;
    b->type = SOCK_UNIX;
    a->state = TCP_ESTABLISHED;
    b->state = TCP_ESTABLISHED;
    spin_unlock_irqrestore(&net_lock, daif);
    *a_out = a;
    *b_out = b;
    return 0;
}

void sock_notify_poll(void) {
    poll_wake();
}

/* Readiness for poll/epoll/select, read under net_lock: the receive path
 * and the threads change a socket under it, and this reads several of its
 * fields for one answer.  It is reached from poll with no lock held and
 * from epoll with that one held, which nothing on the receive path takes. */
static uint32_t sock_poll_events_locked(struct socket *s) {
    if (!s || !s->used) {
        return POLLHUP | POLLERR;
    }
    uint32_t ev = 0;
    if (s->type == SOCK_UNIX) {
        if (s->state == TCP_LISTEN) {
            /* listening on a name: readable while connections wait */
            if (s->accept_tail != s->accept_head) {
                ev |= POLLIN | POLLRDNORM;
            }
            return ev;
        }
        if (s->rx_rpos != s->rx_wpos) {
            ev |= POLLIN | POLLRDNORM;
        }
        /* peer_dead is set on the end that outlives its peer (sock_close) */
        if (s->peer_dead || !s->unix_peer || !s->unix_peer->used) {
            /* peer closed: readable EOF; writes fail */
            ev |= POLLIN | POLLRDNORM | POLLRDHUP | POLLERR;
            if (s->rx_rpos == s->rx_wpos) {
                ev |= POLLHUP;
            }
        } else if (s->unix_peer->rx_wpos - s->unix_peer->rx_rpos < s->unix_peer->rx_cap) {
            ev |= POLLOUT | POLLWRNORM;
        }
        return ev;
    }
    if (s->type == SOCK_NETLINK) {
        if (s->rx_rpos != s->rx_wpos) {
            ev |= POLLIN | POLLRDNORM;
        }
        return ev | POLLOUT | POLLWRNORM;
    }
    if (s->type == SOCK_DGRAM) {
        /* Not a stream: no hangup, always writable, POLLERR once an ICMP
         * error (port unreachable) came back for the last datagram */
        if (s->rx_rpos != s->rx_wpos) {
            ev |= POLLIN | POLLRDNORM;
        }
        if (s->reset) {
            ev |= POLLERR;
        }
        return ev | POLLOUT | POLLWRNORM;
    }
    if (s->state == TCP_LISTEN) {
        if (s->accept_tail != s->accept_head) {
            ev |= POLLIN | POLLRDNORM;
        }
        return ev;
    }
    if (s->rx_rpos != s->rx_wpos) {
        ev |= POLLIN | POLLRDNORM;
    }
    if (s->peer_closed || s->state == TCP_CLOSED) {
        ev |= POLLIN | POLLRDHUP;
        if (s->state == TCP_CLOSED) {
            ev |= POLLHUP | POLLERR;
        }
        return ev;
    }
    /* Writable while the ring has room for more than the FIN close will
     * want to put at its end */
    if ((s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT ||
         s->state == TCP_SYN_RCVD) &&
        s->tx_cap - 1U - (s->tx_end - s->snd_una) > 0U) {
        ev |= POLLOUT | POLLWRNORM;
    }
    if (s->reset) {
        ev |= POLLERR;
    }
    return ev;
}

uint32_t sock_poll_events(struct socket *s) {
    uint64_t daif = spin_lock_irqsave(&net_lock);
    uint32_t ev = sock_poll_events_locked(s);
    spin_unlock_irqrestore(&net_lock, daif);
    return ev;
}

/* A port for a socket that has none, of the range set aside for them:
 * net_lock held. */
static void port_of_its_own(struct socket *s) {
    if (s->local_port == 0) {
        s->local_port = ephemeral_port++;
        if (ephemeral_port < 49152) ephemeral_port = 49152;
    }
}

int sock_bind(struct socket *s, uint32_t ip, uint16_t port) {
    if (!s) {
        return -EINVAL;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    if (!s->used) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -EINVAL;
    }
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (&sockets[i] != s && sockets[i].used &&
            sockets[i].type == s->type &&
            sockets[i].state == TCP_LISTEN &&
            sockets[i].local_port == port) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EEXIST;
        }
    }
    /* The address 0 is any address, and it stays that: getsockname says so */
    s->local_ip = ip;
    if (port == 0) {
        port_of_its_own(s); /* asked for none in particular: one of its own */
    } else {
        s->local_port = port;
    }
    spin_unlock_irqrestore(&net_lock, daif);
    return 0;
}

int sock_listen(struct socket *s, int backlog) {
    (void)backlog;
    if (!s) {
        return -EINVAL;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    if (!s->used) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -EINVAL;
    }
    if (s->type == SOCK_UNIX) {
        /* a named unix socket listens on the name bind gave it */
        if (!s->unix_named) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EINVAL;
        }
    } else if (s->type != SOCK_STREAM || s->local_port == 0) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -EINVAL;
    }
    s->state = TCP_LISTEN;
    spin_unlock_irqrestore(&net_lock, daif);
    return 0;
}

/* AF_UNIX stream sockets under a name (see net.h).  The name lives in the
 * socket slot, so it is released by any close (the slot reads as unused). */

static bool unix_name_taken(const char *path, const struct socket *except) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        const struct socket *t = &sockets[i];
        if (t->used && t->unix_named && t != except &&
            strcmp(t->unix_path, path) == 0) {
            return true;
        }
    }
    return false;
}

int sock_bind_unix(struct socket *s, const char *path) {
    if (!s || !path || path[0] == '\0') {
        return -EINVAL;
    }
    size_t len = strlen(path);
    if (len >= UNIX_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    if (!s->used || s->type != SOCK_UNIX) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -EINVAL;
    }
    if (s->unix_named) {
        /* this socket already holds a name (bind is not rebind) */
        spin_unlock_irqrestore(&net_lock, daif);
        return -EINVAL;
    }
    if (unix_name_taken(path, s)) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -EADDRINUSE;
    }
    strcpy(s->unix_path, path);
    s->unix_named = true;
    spin_unlock_irqrestore(&net_lock, daif);
    return 0;
}

int sock_connect_unix(struct socket *s, const char *path) {
    if (!s || !path || path[0] == '\0') {
        return -EINVAL;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    if (!s->used || s->type != SOCK_UNIX) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -EINVAL;
    }
    if (s->unix_peer) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -EISCONN;
    }
    struct socket *listener = NULL;
    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct socket *t = &sockets[i];
        if (t->used && t->type == SOCK_UNIX && t->unix_named &&
            t->state == TCP_LISTEN && strcmp(t->unix_path, path) == 0) {
            listener = t;
            break;
        }
    }
    uint32_t qcount = listener ? listener->accept_tail - listener->accept_head : 0;
    if (!listener || qcount >= ACCEPT_Q_CAP) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -ECONNREFUSED;
    }
    /* The server's end, linked exactly as sock_pair_create links two ends */
    struct socket *srv = alloc_sock(SOCK_UNIX);
    if (!srv) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -ENOMEM;
    }
    s->unix_peer = srv;
    srv->unix_peer = s;
    s->state = TCP_ESTABLISHED;
    srv->state = TCP_ESTABLISHED;
    listener->accept_q[listener->accept_tail % ACCEPT_Q_CAP] = srv;
    listener->accept_tail++;
    spin_unlock_irqrestore(&net_lock, daif);
    proc_wakeup(listener);
    poll_wake();
    return 0;
}

struct socket *sock_accept(struct socket *s, uint32_t *peer_ip, uint16_t *peer_port,
                           int *err_out, bool nonblock) {
    if (!s) {
        if (err_out) *err_out = -EINVAL;
        return NULL;
    }
    for (;;) {
        virtio_net_poll();
        uint64_t daif = spin_lock_irqsave(&net_lock);
        if (!s->used || s->state != TCP_LISTEN) {
            spin_unlock_irqrestore(&net_lock, daif);
            if (err_out) *err_out = -EINVAL;
            return NULL;
        }
        if (s->accept_head != s->accept_tail) {
            struct socket *child = s->accept_q[s->accept_head % ACCEPT_Q_CAP];
            s->accept_head++;
            if (peer_ip) *peer_ip = child->remote_ip;
            if (peer_port) *peer_port = child->remote_port;
            spin_unlock_irqrestore(&net_lock, daif);
            return child;
        }
        struct proc *p = proc_current();
        if (nonblock) {
            spin_unlock_irqrestore(&net_lock, daif);
            if (err_out) *err_out = -EAGAIN;
            return NULL;
        }
        if (p && sig_actionable_mask(p) != 0) {
            spin_unlock_irqrestore(&net_lock, daif);
            if (err_out) *err_out = -EINTR;
            return NULL;
        }
        proc_sleep_unlock(s, &net_lock);
        spin_unlock_irqrestore(&net_lock, daif);
    }
}

int sock_get_type(struct socket *s) {
    return s ? s->type : 0;
}

uint16_t sock_get_local_port(struct socket *s) {
    return s ? s->local_port : 0;
}

/* --- AF_NETLINK ----------------------------------------------------------
 * Just enough of RTM_GETADDR for glibc's __check_pf(): before getaddrinfo()
 * lists a wildcard or a hostname it dumps the interface addresses, and with
 * no answer it assumes IPv6 is present too, so IPv4-only programs pick
 * AF_INET6 (Python's http.server binds "::" and then fails).  Malix answers
 * with its one interface and address.  A reply is queued on the socket like
 * any received datagram; the port id is the owner's thread id. */

#define NLMSG_ERROR     0x2
#define NLMSG_DONE      0x3
#define RTM_NEWADDR     0x14
#define RTM_GETADDR     0x16
#define NLM_F_REQUEST   0x01
#define NLM_F_MULTI     0x02
#define IFA_ADDRESS     1
#define IFA_LOCAL       2
#define IFA_F_PERMANENT 0x80

struct nlmsghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
};

struct ifaddrmsg {
    uint8_t  ifa_family;
    uint8_t  ifa_prefixlen;
    uint8_t  ifa_flags;
    uint8_t  ifa_scope;
    uint32_t ifa_index;
};

struct rtattr {
    uint16_t rta_len;
    uint16_t rta_type;
};

#define NLMSG_ALIGN(len) ALIGN_UP(len, 4UL)

static size_t netlink_addr_dump(uint8_t *out, const struct nlmsghdr *req, uint32_t to_pid) {
    uint8_t addr[4] = {
        (uint8_t)(my_ip >> 24), (uint8_t)(my_ip >> 16),
        (uint8_t)(my_ip >> 8), (uint8_t)my_ip,
    };
    uint8_t prefix = 0;
    for (uint32_t m = net_netmask; m & 0x80000000U; m <<= 1) {
        prefix++;
    }

    memset(out, 0, sizeof(struct nlmsghdr) + sizeof(struct ifaddrmsg));
    struct nlmsghdr *h = (struct nlmsghdr *)out;
    struct ifaddrmsg *ifam = (struct ifaddrmsg *)(out + sizeof(*h));
    size_t n = sizeof(*h) + sizeof(*ifam);
    for (uint16_t t = IFA_ADDRESS; t <= IFA_LOCAL; t++) {
        struct rtattr *ra = (struct rtattr *)(out + n);
        ra->rta_len = (uint16_t)(sizeof(*ra) + sizeof(addr));
        ra->rta_type = t;
        memcpy(out + n + sizeof(*ra), addr, sizeof(addr));
        n = NLMSG_ALIGN(n + ra->rta_len);
    }
    h->nlmsg_len = (uint32_t)n;
    h->nlmsg_type = RTM_NEWADDR;
    h->nlmsg_flags = NLM_F_MULTI;
    h->nlmsg_seq = req->nlmsg_seq;
    /* Addressed to the requester's port id, as Linux does: clients drop
     * replies whose pid does not match what getsockname() gave them */
    h->nlmsg_pid = to_pid;
    ifam->ifa_family = AF_INET;
    ifam->ifa_prefixlen = prefix;
    ifam->ifa_flags = IFA_F_PERMANENT;
    ifam->ifa_scope = 0; /* RT_SCOPE_UNIVERSE */
    ifam->ifa_index = 2; /* lo is 1, the NIC is 2 */

    struct nlmsghdr *done = (struct nlmsghdr *)(out + n);
    memset(done, 0, sizeof(*done));
    done->nlmsg_len = (uint32_t)sizeof(*done);
    done->nlmsg_type = NLMSG_DONE;
    done->nlmsg_flags = NLM_F_MULTI;
    done->nlmsg_seq = req->nlmsg_seq;
    done->nlmsg_pid = h->nlmsg_pid;
    return n + sizeof(*done);
}

static ssize_t netlink_send(struct socket *s, const void *buf, size_t len) {
    struct nlmsghdr req;
    if (len < sizeof(req)) {
        return -EINVAL;
    }
    memcpy(&req, buf, sizeof(req));
    if (req.nlmsg_len < sizeof(req) || req.nlmsg_len > len) {
        return -EINVAL;
    }

    uint8_t reply[128];
    size_t n;
    if ((req.nlmsg_flags & NLM_F_REQUEST) && req.nlmsg_type == RTM_GETADDR) {
        n = netlink_addr_dump(reply, &req, s->nl_pid);
    } else {
        /* NLMSG_ERROR: the (negative) errno, then the offending header */
        int32_t err = -EOPNOTSUPP;
        struct nlmsghdr *e = (struct nlmsghdr *)reply;
        memset(reply, 0, sizeof(*e) + sizeof(err) + sizeof(req));
        e->nlmsg_len = (uint32_t)(sizeof(*e) + sizeof(err) + sizeof(req));
        e->nlmsg_type = NLMSG_ERROR;
        e->nlmsg_seq = req.nlmsg_seq;
        e->nlmsg_pid = s->nl_pid;
        memcpy(reply + sizeof(*e), &err, sizeof(err));
        memcpy(reply + sizeof(*e) + sizeof(err), &req, sizeof(req));
        n = e->nlmsg_len;
    }

    uint64_t daif = spin_lock_irqsave(&net_lock);
    size_t space = s->rx_cap - (s->rx_wpos - s->rx_rpos);
    size_t put = n < space ? n : space;
    for (size_t i = 0; i < put; i++) {
        s->rx_buf[(s->rx_wpos + (uint32_t)i) & s->rx_mask] = reply[i];
    }
    s->rx_wpos += (uint32_t)put;
    spin_unlock_irqrestore(&net_lock, daif);
    proc_wakeup(s);
    sock_notify_poll();
    return (ssize_t)len;
}

int sock_netlink_bind(struct socket *s, uint32_t pid, uint32_t fallback_pid) {
    if (!s || s->type != SOCK_NETLINK) {
        return -ENOTSOCK;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    s->nl_pid = pid ? pid : fallback_pid;
    spin_unlock_irqrestore(&net_lock, daif);
    return 0;
}

uint32_t sock_netlink_pid(const struct socket *s) {
    return s ? s->nl_pid : 0;
}

/* shutdown(how): 0/1/2 -> drop the peer side; further reads see EOF */
int sock_shutdown(struct socket *s, int how) {
    if (!s || !s->used) {
        return -EINVAL;
    }
    (void)how;
    uint64_t daif = spin_lock_irqsave(&net_lock);
    s->peer_closed = true;
    spin_unlock_irqrestore(&net_lock, daif);
    proc_wakeup(s);
    poll_wake();
    return 0;
}

/* Gives a socket still in use a port of its own if it has none, and names
 * the peer: net_lock held */
static void connect_records_peer(struct socket *s, uint32_t dst_ip, uint16_t dst_port) {
    port_of_its_own(s);
    s->local_ip    = my_ip;
    s->remote_ip   = dst_ip;
    s->remote_port = dst_port;
}

int sock_connect(struct socket *s, uint32_t dst_ip, uint16_t dst_port) {
    if (!s || !s->used || dst_port == 0 || s->type == SOCK_NETLINK) {
        return -EINVAL;
    }
    if (dst_ip == 0) {
        dst_ip = IPV4_ADDR(127, 0, 0, 1); /* INADDR_ANY means "this host" */
    }

    if (s->type == SOCK_DGRAM) {
        uint64_t daif = spin_lock_irqsave(&net_lock);
        int rc = -EINVAL;
        if (s->used) {
            connect_records_peer(s, dst_ip, dst_port);
            s->state = TCP_ESTABLISHED;
            rc = 0;
        }
        spin_unlock_irqrestore(&net_lock, daif);
        return rc;
    }

    /* The SYN goes under net_lock, the address had before: two processes
     * connecting at once took the same port of the range set aside, and a
     * loopback peer answers inside tcp_send_seg, and must find the socket
     * waiting. */
    if (!arp_ready(dst_ip)) {
        return -EIO;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    if (!s->used) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -EINVAL;
    }
    if (!s->tx_buf && tcp_tx_alloc(s) < 0) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -ENOMEM;
    }
    connect_records_peer(s, dst_ip, dst_port);

    /* The SYN consumes a sequence number: it is out there from before it
     * goes, since a loopback peer answers synchronously inside tcp_send_seg()
     * and would otherwise see a SYN sent with snd_nxt still at ISN */
    uint32_t iss = tcp_isn;
    tcp_isn += 64000U;
    tcp_new_sender(s, iss);
    s->state = TCP_SYN_SENT;
    s->peer_closed = false;
    s->reset = false;

    int rc = tcp_send_seg(dst_ip, s->local_port, dst_port, iss, 0, TCP_SYN,
                          (uint16_t)tcp_rx_room(s), NULL, 0);
    if (rc < 0) {
        s->state = TCP_CLOSED;
        s->rto_at = 0U;
    }
    spin_unlock_irqrestore(&net_lock, daif);
    if (rc < 0) {
        return rc;
    }

    /* Waiting for the answer, on the socket: whoever brings the SYN|ACK in
     * wakes the caller.  The lock is held over the look and taken again
     * over the sleep, so the answer cannot land between the two.  The SYN
     * goes again on its own while this waits. */
    uint64_t deadline = timer_ticks() + 300; /* 3 s */
    for (;;) {
        virtio_net_poll();
        daif = spin_lock_irqsave(&net_lock);
        uint64_t now = timer_ticks();
        if (!s->used || s->state != TCP_SYN_SENT || now >= deadline) {
            break;
        }
        struct proc *p = proc_current();
        if (p && sig_actionable_mask(p) != 0) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EINTR;
        }
        proc_sleep_timeout(s, &net_lock, deadline - now);
        spin_unlock_irqrestore(&net_lock, daif);
    }
    bool established = (s->used &&
                        (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT));
    if (!established) {
        s->state = TCP_CLOSED;
        s->rto_at = 0U; /* the SYN is not sent again for a caller that left */
    }
    spin_unlock_irqrestore(&net_lock, daif);
    return established ? 0 : -EIO;
}

ssize_t sock_send_nb(struct socket *s, const void *buf, size_t len) {
    return sock_send_internal(s, buf, len, true);
}

ssize_t sock_send(struct socket *s, const void *buf, size_t len) {
    return sock_send_internal(s, buf, len, false);
}

/* One datagram, to `dst_ip:dst_port`, or with no address given to the peer
 * the socket was connected to.  A send is one datagram: one longer than
 * the wire carries is not cut and said to have gone, it is too long, and
 * nothing goes. */
static ssize_t sock_sendto_internal(struct socket *s, const void *buf, size_t len,
                                    uint32_t dst_ip, uint16_t dport) {
    uint64_t daif = spin_lock_irqsave(&net_lock);
    bool refused = s->reset;
    s->reset = false;
    if (dst_ip == 0) {
        dst_ip = s->remote_ip;
        dport = s->remote_port;
    }
    port_of_its_own(s);
    uint16_t sport = s->local_port;
    spin_unlock_irqrestore(&net_lock, daif);
    if (refused) {
        return -ECONNREFUSED; /* an ICMP port unreachable came back */
    }
    if (dst_ip == 0 || dport == 0) {
        return -EDESTADDRREQ; /* connected to nobody, and told nowhere */
    }
    if (len > UDP_MAX_PAYLOAD) {
        return -EMSGSIZE;
    }
    uint8_t pkt[sizeof(struct udp_hdr) + UDP_MAX_PAYLOAD];
    struct udp_hdr *uh = (struct udp_hdr *)pkt;
    uh->src_port = htons(sport);
    uh->dst_port = htons(dport);
    uh->len      = htons((uint16_t)(sizeof(struct udp_hdr) + len));
    uh->checksum = 0;
    memcpy(pkt + sizeof(struct udp_hdr), buf, len);
    int rc = send_from_thread(dst_ip, IP_PROTO_UDP, pkt, sizeof(struct udp_hdr) + len);
    return rc < 0 ? rc : (ssize_t)len;
}

static ssize_t sock_send_internal(struct socket *s, const void *buf, size_t len,
                                  bool nonblock) {
    if (!s || !s->used) {
        return -EBADF;
    }
    if (s->type == SOCK_UNIX) {
        /* Blocking sends wait for space in the peer's ring: sleep on the
         * peer (the socket whose recv frees the space wakes it), give up
         * with -EINTR on an actionable signal or -EPIPE if the peer died */
        if (len == 0) {
            return 0;
        }
        for (;;) {
            uint64_t daif = spin_lock_irqsave(&net_lock);
            if (!s->used) {
                spin_unlock_irqrestore(&net_lock, daif);
                return -EBADF;
            }
            struct socket *peer = s->unix_peer;
            if (!peer || s->peer_dead || !peer->used) {
                spin_unlock_irqrestore(&net_lock, daif);
                return -EPIPE;
            }
            size_t space = peer->rx_cap - (peer->rx_wpos - peer->rx_rpos);
            if (space == 0 && !nonblock) {
                struct proc *prc = proc_current();
                if (prc && sig_actionable_mask(prc) != 0) {
                    spin_unlock_irqrestore(&net_lock, daif);
                    return -EINTR;
                }
                proc_sleep_unlock(peer, &net_lock);
                spin_unlock_irqrestore(&net_lock, daif);
                continue;
            }
            if (space == 0) {
                spin_unlock_irqrestore(&net_lock, daif);
                return -EAGAIN; /* non-blocking and the peer's ring is full */
            }
            size_t n = len < space ? len : space;
            for (size_t i = 0; i < n; i++) {
                peer->rx_buf[peer->rx_wpos & peer->rx_mask] = ((const uint8_t *)buf)[i];
                peer->rx_wpos++;
            }
            spin_unlock_irqrestore(&net_lock, daif);
            if (n > 0) {
                proc_wakeup(peer);
                poll_wake();
            }
            return (ssize_t)n;
        }
    }
    if (s->type == SOCK_NETLINK) {
        return netlink_send(s, buf, len);
    }
    if (s->type == SOCK_DGRAM) {
        return sock_sendto_internal(s, buf, len, 0, 0);
    }
    return tcp_send_stream(s, buf, len, nonblock);
}

ssize_t sock_recv_nb(struct socket *s, void *buf, size_t len) {
    return sock_recv_internal(s, buf, len, true);
}

ssize_t sock_recv(struct socket *s, void *buf, size_t len) {
    return sock_recv_internal(s, buf, len, false);
}

ssize_t sock_sendto(struct socket *s, const void *buf, size_t len,
                    uint32_t ip, uint16_t port, bool nonblock) {
    if (!s || !s->used) {
        return -EBADF;
    }
    if (s->type != SOCK_DGRAM) {
        return sock_send_internal(s, buf, len, nonblock); /* a stream sends where it is connected */
    }
    return sock_sendto_internal(s, buf, len, ip, port);
}

ssize_t sock_recvfrom(struct socket *s, void *buf, size_t len,
                      uint32_t *ip, uint16_t *port, bool nonblock) {
    if (s->type == SOCK_DGRAM) {
        return sock_recv_datagram(s, buf, len, ip, port, nonblock);
    }
    return sock_recv_internal(s, buf, len, nonblock);
}

int sock_get_peer(struct socket *s, uint32_t *ip, uint16_t *port) {
    if (!s || !s->used) {
        return -EBADF;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    bool connected = false;
    if (s->used) {
        if (s->type == SOCK_DGRAM) {
            connected = s->state == TCP_ESTABLISHED;
        } else if (s->type == SOCK_STREAM) {
            connected = s->state != TCP_CLOSED && s->state != TCP_LISTEN;
        }
        if (connected) {
            if (ip) {
                *ip = s->remote_ip;
            }
            if (port) {
                *port = s->remote_port;
            }
        }
    }
    spin_unlock_irqrestore(&net_lock, daif);
    return connected ? 0 : -ENOTCONN;
}

void sock_get_local(struct socket *s, uint32_t *ip, uint16_t *port) {
    uint64_t daif = spin_lock_irqsave(&net_lock);
    if (ip) {
        *ip = s->local_ip;
    }
    if (port) {
        *port = s->local_port;
    }
    spin_unlock_irqrestore(&net_lock, daif);
}

/* One datagram out of the ring: what fits of it in `len` bytes, and who
 * sent it.  The rest of one that did not fit goes, as it does on the BSD
 * sockets, and a datagram is never left half taken. */
static ssize_t sock_recv_datagram(struct socket *s, void *buf, size_t len,
                                  uint32_t *from_ip, uint16_t *from_port, bool nonblock) {
    for (;;) {
        virtio_net_poll();
        uint64_t daif = spin_lock_irqsave(&net_lock);
        if (!s->used) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EBADF;
        }
        if (s->rx_rpos != s->rx_wpos) {
            uint8_t head[DG_HEAD];
            sock_ring_get(s, s->rx_rpos, head, DG_HEAD);
            size_t dlen = ((size_t)head[0] << 8) | head[1];
            if (from_ip) {
                *from_ip = ((uint32_t)head[2] << 24) | ((uint32_t)head[3] << 16) |
                           ((uint32_t)head[4] << 8) | head[5];
            }
            if (from_port) {
                *from_port = (uint16_t)(((uint16_t)head[6] << 8) | head[7]);
            }
            size_t n = dlen < len ? dlen : len;
            sock_ring_get(s, s->rx_rpos + DG_HEAD, buf, n);
            s->rx_rpos += (uint32_t)(DG_HEAD + dlen);
            spin_unlock_irqrestore(&net_lock, daif);
            proc_wakeup(s);
            poll_wake();
            return (ssize_t)n;
        }
        if (s->reset) {
            s->reset = false;
            spin_unlock_irqrestore(&net_lock, daif);
            return -ECONNREFUSED; /* an ICMP port unreachable came back */
        }
        struct proc *p = proc_current();
        if (nonblock) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EAGAIN;
        }
        if (p && sig_actionable_mask(p) != 0) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EINTR;
        }
        proc_sleep_unlock(s, &net_lock);
        spin_unlock_irqrestore(&net_lock, daif);
    }
}

static ssize_t sock_recv_internal(struct socket *s, void *buf, size_t len,
                                  bool nonblock) {
    if (!s) {
        return -EBADF;
    }
    if (len == 0) {
        return 0;
    }
    if (s->type == SOCK_DGRAM) {
        return sock_recv_datagram(s, buf, len, NULL, NULL, nonblock);
    }

    for (;;) {
        if (s->type != SOCK_UNIX) {
            virtio_net_poll();
        }
        uint64_t daif = spin_lock_irqsave(&net_lock);
        if (s->type != SOCK_UNIX) {
            /* Under the lock, as the receive path reaps: two CPUs retiring
             * one socket at once would free its buffer twice */
            net_reap_closed();
        }
        if (!s->used) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EBADF;
        }
        if (s->rx_rpos != s->rx_wpos) {
            uint8_t *out = (uint8_t *)buf;
            size_t n = 0;
            while (n < len && s->rx_rpos < s->rx_wpos) {
                out[n++] = s->rx_buf[s->rx_rpos & s->rx_mask];
                s->rx_rpos++;
            }
            /* A sender goes by the room it was last told.  Once a segment's
             * worth more than that has been made, it is told: a sender
             * with less than a segment of window waits for exactly this,
             * and would wait for ever, since nothing else of this socket's
             * is going out to carry the number. */
            bool tell = (s->type == SOCK_STREAM && !s->closing &&
                         tcp_rx_room(s) >= s->wnd_told + TCP_MSS);
            spin_unlock_irqrestore(&net_lock, daif);
            /* Space freed on our ring: wake a unix writer blocked on us */
            proc_wakeup(s);
            poll_wake();
            if (tell) {
                tcp_tell_room(s);
            }
            return (ssize_t)n;
        }
        if (s->timed_out) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -ETIMEDOUT; /* the peer stopped saying that what was sent came */
        }
        bool eof = (s->type == SOCK_UNIX)
                       ? (s->peer_dead || !s->unix_peer || !s->unix_peer->used)
                       : (s->type != SOCK_NETLINK &&
                          (s->peer_closed || s->state == TCP_CLOSED));
        if (eof) {
            spin_unlock_irqrestore(&net_lock, daif);
            return 0; /* EOF */
        }
        struct proc *p = proc_current();
        if (nonblock) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EAGAIN;
        }
        if (p && sig_actionable_mask(p) != 0) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EINTR;
        }
        proc_sleep_unlock(s, &net_lock);
        spin_unlock_irqrestore(&net_lock, daif);
    }
}
