#ifndef MALIX_VIRTIO_H
#define MALIX_VIRTIO_H

#include <malix/types.h>

/* VirtIO-MMIO register offsets (Spec 4.2.2) */
#define VIRTIO_MMIO_MAGIC_VALUE         0x000UL
#define VIRTIO_MMIO_VERSION             0x004UL
#define VIRTIO_MMIO_DEVICE_ID           0x008UL
#define VIRTIO_MMIO_VENDOR_ID           0x00CUL
#define VIRTIO_MMIO_DEVICE_FEATURES     0x010UL
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014UL
#define VIRTIO_MMIO_DRIVER_FEATURES     0x020UL
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024UL
#define VIRTIO_MMIO_GUEST_PAGE_SIZE     0x028UL /* legacy v1 */
#define VIRTIO_MMIO_QUEUE_SEL           0x030UL
#define VIRTIO_MMIO_QUEUE_NUM_MAX       0x034UL
#define VIRTIO_MMIO_QUEUE_NUM           0x038UL
#define VIRTIO_MMIO_QUEUE_ALIGN         0x03CUL /* legacy v1 */
#define VIRTIO_MMIO_QUEUE_PFN           0x040UL /* legacy v1 */
#define VIRTIO_MMIO_QUEUE_READY         0x044UL /* modern v2 */
#define VIRTIO_MMIO_QUEUE_NOTIFY        0x050UL
#define VIRTIO_MMIO_INTERRUPT_STATUS    0x060UL
#define VIRTIO_MMIO_INTERRUPT_ACK       0x064UL
#define VIRTIO_MMIO_STATUS              0x070UL
#define VIRTIO_MMIO_QUEUE_DESC_LOW      0x080UL
#define VIRTIO_MMIO_QUEUE_DESC_HIGH     0x084UL
#define VIRTIO_MMIO_QUEUE_DRIVER_LOW    0x090UL
#define VIRTIO_MMIO_QUEUE_DRIVER_HIGH   0x094UL
#define VIRTIO_MMIO_QUEUE_DEVICE_LOW    0x0A0UL
#define VIRTIO_MMIO_QUEUE_DEVICE_HIGH   0x0A4UL
#define VIRTIO_MMIO_CONFIG              0x100UL

#define VIRTIO_MMIO_MAGIC               0x74726976U /* "virt" */

/* VirtIO device IDs */
#define VIRTIO_DEV_NET     1U
#define VIRTIO_DEV_BLK     2U
#define VIRTIO_DEV_CONSOLE 3U
#define VIRTIO_DEV_RNG     4U
#define VIRTIO_DEV_GPU     16U
#define VIRTIO_DEV_INPUT   18U

/* Status register bits */
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER      2U
#define VIRTIO_STATUS_DRIVER_OK   4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_FAILED      128U

/* Descriptor flags */
#define VIRTQ_DESC_F_NEXT         1U
#define VIRTQ_DESC_F_WRITE        2U
#define VIRTQ_DESC_F_INDIRECT     4U

#define VIRTQ_SIZE                64U
#define VIRTIO_MAX_DEVS           32U
#define VIRTIO_MAX_QUEUES         8U

enum virtio_transport {
    VIRTIO_TRANSPORT_MMIO = 0,
    VIRTIO_TRANSPORT_PCI  = 1,
};

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[VIRTQ_SIZE];
    uint16_t used_event;
} __attribute__((packed));

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
} __attribute__((packed));

struct virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct virtq_used_elem ring[VIRTQ_SIZE];
    uint16_t avail_event;
} __attribute__((packed));

struct virtqueue {
    uint32_t             qidx;
    uint32_t             size;
    void                *mem;       /* 2 contiguous pages (page 0: desc+avail, page 1: used) */
    struct virtq_desc   *desc;
    struct virtq_avail  *avail;
    struct virtq_used   *used;
    uint16_t             last_used_idx;
    uint16_t             free_head;
    uint16_t             num_free;
    bool                 in_use[VIRTQ_SIZE];
};

typedef void (*virtio_irq_fn)(void *ctx);

struct virtio_dev {
    enum virtio_transport transport;
    uintptr_t             base;       /* Kernel VA: MMIO base or PCI common_cfg */
    uint64_t              phys_base;
    uint32_t              irq;
    uint32_t              version;    /* 1 (legacy MMIO) or 2 (modern MMIO / PCI 1.x) */
    uint32_t              device_id;
    uint32_t              vendor_id;
    uint32_t              pci_dev;    /* PCI bus 0 device number (PCI transport) */
    uintptr_t             common_cfg;
    uintptr_t             notify_base;
    uint32_t              notify_mult;
    uintptr_t             isr_cfg;
    uintptr_t             device_cfg;
    uintptr_t             queue_notify[VIRTIO_MAX_QUEUES];
    bool                  claimed;
    virtio_irq_fn         irq_handler;
    void                 *irq_ctx;
};

/* Probe VirtIO-MMIO slots and (when mapped) VirtIO-PCI Modern devices on bus 0 */
void               virtio_probe_all(void);
struct virtio_dev *virtio_find_device(uint32_t device_id);
void               virtio_register_irq(struct virtio_dev *dev, virtio_irq_fn fn, void *ctx);
uint32_t           virtio_ack_irq(struct virtio_dev *dev);
bool               virtio_handle_irq(uint32_t irq);

/* Device initialization helpers */
int  virtio_dev_reset_and_negotiate(struct virtio_dev *dev, uint64_t req_features,
                                    uint64_t *accepted_out);
void virtio_dev_set_driver_ok(struct virtio_dev *dev);
int  virtio_queue_init(struct virtio_dev *dev, struct virtqueue *vq, uint32_t qidx);

/* Descriptor & submission helpers */
int  virtq_alloc_desc(struct virtqueue *vq);
void virtq_free_chain(struct virtqueue *vq, uint16_t head);
void virtq_submit(struct virtio_dev *dev, struct virtqueue *vq, uint16_t head);
bool virtq_poll_used(struct virtqueue *vq, uint16_t *id_out, uint32_t *len_out);

/* MMIO config helpers */
uint32_t virtio_read32(struct virtio_dev *dev, uintptr_t off);
void     virtio_write32(struct virtio_dev *dev, uintptr_t off, uint32_t val);
uint8_t virtio_cfg_read8(struct virtio_dev *dev, uintptr_t off);
uint16_t virtio_cfg_read16(struct virtio_dev *dev, uintptr_t off);
uint32_t virtio_cfg_read32(struct virtio_dev *dev, uintptr_t off);
uint64_t virtio_cfg_read64(struct virtio_dev *dev, uintptr_t off);

#endif /* MALIX_VIRTIO_H */
