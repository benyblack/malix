#ifndef MALIX_VIRTIO_GPU_H
#define MALIX_VIRTIO_GPU_H

#include <malix/fb.h>
#include <malix/types.h>

/* The framebuffer ioctl numbers and the fb_info/fb_blit/fb_rect structs
 * come from the shared <malix/fb.h> header (also in the guest sysroot for
 * MCC-compiled programs). */

int      virtio_gpu_init(void);
bool     virtio_gpu_present(void);
uint32_t virtio_gpu_width(void);
uint32_t virtio_gpu_height(void);
int      virtio_gpu_flush(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

#endif /* MALIX_VIRTIO_GPU_H */
