#include "virtio_input.h"
#include "arch.h"
#include "input.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "spinlock.h"
#include "virtio.h"

/* virtio-input: every event device on the bus (keyboard, tablet, ...) feeds
 * the input core (input.c), which owns /dev/input.  Events arrive as Linux
 * evdev records and are passed through unchanged, EV_SYN included.  Each
 * device gets its own event queue, DMA page and IRQ handler; the devices
 * share the one input ring, so readers see a single merged event stream.
 *
 * The device keeps a report (everything up to EV_SYN) and hands it over
 * whole, one buffer per event -- or not at all: a report longer than the
 * free buffers is dropped before this driver sees it.  INPUT_DMA_SLOTS is
 * that bound, far above a real report (a key is 2 events, a pointer move
 * 3); a host that floods the queue with larger reports loses them by
 * design, while small reports keep flowing before and after. */

#define VIRTIO_INPUT_MAX_DEVS 4U
#define INPUT_DMA_SLOTS       32U

struct inp_dev {
    struct spinlock            lock;
    struct virtio_dev         *vdev;
    struct virtqueue           eventq;
    struct virtio_input_event *dma_bufs;
    bool                       ready;
};

static struct inp_dev inp_devs[VIRTIO_INPUT_MAX_DEVS];
static uint32_t       inp_num_devs;

static void inp_repost(struct inp_dev *d, uint16_t desc_id) {
    if (desc_id >= INPUT_DMA_SLOTS) {
        return;
    }
    d->eventq.desc[desc_id].addr  = VIRT_TO_PHYS(&d->dma_bufs[desc_id]);
    d->eventq.desc[desc_id].len   = sizeof(struct virtio_input_event);
    d->eventq.desc[desc_id].flags = VIRTQ_DESC_F_WRITE;
    d->eventq.desc[desc_id].next  = 0;
    virtq_submit(d->vdev, &d->eventq, desc_id);
}

static void inp_drain_used(struct inp_dev *d) {
    uint16_t id = 0;
    uint32_t len = 0;

    while (virtq_poll_used(&d->eventq, &id, &len)) {
        if (id < INPUT_DMA_SLOTS && len >= sizeof(struct virtio_input_event)) {
            struct virtio_input_event *ev = &d->dma_bufs[id];
            input_push(ev->type, ev->code, (int32_t)ev->value);
        }
        inp_repost(d, id);
    }
}

static void inp_irq_handler(void *ctx) {
    struct inp_dev *d = (struct inp_dev *)ctx;
    uint64_t daif = spin_lock_irqsave(&d->lock);
    inp_drain_used(d);
    spin_unlock_irqrestore(&d->lock, daif);
}

int virtio_input_init(void) {
    for (;;) {
        struct virtio_dev *vdev = virtio_find_device(VIRTIO_DEV_INPUT);
        if (!vdev || inp_num_devs >= VIRTIO_INPUT_MAX_DEVS) {
            break;
        }
        struct inp_dev *d = &inp_devs[inp_num_devs];
        spin_init(&d->lock);
        d->vdev = vdev;
        d->ready = false;

        if (virtio_dev_reset_and_negotiate(vdev, 0, NULL) < 0) {
            continue;
        }
        if (virtio_queue_init(vdev, &d->eventq, 0) < 0) {
            continue;
        }

        d->dma_bufs = (struct virtio_input_event *)palloc_zero();
        if (!d->dma_bufs) {
            continue;
        }

        virtio_dev_set_driver_ok(vdev);
        virtio_register_irq(vdev, inp_irq_handler, d);

        for (uint32_t i = 0; i < INPUT_DMA_SLOTS; i++) {
            int desc = virtq_alloc_desc(&d->eventq);
            if (desc < 0) {
                break;
            }
            inp_repost(d, (uint16_t)desc);
        }

        d->ready = true;
        inp_num_devs++;
        input_register("virtio-input");
        if (inp_num_devs == 1) {
            kprintf("[inp]  virtio-input event device ready (/dev/input, IRQ %u)\n",
                    vdev->irq);
        } else {
            kprintf("[inp]  virtio-input event device %u ready (/dev/input, IRQ %u)\n",
                    inp_num_devs - 1U, vdev->irq);
        }
    }
    return inp_num_devs > 0 ? 0 : -ENOENT;
}

bool virtio_input_present(void) {
    return inp_num_devs > 0;
}
