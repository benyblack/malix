#include "virtio_gpu.h"
#include "arch.h"
#include "fs.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "syscall.h"
#include "proc.h"
#include "virtio.h"

/* VirtIO-GPU 2D command constants (VirtIO Spec 5.7) */
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO        0x0100U
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      0x0101U
#define VIRTIO_GPU_CMD_RESOURCE_UNREF          0x0102U
#define VIRTIO_GPU_CMD_SET_SCANOUT             0x0103U
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH          0x0104U
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     0x0105U
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106U

#define VIRTIO_GPU_RESP_OK_NODATA              0x1100U
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO        0x1101U

#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM       2U
#define VIRTIO_GPU_MAX_SCANOUTS                16U
#define GPU_RES_ID                             1U

#define GPU_DEFAULT_WIDTH                      640U
#define GPU_DEFAULT_HEIGHT                     480U

struct gpu_ctrl_hdr {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
} __attribute__((packed));

struct gpu_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} __attribute__((packed));

struct gpu_display_one {
    struct gpu_rect r;
    uint32_t enabled;
    uint32_t flags;
} __attribute__((packed));

struct gpu_resp_display_info {
    struct gpu_ctrl_hdr    hdr;
    struct gpu_display_one pmodes[VIRTIO_GPU_MAX_SCANOUTS];
} __attribute__((packed));

struct gpu_resource_create_2d {
    struct gpu_ctrl_hdr hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} __attribute__((packed));

struct gpu_mem_entry {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} __attribute__((packed));

struct gpu_attach_backing {
    struct gpu_ctrl_hdr  hdr;
    uint32_t             resource_id;
    uint32_t             nr_entries;
    struct gpu_mem_entry entry;
} __attribute__((packed));

struct gpu_set_scanout {
    struct gpu_ctrl_hdr hdr;
    struct gpu_rect     r;
    uint32_t            scanout_id;
    uint32_t            resource_id;
} __attribute__((packed));

struct gpu_transfer_to_host_2d {
    struct gpu_ctrl_hdr hdr;
    struct gpu_rect     r;
    uint64_t            offset;
    uint32_t            resource_id;
    uint32_t            padding;
} __attribute__((packed));

struct gpu_resource_flush {
    struct gpu_ctrl_hdr hdr;
    struct gpu_rect     r;
    uint32_t            resource_id;
    uint32_t            padding;
} __attribute__((packed));

static struct virtio_dev *gpu_dev;
static struct virtqueue   gpu_ctrlq;
static uint32_t          *gpu_fb;
static uint32_t           gpu_width;
static uint32_t           gpu_height;
static size_t             gpu_fb_size;
static bool               gpu_ready;

/* Page-aligned DMA scratch page for control request + response */
static uint8_t *gpu_cmd_page;

static int gpu_send_cmd(const void *req, uint32_t req_len, void *resp, uint32_t resp_len) {
    if (!gpu_dev || !gpu_cmd_page || req_len > 2048U || resp_len > 2048U) {
        return -EINVAL;
    }

    uint8_t *req_dma  = gpu_cmd_page;
    uint8_t *resp_dma = gpu_cmd_page + 2048U;
    memcpy(req_dma, req, req_len);
    memset(resp_dma, 0, resp_len);

    int d0 = virtq_alloc_desc(&gpu_ctrlq);
    int d1 = virtq_alloc_desc(&gpu_ctrlq);
    if (d0 < 0 || d1 < 0) {
        if (d0 >= 0) virtq_free_chain(&gpu_ctrlq, (uint16_t)d0);
        if (d1 >= 0) virtq_free_chain(&gpu_ctrlq, (uint16_t)d1);
        return -EAGAIN;
    }

    gpu_ctrlq.desc[d0].addr  = VIRT_TO_PHYS(req_dma);
    gpu_ctrlq.desc[d0].len   = req_len;
    gpu_ctrlq.desc[d0].flags = VIRTQ_DESC_F_NEXT;
    gpu_ctrlq.desc[d0].next  = (uint16_t)d1;

    gpu_ctrlq.desc[d1].addr  = VIRT_TO_PHYS(resp_dma);
    gpu_ctrlq.desc[d1].len   = resp_len;
    gpu_ctrlq.desc[d1].flags = VIRTQ_DESC_F_WRITE;
    gpu_ctrlq.desc[d1].next  = 0;

    virtq_submit(gpu_dev, &gpu_ctrlq, (uint16_t)d0);

    uint16_t used_id = 0;
    uint32_t used_len = 0;
    for (uint32_t spin = 0; spin < 10000000U; spin++) {
        if (virtq_poll_used(&gpu_ctrlq, &used_id, &used_len)) {
            break;
        }
        __asm__ volatile("yield" ::: "memory");
    }

    (void)virtio_ack_irq(gpu_dev);
    virtq_free_chain(&gpu_ctrlq, (uint16_t)d0);
    memcpy(resp, resp_dma, resp_len);
    return 0;
}

int virtio_gpu_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!gpu_ready) {
        return -ENOTDIR;
    }
    if (w == 0 || x + w > gpu_width)  w = gpu_width - x;
    if (h == 0 || y + h > gpu_height) h = gpu_height - y;

    struct gpu_transfer_to_host_2d xfer;
    memset(&xfer, 0, sizeof(xfer));
    xfer.hdr.type    = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
    xfer.r.x         = x;
    xfer.r.y         = y;
    xfer.r.width     = w;
    xfer.r.height    = h;
    xfer.offset      = ((uint64_t)y * gpu_width + x) * 4UL;
    xfer.resource_id = GPU_RES_ID;

    struct gpu_ctrl_hdr resp;
    if (gpu_send_cmd(&xfer, sizeof(xfer), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return -EIO;
    }

    struct gpu_resource_flush fl;
    memset(&fl, 0, sizeof(fl));
    fl.hdr.type    = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
    fl.r.x         = x;
    fl.r.y         = y;
    fl.r.width     = w;
    fl.r.height    = h;
    fl.resource_id = GPU_RES_ID;

    if (gpu_send_cmd(&fl, sizeof(fl), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        return -EIO;
    }
    return 0;
}

static void gpu_draw_boot_splash(void) {
    for (uint32_t y = 0; y < gpu_height; y++) {
        uint32_t r = 16U + (y * 24U) / gpu_height;
        uint32_t g = 24U + (y * 40U) / gpu_height;
        uint32_t b = 48U + (y * 80U) / gpu_height;
        uint32_t col = (r << 16) | (g << 8) | b;
        for (uint32_t x = 0; x < gpu_width; x++) {
            gpu_fb[y * gpu_width + x] = col;
        }
    }
    /* Crisp accent frame & header bar */
    for (uint32_t y = 0; y < 28; y++) {
        for (uint32_t x = 0; x < gpu_width; x++) {
            gpu_fb[y * gpu_width + x] = 0x001E293B;
        }
    }
    for (uint32_t x = 0; x < gpu_width; x++) {
        gpu_fb[28 * gpu_width + x] = 0x0038BDF8;
    }
    virtio_gpu_flush(0, 0, gpu_width, gpu_height);
}

static ssize_t fb_dev_read(void *priv, uint32_t off, void *dst, size_t len) {
    (void)priv;
    if (!gpu_ready || off >= gpu_fb_size) {
        return 0;
    }
    if (len > gpu_fb_size - off) {
        len = gpu_fb_size - off;
    }
    memcpy(dst, (const uint8_t *)gpu_fb + off, len);
    return (ssize_t)len;
}

static ssize_t fb_dev_write(void *priv, uint32_t off, const void *src, size_t len) {
    (void)priv;
    if (!gpu_ready || off >= gpu_fb_size) {
        return -ENOSPC;
    }
    if (len > gpu_fb_size - off) {
        len = gpu_fb_size - off;
    }
    memcpy((uint8_t *)gpu_fb + off, src, len);
    if (off + len >= gpu_fb_size) {
        virtio_gpu_flush(0, 0, gpu_width, gpu_height);
    }
    return (ssize_t)len;
}

/* Clip a caller rectangle to the screen; false when it is empty */
static bool fb_clip_rect(int32_t x, int32_t y, int32_t w, int32_t h,
                         uint32_t *cx, uint32_t *cy, uint32_t *cw, uint32_t *ch) {
    if (w <= 0 || h <= 0) {
        return false;
    }
    int32_t x0 = x < 0 ? 0 : x;
    int32_t y0 = y < 0 ? 0 : y;
    int32_t x1 = x + w;
    int32_t y1 = y + h;
    if (x1 <= 0 || y1 <= 0 ||
        x0 >= (int32_t)gpu_width || y0 >= (int32_t)gpu_height) {
        return false;
    }
    if (x1 > (int32_t)gpu_width)  x1 = (int32_t)gpu_width;
    if (y1 > (int32_t)gpu_height) y1 = (int32_t)gpu_height;
    *cx = (uint32_t)x0;
    *cy = (uint32_t)y0;
    *cw = (uint32_t)(x1 - x0);
    *ch = (uint32_t)(y1 - y0);
    return true;
}

static int fb_dev_ioctl(void *priv, uint32_t req, uint64_t arg) {
    (void)priv;
    if (!gpu_ready) {
        return -EIO;
    }
    struct proc *p = proc_current();
    if (req == FBIO_GET_INFO) {
        struct fb_info info;
        info.width  = gpu_width;
        info.height = gpu_height;
        info.pitch  = gpu_width * 4U;
        info.bpp    = 32U;
        if (!p || copy_to_user(p, arg, &info, sizeof(info)) < 0) {
            return -EFAULT;
        }
        return 0;
    }
    if (req == FBIO_FLUSH) {
        return virtio_gpu_flush(0, 0, gpu_width, gpu_height);
    }
    if (req == FBIO_BLIT) {
        /* Copy the caller's rectangle into the shadow buffer row by row
         * (user pages can straddle rows and unmapped bytes report EFAULT) */
        struct fb_blit bl;
        if (!p || copy_from_user(p, &bl, arg, sizeof(bl)) < 0) {
            return -EFAULT;
        }
        uint32_t cx, cy, cw, ch;
        if (!fb_clip_rect(bl.x, bl.y, bl.w, bl.h, &cx, &cy, &cw, &ch)) {
            return 0; /* fully clipped: nothing to do */
        }
        const uint8_t *src = (const uint8_t *)bl.data;
        size_t stride = bl.stride ? (size_t)bl.stride : (size_t)bl.w * 4UL;
        /* Rows/columns the clip skipped (cx >= bl.x, cy >= bl.y after
         * clipping): the caller's rectangle may start off-screen */
        int32_t skip_y = (int32_t)cy - bl.y;
        int32_t skip_x = (int32_t)cx - bl.x;
        for (uint32_t row = 0; row < ch; row++) {
            const void *u = src + (size_t)(skip_y + (int32_t)row) * stride +
                            (size_t)skip_x * 4UL;
            void *d = (uint8_t *)gpu_fb + ((size_t)(cy + row) * gpu_width + cx) * 4UL;
            if (copy_from_user(p, d, (uint64_t)(uintptr_t)u, (size_t)cw * 4UL) < 0) {
                return -EFAULT;
            }
        }
        return 0;
    }
    if (req == FBIO_FLUSH_RECT) {
        struct fb_rect rc;
        if (!p || copy_from_user(p, &rc, arg, sizeof(rc)) < 0) {
            return -EFAULT;
        }
        uint32_t cx, cy, cw, ch;
        if (!fb_clip_rect(rc.x, rc.y, rc.w, rc.h, &cx, &cy, &cw, &ch)) {
            return 0; /* fully clipped: nothing to show */
        }
        return virtio_gpu_flush(cx, cy, cw, ch);
    }
    return -EINVAL;
}

int virtio_gpu_init(void) {
    gpu_ready = false;
    gpu_dev = virtio_find_device(VIRTIO_DEV_GPU);
    if (!gpu_dev) {
        return -ENOENT;
    }

    if (virtio_dev_reset_and_negotiate(gpu_dev, 0, NULL) < 0) {
        kprintf("[gpu]  virtio-gpu feature negotiation failed\n");
        return -EIO;
    }
    if (virtio_queue_init(gpu_dev, &gpu_ctrlq, 0) < 0) {
        kprintf("[gpu]  virtio-gpu controlq init failed\n");
        return -EIO;
    }
    virtio_dev_set_driver_ok(gpu_dev);

    gpu_cmd_page = (uint8_t *)palloc_zero();
    if (!gpu_cmd_page) {
        return -ENOMEM;
    }

    /* Query display info */
    struct gpu_ctrl_hdr info_req;
    memset(&info_req, 0, sizeof(info_req));
    info_req.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;
    struct gpu_resp_display_info info_resp;
    gpu_width  = GPU_DEFAULT_WIDTH;
    gpu_height = GPU_DEFAULT_HEIGHT;
    /* Use the host's mode when it is one we can back (bounded by the
     * 1280x800 maximum the DMA window was sized for) */
    if (gpu_send_cmd(&info_req, sizeof(info_req), &info_resp, sizeof(info_resp)) == 0 &&
        info_resp.hdr.type == VIRTIO_GPU_RESP_OK_DISPLAY_INFO &&
        info_resp.pmodes[0].enabled &&
        info_resp.pmodes[0].r.width > 0 && info_resp.pmodes[0].r.width <= 1280U &&
        info_resp.pmodes[0].r.height > 0 && info_resp.pmodes[0].r.height <= 800U) {
        gpu_width  = info_resp.pmodes[0].r.width;
        gpu_height = info_resp.pmodes[0].r.height;
    }

    gpu_fb_size = (size_t)gpu_width * (size_t)gpu_height * 4UL;
    size_t npages = ALIGN_UP(gpu_fb_size, PAGE_SIZE) >> PAGE_SHIFT;
    gpu_fb = (uint32_t *)palloc_contiguous(npages);
    if (!gpu_fb) {
        kprintf("[gpu]  out of contiguous memory for %ux%u framebuffer\n", gpu_width, gpu_height);
        return -ENOMEM;
    }
    memset(gpu_fb, 0, npages * PAGE_SIZE);

    /* 1. Create 2D resource */
    struct gpu_resource_create_2d cr;
    memset(&cr, 0, sizeof(cr));
    cr.hdr.type    = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
    cr.resource_id = GPU_RES_ID;
    cr.format      = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
    cr.width       = gpu_width;
    cr.height      = gpu_height;
    struct gpu_ctrl_hdr resp;
    if (gpu_send_cmd(&cr, sizeof(cr), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        kprintf("[gpu]  RESOURCE_CREATE_2D failed (0x%x)\n", resp.type);
        return -EIO;
    }

    /* 2. Attach physical backing pages */
    struct gpu_attach_backing ab;
    memset(&ab, 0, sizeof(ab));
    ab.hdr.type     = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
    ab.resource_id  = GPU_RES_ID;
    ab.nr_entries   = 1U;
    ab.entry.addr   = VIRT_TO_PHYS(gpu_fb);
    ab.entry.length = (uint32_t)gpu_fb_size;
    if (gpu_send_cmd(&ab, sizeof(ab), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        kprintf("[gpu]  RESOURCE_ATTACH_BACKING failed (0x%x)\n", resp.type);
        return -EIO;
    }

    /* 3. Bind scanout 0 */
    struct gpu_set_scanout ss;
    memset(&ss, 0, sizeof(ss));
    ss.hdr.type    = VIRTIO_GPU_CMD_SET_SCANOUT;
    ss.r.x         = 0;
    ss.r.y         = 0;
    ss.r.width     = gpu_width;
    ss.r.height    = gpu_height;
    ss.scanout_id  = 0;
    ss.resource_id = GPU_RES_ID;
    if (gpu_send_cmd(&ss, sizeof(ss), &resp, sizeof(resp)) < 0 ||
        resp.type != VIRTIO_GPU_RESP_OK_NODATA) {
        kprintf("[gpu]  SET_SCANOUT failed (0x%x)\n", resp.type);
        return -EIO;
    }

    gpu_ready = true;
    gpu_draw_boot_splash();
    vfs_register_dev("fb0", fb_dev_read, fb_dev_write, fb_dev_ioctl, NULL);

    kprintf("[gpu]  virtio-gpu %ux%ux32 BGRA framebuffer ready (/dev/fb0)\n",
            gpu_width, gpu_height);
    return 0;
}

bool virtio_gpu_present(void) {
    return gpu_ready;
}

uint32_t virtio_gpu_width(void) {
    return gpu_width;
}

uint32_t virtio_gpu_height(void) {
    return gpu_height;
}
