#ifndef MALIX_VIRTIO_NET_H
#define MALIX_VIRTIO_NET_H

#include <malix/types.h>

int  virtio_net_init(void);
bool virtio_net_present(void);
void virtio_net_get_mac(uint8_t mac_out[6]);
int  virtio_net_tx(const void *frame, size_t len);
void virtio_net_poll(void);

#endif /* MALIX_VIRTIO_NET_H */
