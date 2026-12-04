#include "virtio_input.h"
#include "arch.h"
#include "input.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "spinlock.h"
#include "virtio.h"

/* virtio-input: the device's event queue feeds the input core (input.c),
 * which owns /dev/input.  Events arrive as Linux evdev records and are
 * passed through unchanged, EV_SYN included. */

#define INPUT_DMA_SLOTS  32U

static struct spinlock            inp_lock = SPINLOCK_INIT;
static struct virtio_dev         *inp_dev;
static struct virtqueue           inp_eventq;
static struct virtio_input_event *inp_dma_bufs;
static bool                       inp_ready;

static void inp_repost(uint16_t desc_id) {
    if (desc_id >= INPUT_DMA_SLOTS) {
        return;
    }
    inp_eventq.desc[desc_id].addr  = VIRT_TO_PHYS(&inp_dma_bufs[desc_id]);
    inp_eventq.desc[desc_id].len   = sizeof(struct virtio_input_event);
    inp_eventq.desc[desc_id].flags = VIRTQ_DESC_F_WRITE;
    inp_eventq.desc[desc_id].next  = 0;
    virtq_submit(inp_dev, &inp_eventq, desc_id);
}

static void inp_drain_used(void) {
    uint16_t id = 0;
    uint32_t len = 0;

    while (virtq_poll_used(&inp_eventq, &id, &len)) {
        if (id < INPUT_DMA_SLOTS && len >= sizeof(struct virtio_input_event)) {
            struct virtio_input_event *ev = &inp_dma_bufs[id];
            input_push(ev->type, ev->code, (int32_t)ev->value);
        }
        inp_repost(id);
    }
}

static void inp_irq_handler(void *ctx) {
    (void)ctx;
    uint64_t daif = spin_lock_irqsave(&inp_lock);
    inp_drain_used();
    spin_unlock_irqrestore(&inp_lock, daif);
}

int virtio_input_init(void) {
    spin_init(&inp_lock);
    inp_ready = false;
    inp_dev = virtio_find_device(VIRTIO_DEV_INPUT);
    if (!inp_dev) {
        return -ENOENT;
    }

    if (virtio_dev_reset_and_negotiate(inp_dev, 0, NULL) < 0) {
        return -EIO;
    }
    if (virtio_queue_init(inp_dev, &inp_eventq, 0) < 0) {
        return -EIO;
    }

    inp_dma_bufs = (struct virtio_input_event *)palloc_zero();
    if (!inp_dma_bufs) {
        return -ENOMEM;
    }

    virtio_dev_set_driver_ok(inp_dev);
    virtio_register_irq(inp_dev, inp_irq_handler, NULL);

    for (uint32_t i = 0; i < INPUT_DMA_SLOTS; i++) {
        int d = virtq_alloc_desc(&inp_eventq);
        if (d < 0) {
            break;
        }
        inp_repost((uint16_t)d);
    }

    inp_ready = true;
    input_register("virtio-input");
    kprintf("[inp]  virtio-input event device ready (/dev/input, IRQ %u)\n", inp_dev->irq);
    return 0;
}

bool virtio_input_present(void) {
    return inp_ready;
}
