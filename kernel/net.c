#include "net.h"
#include "arch.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "proc.h"
#include "spinlock.h"
#include "timer.h"
#include "virtio_net.h"

static struct spinlock net_lock = SPINLOCK_INIT;

/* Default QEMU user-mode SLIRP IPv4 config */
#define NET_LOCAL_IP   IPV4_ADDR(10, 0, 2, 15)
#define NET_NETMASK    IPV4_ADDR(255, 255, 255, 0)
#define NET_GATEWAY_IP IPV4_ADDR(10, 0, 2, 2)

#define ETH_TYPE_IPV4  0x0800U
#define ETH_TYPE_ARP   0x0806U

#define IP_PROTO_ICMP  1U
#define IP_PROTO_TCP   6U
#define IP_PROTO_UDP   17U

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
    int            type; /* SOCK_STREAM or SOCK_DGRAM */
    enum tcp_state state;
    uint32_t       local_ip;
    uint16_t       local_port;
    uint32_t       remote_ip;
    uint16_t       remote_port;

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
static struct arp_entry arp_cache[ARP_CACHE_CAP];
static struct socket    sockets[MAX_SOCKETS];
static uint16_t         ip_ident = 1;
static uint16_t         ephemeral_port = 49152;
static uint32_t         tcp_isn = 0x10203040U;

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
    uint32_t hop_ip = ((dst_ip & NET_NETMASK) == (my_ip & NET_NETMASK)) ? dst_ip : NET_GATEWAY_IP;
    if (arp_lookup(hop_ip, mac_out)) {
        return true;
    }

    static const uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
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

static int send_ipv4(uint32_t dst_ip, uint8_t proto, const void *payload, size_t plen) {
    if (!virtio_net_present() || plen > 1480U) {
        return -EINVAL;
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
        return;
    }

    if (match->state == TCP_SYN_SENT) {
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK) && ack == match->snd_nxt) {
            match->rcv_nxt = seq + 1U;
            match->state = TCP_ESTABLISHED;
            tcp_send_seg(src_ip, dport, sport, match->snd_nxt, match->rcv_nxt, TCP_ACK, NULL, 0);
            proc_wakeup(match);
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

    if (dst_ip != my_ip && dst_ip != 0xFFFFFFFFU) {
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

void net_init(void) {
    spin_init(&net_lock);
    memset(arp_cache, 0, sizeof(arp_cache));
    memset(sockets, 0, sizeof(sockets));
    if (!virtio_net_present()) {
        return;
    }
    virtio_net_get_mac(my_mac);
    kprintf("[net]  IPv4 stack initialized (ip=10.0.2.15/24 gw=10.0.2.2)\n");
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
        if (p && p->sig_pending != 0) {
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

struct socket *sock_create(int domain, int type, int proto) {
    (void)proto;
    if (domain != AF_INET || (type != SOCK_STREAM && type != SOCK_DGRAM)) {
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
    uint8_t *rx_buf = s->rx_buf;
    s->rx_buf = NULL;
    s->used = false;
    s->state = TCP_CLOSED;
    spin_unlock_irqrestore(&net_lock, daif);

    if (send_fin) {
        tcp_send_seg(rip, lport, rport, snd_nxt, rcv_nxt, TCP_FIN | TCP_ACK, NULL, 0);
    }
    if (rx_buf) {
        kfree(rx_buf);
    }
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

struct socket *sock_accept(struct socket *s, uint32_t *peer_ip, uint16_t *peer_port, int *err_out) {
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
        if (p && p->sig_pending != 0) {
            spin_unlock(&net_lock);
            if (err_out) *err_out = -EINTR;
            return NULL;
        }
        proc_sleep_unlock(s, &net_lock);
        spin_unlock(&net_lock);
    }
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
        if (p && p->sig_pending != 0) {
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

ssize_t sock_send(struct socket *s, const void *buf, size_t len) {
    if (!s || !s->used) {
        return -EBADF;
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

ssize_t sock_recv(struct socket *s, void *buf, size_t len) {
    if (!s) {
        return -EBADF;
    }
    if (len == 0) {
        return 0;
    }

    for (;;) {
        virtio_net_poll();
        spin_lock(&net_lock);
        if (!s->used) {
            spin_unlock(&net_lock);
            return -EBADF;
        }
        if (s->rx_rpos != s->rx_wpos) {
            uint8_t *out = (uint8_t *)buf;
            size_t n = 0;
            while (n < len && s->rx_rpos < s->rx_wpos) {
                out[n++] = s->rx_buf[s->rx_rpos % SOCK_RX_CAP];
                s->rx_rpos++;
            }
            spin_unlock(&net_lock);
            return (ssize_t)n;
        }
        if (s->peer_closed || s->state == TCP_CLOSED) {
            spin_unlock(&net_lock);
            return 0; /* EOF */
        }
        struct proc *p = proc_current();
        if (p && p->sig_pending != 0) {
            spin_unlock(&net_lock);
            return -EINTR;
        }
        proc_sleep_unlock(s, &net_lock);
        spin_unlock(&net_lock);
    }
}
