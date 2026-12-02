#ifndef MALIX_VIRTIO_GPU_H
#define MALIX_VIRTIO_GPU_H

#include <malix/types.h>

/* ioctl numbers for /dev/fb0 */
#define FBIO_GET_INFO 0x4600U
#define FBIO_FLUSH    0x4601U

struct fb_info {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t bpp;
};

int      virtio_gpu_init(void);
bool     virtio_gpu_present(void);
uint32_t virtio_gpu_width(void);
uint32_t virtio_gpu_height(void);
int      virtio_gpu_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

#endif /* MALIX_VIRTIO_GPU_H */
