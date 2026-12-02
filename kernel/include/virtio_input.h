#ifndef MALIX_VIRTIO_INPUT_H
#define MALIX_VIRTIO_INPUT_H

#include <malix/types.h>

/* Standard Linux evdev / virtio-input event packet */
struct virtio_input_event {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} __attribute__((packed));

int  virtio_input_init(void);
bool virtio_input_present(void);

#endif /* MALIX_VIRTIO_INPUT_H */
