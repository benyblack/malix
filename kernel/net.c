#include "net.h"
#include "arch.h"
#include "board.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "pci.h"
#include "poll.h"
#include "proc.h"
#include "spinlock.h"
#include "timer.h"
#include "virtio_net.h"

static struct spinlock net_lock = SPINLOCK_INIT;

/* Default QEMU user-mode SLIRP IPv4 config (fallback when DHCP is unavailable) */
#define NET_LOCAL_IP    IPV4_ADDR(10, 0, 2, 15)
#define NET_NETMASK_IP  IPV4_ADDR(255, 255, 255, 0)
#define NET_GATEWAY_IPV IPV4_ADDR(10, 0, 2, 2)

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
#define SOCK_RX_CAP    8192U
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
    TCP_FIN_WAIT,
};

struct socket {
    bool           used;
    int            type; /* SOCK_STREAM, SOCK_DGRAM or SOCK_UNIX */
    enum tcp_state state;
    uint32_t       local_ip;
    uint16_t       local_port;
    uint32_t       remote_ip;
    uint16_t       remote_port;

    /* AF_UNIX socketpair: bidirectional byte channel to the peer */
    struct socket *unix_peer;
    bool           peer_dead; /* peer closed its end */

    uint32_t       snd_nxt;
    uint32_t       rcv_nxt;
    bool           peer_closed;
    bool           reset;

    uint8_t       *rx_buf;
    uint32_t       rx_rpos;
    uint32_t       rx_wpos;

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
static uint8_t  dhcp_rx_buf[384];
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

/* Ping wait state */
static bool     ping_waiting;
static uint16_t ping_expect_id;
static uint16_t ping_expect_seq;
static bool     ping_got_reply;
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

static bool arp_lookup(uint32_t ip, uint8_t mac_out[6]) {
    for (int i = 0; i < ARP_CACHE_CAP; i++) {
        if (arp_cache[i].valid && arp_cache[i].ip == ip) {
            memcpy(mac_out, arp_cache[i].mac, 6);
            return true;
        }
    }
    return false;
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
    if (arp_lookup(hop_ip, mac_out)) {
        return true;
    }

    for (int attempt = 0; attempt < 4; attempt++) {
        send_arp(1, hop_ip, bcast);
        uint64_t deadline = timer_ticks() + 25; /* 250 ms */
        while (timer_ticks() < deadline) {
            virtio_net_poll();
            if (arp_lookup(hop_ip, mac_out)) {
                return true;
            }
            if (proc_current()) {
                proc_sleep_ticks(2);
            }
        }
    }
    return false;
}

static void handle_tcp(uint32_t src_ip, const uint8_t *pkt, size_t len);

static int send_ipv4(uint32_t dst_ip, uint8_t proto, const void *payload, size_t plen) {
    if (!virtio_net_present() || plen > 1480U) {
        return -EINVAL;
    }
    /* TCP hairpin: segments addressed to ourselves (loopback 127.0.0.1 or
     * our own address) are delivered straight back into the RX path.  The
     * recursion terminates: ACKs elicit no reply.  Callers may hold
     * net_lock; handle_tcp does not re-acquire it. */
    if (proto == IP_PROTO_TCP &&
        (dst_ip == my_ip || dst_ip == IPV4_ADDR(127, 0, 0, 1))) {
        handle_tcp(my_ip, (const uint8_t *)payload, plen);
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

static int tcp_send_seg(uint32_t dst_ip, uint16_t sport, uint16_t dport,
                        uint32_t seq, uint32_t ack, uint8_t flags,
                        const void *data, size_t len) {
    if (len > 1400U) {
        len = 1400U;
    }
    uint8_t seg[sizeof(struct tcp_hdr) + 1400U];
    struct tcp_hdr *th = (struct tcp_hdr *)seg;
    th->src_port = htons(sport);
    th->dst_port = htons(dport);
    th->seq      = htonl(seq);
    th->ack      = htonl(ack);
    th->data_off = (uint8_t)((sizeof(struct tcp_hdr) / 4U) << 4);
    th->flags    = flags;
    th->window   = htons(SOCK_RX_CAP);
    th->checksum = 0;
    th->urgent   = 0;

    if (len > 0 && data) {
        memcpy(seg + sizeof(struct tcp_hdr), data, len);
    }
    size_t total = sizeof(struct tcp_hdr) + len;
    th->checksum = htons(transport_checksum(my_ip, dst_ip, IP_PROTO_TCP, seg, total));
    return send_ipv4(dst_ip, IP_PROTO_TCP, seg, total);
}

#define SOCK_UNIX 3

static ssize_t sock_send_internal(struct socket *s, const void *buf, size_t len,
                                  bool nonblock);
static ssize_t sock_recv_internal(struct socket *s, void *buf, size_t len,
                                  bool nonblock);

#define SOCK_UNIX 3

static struct socket *alloc_sock(int type) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (!sockets[i].used) {
            struct socket *s = &sockets[i];
            memset(s, 0, sizeof(*s));
            s->used = true;
            s->type = type;
            s->rx_buf = (uint8_t *)kmalloc(SOCK_RX_CAP);
            if (!s->rx_buf) {
                s->used = false;
                return NULL;
            }
            return s;
        }
    }
    return NULL;
}

static void sock_rx_push(struct socket *s, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (s->rx_wpos - s->rx_rpos >= SOCK_RX_CAP) {
            break;
        }
        s->rx_buf[s->rx_wpos % SOCK_RX_CAP] = data[i];
        s->rx_wpos++;
    }
    proc_wakeup(s);
    sock_notify_poll();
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
        if (ping_waiting && ntohs(ih->id) == ping_expect_id && ntohs(ih->seq) == ping_expect_seq) {
            ping_got_reply = true;
            proc_wakeup(&ping_chan);
        }
    }
}

static void handle_udp(uint32_t src_ip, const uint8_t *pkt, size_t len) {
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

    for (int i = 0; i < MAX_SOCKETS; i++) {
        struct socket *s = &sockets[i];
        if (s->used && s->type == SOCK_DGRAM && s->local_port == dport) {
            s->remote_ip = src_ip;
            s->remote_port = sport;
            sock_rx_push(s, payload, plen);
            return;
        }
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
    const uint8_t *payload = pkt + hdr_len;
    size_t plen = len - hdr_len;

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

    /* 2. Incoming SYN to listening socket */
    if (!match && listener && (flags & TCP_SYN) && !(flags & TCP_ACK)) {
        uint32_t qcount = listener->accept_tail - listener->accept_head;
        if (qcount >= ACCEPT_Q_CAP) {
            return;
        }
        struct socket *child = alloc_sock(SOCK_STREAM);
        if (!child) {
            return;
        }
        child->local_ip    = my_ip;
        child->local_port  = dport;
        child->remote_ip   = src_ip;
        child->remote_port = sport;
        child->rcv_nxt     = seq + 1U;
        child->snd_nxt     = tcp_isn;
        tcp_isn += 64000U;
        child->state       = TCP_ESTABLISHED;

        /* Send SYN+ACK and advance snd_nxt for our SYN */
        tcp_send_seg(src_ip, dport, sport, child->snd_nxt, child->rcv_nxt,
                     TCP_SYN | TCP_ACK, NULL, 0);
        child->snd_nxt += 1U;

        listener->accept_q[listener->accept_tail % ACCEPT_Q_CAP] = child;
        listener->accept_tail++;
        proc_wakeup(listener);
        poll_wake();
        return;
    }

    if (!match) {
        if (!(flags & TCP_RST)) {
            tcp_send_seg(src_ip, dport, sport, ack, seq + (uint32_t)plen + 1U, TCP_RST | TCP_ACK, NULL, 0);
        }
        return;
    }

    if (flags & TCP_RST) {
        match->reset = true;
        match->peer_closed = true;
        match->state = TCP_CLOSED;
        proc_wakeup(match);
        poll_wake();
        return;
    }

    if (match->state == TCP_SYN_SENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) && ack == match->snd_nxt) {
            match->rcv_nxt = seq + 1U;
            match->state = TCP_ESTABLISHED;
            tcp_send_seg(src_ip, dport, sport, match->snd_nxt, match->rcv_nxt, TCP_ACK, NULL, 0);
            proc_wakeup(match);
            poll_wake();
        }
        return;
    }

    if (match->state == TCP_ESTABLISHED || match->state == TCP_FIN_WAIT) {
        bool need_ack = false;
        if (plen > 0) {
            if (seq == match->rcv_nxt) {
                sock_rx_push(match, payload, plen);
                match->rcv_nxt += (uint32_t)plen;
            }
            need_ack = true;
        }
        if (flags & TCP_FIN) {
            if (seq + (uint32_t)plen == match->rcv_nxt) {
                match->rcv_nxt += 1U;
            }
            match->peer_closed = true;
            if (match->state == TCP_ESTABLISHED) {
                match->state = TCP_CLOSE_WAIT;
            } else {
                match->state = TCP_CLOSED;
            }
            need_ack = true;
            proc_wakeup(match);
            poll_wake();
        }
        if (need_ack) {
            tcp_send_seg(src_ip, dport, sport, match->snd_nxt, match->rcv_nxt, TCP_ACK, NULL, 0);
        }
    }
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
        handle_udp(src_ip, l4, l4_len);
    }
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

int net_ping(uint32_t dst_ip, uint16_t seq, uint32_t *rtt_ms_out) {
    if (!virtio_net_present()) {
        return -EIO;
    }

    uint8_t pkt[sizeof(struct icmp_hdr) + 32];
    struct icmp_hdr *ih = (struct icmp_hdr *)pkt;
    ih->type     = 8; /* Echo Request */
    ih->code     = 0;
    ih->checksum = 0;
    ih->id       = htons(0x4D58U); /* "MX" */
    ih->seq      = htons(seq);
    for (int i = 0; i < 32; i++) {
        pkt[sizeof(struct icmp_hdr) + i] = (uint8_t)(0x41 + (i % 26));
    }
    ih->checksum = htons(checksum16(pkt, sizeof(pkt), 0));

    ping_expect_id  = 0x4D58U;
    ping_expect_seq = seq;
    ping_got_reply  = false;
    ping_waiting    = true;

    uint64_t t0 = timer_uptime_ms();
    int rc = send_ipv4(dst_ip, IP_PROTO_ICMP, pkt, sizeof(pkt));
    if (rc < 0) {
        ping_waiting = false;
        return rc;
    }

    uint64_t deadline = timer_ticks() + 200; /* 2 s timeout */
    while (!ping_got_reply && timer_ticks() < deadline) {
        virtio_net_poll();
        if (ping_got_reply) {
            break;
        }
        struct proc *p = proc_current();
        if (p && sig_actionable_mask(p) != 0) {
            ping_waiting = false;
            return -EINTR;
        }
        proc_sleep_ticks(1);
    }

    ping_waiting = false;
    if (!ping_got_reply) {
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
    (void)proto;
    bool unix_dom = (domain < 0); /* AF_UNIX: socketpair-style objects */
    if (!unix_dom && domain != AF_INET) {
        return NULL;
    }
    if (type != SOCK_STREAM && type != SOCK_DGRAM) {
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
    bool send_fin = false;
    uint32_t rip = 0, snd_nxt = 0, rcv_nxt = 0;
    uint16_t lport = 0, rport = 0;

    uint64_t daif = spin_lock_irqsave(&net_lock);
    if (!s->used) {
        spin_unlock_irqrestore(&net_lock, daif);
        return;
    }
    if (s->type == SOCK_STREAM &&
        (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT)) {
        send_fin = true;
        rip = s->remote_ip;
        lport = s->local_port;
        rport = s->remote_port;
        snd_nxt = s->snd_nxt;
        rcv_nxt = s->rcv_nxt;
        s->snd_nxt += 1U;
    }
    struct socket *peer = (s->type == SOCK_UNIX) ? s->unix_peer : NULL;
    if (peer) {
        peer->peer_dead = true;
        s->unix_peer = NULL;
    }
    uint8_t *rx_buf = s->rx_buf;
    s->rx_buf = NULL;
    s->used = false;
    s->state = TCP_CLOSED;
    spin_unlock_irqrestore(&net_lock, daif);
    if (peer) {
        proc_wakeup(peer);
        poll_wake();
    }

    if (send_fin) {
        tcp_send_seg(rip, lport, rport, snd_nxt, rcv_nxt, TCP_FIN | TCP_ACK, NULL, 0);
    }
    if (rx_buf) {
        kfree(rx_buf);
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

/* Readiness for poll/epoll/select */
uint32_t sock_poll_events(struct socket *s) {
    if (!s || !s->used) {
        return POLLHUP | POLLERR;
    }
    uint32_t ev = 0;
    if (s->type == SOCK_UNIX) {
        if (s->rx_rpos != s->rx_wpos) {
            ev |= POLLIN | POLLRDNORM;
        }
        if (!s->unix_peer || s->unix_peer->peer_dead) {
            /* peer closed: readable EOF; writes fail */
            ev |= POLLIN | POLLRDHUP | POLLERR;
            if (s->rx_rpos == s->rx_wpos) {
                ev |= POLLHUP;
            }
        } else if (s->unix_peer->rx_wpos - s->unix_peer->rx_rpos < SOCK_RX_CAP) {
            ev |= POLLOUT | POLLWRNORM;
        }
        return ev;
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
    if (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT) {
        ev |= POLLOUT | POLLWRNORM;
    }
    if (s->reset) {
        ev |= POLLERR;
    }
    return ev;
}

int sock_bind(struct socket *s, uint32_t ip, uint16_t port) {
    if (!s || port == 0) {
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
    s->local_ip = (ip == 0) ? my_ip : ip;
    s->local_port = port;
    spin_unlock_irqrestore(&net_lock, daif);
    return 0;
}

int sock_listen(struct socket *s, int backlog) {
    (void)backlog;
    if (!s) {
        return -EINVAL;
    }
    uint64_t daif = spin_lock_irqsave(&net_lock);
    if (!s->used || s->type != SOCK_STREAM || s->local_port == 0) {
        spin_unlock_irqrestore(&net_lock, daif);
        return -EINVAL;
    }
    s->state = TCP_LISTEN;
    spin_unlock_irqrestore(&net_lock, daif);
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
        spin_lock(&net_lock);
        if (!s->used || s->state != TCP_LISTEN) {
            spin_unlock(&net_lock);
            if (err_out) *err_out = -EINVAL;
            return NULL;
        }
        if (s->accept_head != s->accept_tail) {
            struct socket *child = s->accept_q[s->accept_head % ACCEPT_Q_CAP];
            s->accept_head++;
            if (peer_ip) *peer_ip = child->remote_ip;
            if (peer_port) *peer_port = child->remote_port;
            spin_unlock(&net_lock);
            return child;
        }
        struct proc *p = proc_current();
        if (nonblock) {
            spin_unlock(&net_lock);
            if (err_out) *err_out = -EAGAIN;
            return NULL;
        }
        if (p && sig_actionable_mask(p) != 0) {
            spin_unlock(&net_lock);
            if (err_out) *err_out = -EINTR;
            return NULL;
        }
        proc_sleep_unlock(s, &net_lock);
        spin_unlock(&net_lock);
    }
}

int sock_get_type(struct socket *s) {
    return s ? s->type : 0;
}

uint16_t sock_get_local_port(struct socket *s) {
    return s ? s->local_port : 0;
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

int sock_connect(struct socket *s, uint32_t dst_ip, uint16_t dst_port) {
    if (!s || !s->used || dst_ip == 0 || dst_port == 0) {
        return -EINVAL;
    }
    if (s->local_port == 0) {
        s->local_port = ephemeral_port++;
        if (ephemeral_port < 49152) ephemeral_port = 49152;
    }
    s->local_ip    = my_ip;
    s->remote_ip   = dst_ip;
    s->remote_port = dst_port;

    if (s->type == SOCK_DGRAM) {
        s->state = TCP_ESTABLISHED;
        return 0;
    }

    s->snd_nxt = tcp_isn;
    tcp_isn += 64000U;
    s->state = TCP_SYN_SENT;
    s->peer_closed = false;
    s->reset = false;

    int rc = tcp_send_seg(dst_ip, s->local_port, dst_port, s->snd_nxt, 0, TCP_SYN, NULL, 0);
    if (rc < 0) {
        s->state = TCP_CLOSED;
        return rc;
    }
    s->snd_nxt += 1U;

    uint64_t deadline = timer_ticks() + 300; /* 3 s */
    while (s->state == TCP_SYN_SENT && timer_ticks() < deadline) {
        virtio_net_poll();
        if (s->state != TCP_SYN_SENT) {
            break;
        }
        struct proc *p = proc_current();
        if (p && sig_actionable_mask(p) != 0) {
            return -EINTR;
        }
        proc_sleep_ticks(1);
    }

    if (s->state != TCP_ESTABLISHED) {
        s->state = TCP_CLOSED;
        return -EIO;
    }
    return 0;
}

ssize_t sock_send_nb(struct socket *s, const void *buf, size_t len) {
    return sock_send_internal(s, buf, len, true);
}

ssize_t sock_send(struct socket *s, const void *buf, size_t len) {
    return sock_send_internal(s, buf, len, false);
}

static ssize_t sock_send_internal(struct socket *s, const void *buf, size_t len,
                                  bool nonblock) {
    (void)nonblock; /* unix sends always fit or fail; TCP fire-and-forget */
    if (!s || !s->used) {
        return -EBADF;
    }
    if (s->type == SOCK_UNIX) {
        if (!s->unix_peer || s->unix_peer->peer_dead) {
            return -EPIPE;
        }
        struct socket *peer = s->unix_peer;
        uint64_t daif = spin_lock_irqsave(&net_lock);
        if (!peer->used) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EPIPE;
        }
        size_t space = SOCK_RX_CAP - (peer->rx_wpos - peer->rx_rpos);
        size_t n = len < space ? len : space;
        for (size_t i = 0; i < n; i++) {
            peer->rx_buf[peer->rx_wpos % SOCK_RX_CAP] = ((const uint8_t *)buf)[i];
            peer->rx_wpos++;
        }
        spin_unlock_irqrestore(&net_lock, daif);
        if (n > 0) {
            proc_wakeup(peer);
            poll_wake();
        }
        return (ssize_t)n;
    }
    if (s->type == SOCK_DGRAM) {
        if (len > 1400U) len = 1400U;
        uint8_t pkt[sizeof(struct udp_hdr) + 1400U];
        struct udp_hdr *uh = (struct udp_hdr *)pkt;
        uh->src_port = htons(s->local_port);
        uh->dst_port = htons(s->remote_port);
        uh->len      = htons((uint16_t)(sizeof(struct udp_hdr) + len));
        uh->checksum = 0;
        memcpy(pkt + sizeof(struct udp_hdr), buf, len);
        int rc = send_ipv4(s->remote_ip, IP_PROTO_UDP, pkt, sizeof(struct udp_hdr) + len);
        return rc < 0 ? rc : (ssize_t)len;
    }
    if (s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT) {
        return -EPIPE;
    }

    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        size_t chunk = len - sent;
        if (chunk > 1400U) chunk = 1400U;
        int rc = tcp_send_seg(s->remote_ip, s->local_port, s->remote_port,
                              s->snd_nxt, s->rcv_nxt, TCP_PSH | TCP_ACK,
                              p + sent, chunk);
        if (rc < 0) {
            return sent > 0 ? (ssize_t)sent : rc;
        }
        s->snd_nxt += (uint32_t)chunk;
        sent += chunk;
    }
    return (ssize_t)sent;
}

ssize_t sock_recv_nb(struct socket *s, void *buf, size_t len) {
    return sock_recv_internal(s, buf, len, true);
}

ssize_t sock_recv(struct socket *s, void *buf, size_t len) {
    return sock_recv_internal(s, buf, len, false);
}

static ssize_t sock_recv_internal(struct socket *s, void *buf, size_t len,
                                  bool nonblock) {
    if (!s) {
        return -EBADF;
    }
    if (len == 0) {
        return 0;
    }

    for (;;) {
        if (s->type != SOCK_UNIX) {
            virtio_net_poll();
        }
        uint64_t daif = spin_lock_irqsave(&net_lock);
        if (!s->used) {
            spin_unlock_irqrestore(&net_lock, daif);
            return -EBADF;
        }
        if (s->rx_rpos != s->rx_wpos) {
            uint8_t *out = (uint8_t *)buf;
            size_t n = 0;
            while (n < len && s->rx_rpos < s->rx_wpos) {
                out[n++] = s->rx_buf[s->rx_rpos % SOCK_RX_CAP];
                s->rx_rpos++;
            }
            spin_unlock_irqrestore(&net_lock, daif);
            poll_wake(); /* space freed on our rx ring */
            return (ssize_t)n;
        }
        bool eof = (s->type == SOCK_UNIX)
                       ? (!s->unix_peer || s->unix_peer->peer_dead)
                       : (s->peer_closed || s->state == TCP_CLOSED);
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
