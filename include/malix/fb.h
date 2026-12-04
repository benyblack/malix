#ifndef MALIX_FB_H
#define MALIX_FB_H

#include <stdint.h>

/* /dev/fb0: the virtio-gpu scanout, 32 bits per pixel, B8G8R8X8.  A write()
 * to the device copies pixels in sequence (a whole-frame write shows the
 * frame); the ioctls below address it by rectangle. */

#define FBIO_GET_INFO   0x4600u /* struct fb_info */
#define FBIO_FLUSH      0x4601u /* show the whole framebuffer */
#define FBIO_BLIT       0x4602u /* struct fb_blit: copy a rectangle in */
#define FBIO_FLUSH_RECT 0x4603u /* struct fb_rect: show a rectangle */

struct fb_info {
    uint32_t width;
    uint32_t height;
    uint32_t pitch; /* bytes per row */
    uint32_t bpp;
};

/* FBIO_BLIT: the rectangle (x, y, w, h) of the screen is filled from the
 * caller's buffer, `stride` bytes between rows.  The clip is applied to
 * the screen; nothing is shown until a flush covers the rectangle. */
struct fb_blit {
    const void *data;
    uint32_t    stride;
    int32_t     x;
    int32_t     y;
    int32_t     w;
    int32_t     h;
};

struct fb_rect {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
};

#endif /* MALIX_FB_H */
