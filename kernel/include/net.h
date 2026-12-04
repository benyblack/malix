#ifndef MALIX_NET_H
#define MALIX_NET_H

#include <malix/types.h>

#define AF_INET      2
#define SOCK_STREAM  1
#define SOCK_DGRAM   2

/* Host-order IPv4 helper */
#define IPV4_ADDR(a, b, c, d) \
    (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

struct socket;

void    net_init(void);
void    net_rx_frame(const uint8_t *frame, size_t len);
int     net_ping(uint32_t dst_ip, uint16_t seq, uint32_t *rtt_ms_out);
bool    net_has_link(void);

/* Socket operations */
struct socket *sock_create(int domain, int type, int proto);
void           sock_close(struct socket *s);
int            sock_bind(struct socket *s, uint32_t ip, uint16_t port);
int            sock_listen(struct socket *s, int backlog);
struct socket *sock_accept(struct socket *s, uint32_t *peer_ip, uint16_t *peer_port,
                           int *err_out, bool nonblock);
int            sock_shutdown(struct socket *s, int how);
/* Accessors for the opaque socket object */
int            sock_get_type(struct socket *s);
uint16_t       sock_get_local_port(struct socket *s);
int            sock_connect(struct socket *s, uint32_t dst_ip, uint16_t dst_port);
ssize_t        sock_send(struct socket *s, const void *buf, size_t len);
ssize_t        sock_send_nb(struct socket *s, const void *buf, size_t len);
ssize_t        sock_recv(struct socket *s, void *buf, size_t len);
ssize_t        sock_recv_nb(struct socket *s, void *buf, size_t len);
uint32_t       sock_poll_events(struct socket *s);
/* AF_NETLINK (NETLINK_ROUTE): answers RTM_GETADDR with the one IPv4
 * address, which is what glibc's getaddrinfo() needs to conclude that the
 * host has no IPv6.  Bind assigns the port id (0 = the caller's fallback). */
int            sock_netlink_bind(struct socket *s, uint32_t pid, uint32_t fallback_pid);
uint32_t       sock_netlink_pid(const struct socket *s);

/* AF_UNIX SOCK_STREAM socketpair (no path sockets): two connected ends */
int            sock_pair_create(struct socket **a_out, struct socket **b_out);
/* Wake the poll engine after a socket state change (data, space, connect,
 * accept queue, hangup).  Called by the net rx path and socket syscalls. */
void           sock_notify_poll(void);

#endif /* MALIX_NET_H */
