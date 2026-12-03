#ifndef MALIX_VIRTIO_CONSOLE_H
#define MALIX_VIRTIO_CONSOLE_H

#include <malix/types.h>

typedef void (*virtio_console_rx_cb)(char c, void *ctx);

int  virtio_console_init(void);
bool virtio_console_active(void);
void virtio_console_putc_raw(char c);
void virtio_console_write_raw(const char *buf, size_t len);
void virtio_console_flush(void);
void virtio_console_ack_isr(void);
bool virtio_console_has_rx(void);
bool virtio_console_drain_rx(virtio_console_rx_cb cb, void *ctx);

#endif /* MALIX_VIRTIO_CONSOLE_H */
