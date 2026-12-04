#include "ulibc.h"
#include <malix/fb.h>
#include <malix/input.h>

/* 8x8 map for the fixed-point Wolfenstein/DOOM-style 3D raycaster */
static const uint8_t world_map[8][8] = {
    { 1, 1, 1, 1, 1, 1, 1, 1 },
    { 1, 0, 0, 0, 0, 2, 0, 1 },
    { 1, 0, 3, 0, 0, 2, 0, 1 },
    { 1, 0, 3, 0, 0, 0, 0, 1 },
    { 1, 0, 0, 0, 4, 4, 0, 1 },
    { 1, 0, 2, 0, 0, 0, 0, 1 },
    { 1, 0, 0, 0, 0, 3, 0, 1 },
    { 1, 1, 1, 1, 1, 1, 1, 1 },
};

static void fill_rect(uint32_t *fb, uint32_t w, uint32_t h,
                      uint32_t x0, uint32_t y0, uint32_t rw, uint32_t rh,
                      uint32_t color) {
    uint32_t x1 = x0 + rw;
    uint32_t y1 = y0 + rh;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (uint32_t y = y0; y < y1; y++) {
        uint32_t *row = fb + y * w;
        for (uint32_t x = x0; x < x1; x++) {
            row[x] = color;
        }
    }
}

static void draw_window(uint32_t *fb, uint32_t w, uint32_t h,
                        uint32_t x, uint32_t y, uint32_t ww, uint32_t wh,
                        uint32_t bg) {
    /* Drop shadow */
    fill_rect(fb, w, h, x + 6, y + 6, ww, wh, 0x00090E1A);
    /* Outer border */
    fill_rect(fb, w, h, x, y, ww, wh, 0x0038BDF8);
    /* Title bar */
    fill_rect(fb, w, h, x + 2, y + 2, ww - 4, 22, 0x001E293B);
    /* Window control buttons (red/yellow/green) */
    fill_rect(fb, w, h, x + 10, y + 8, 10, 10, 0x00EF4444);
    fill_rect(fb, w, h, x + 26, y + 8, 10, 10, 0x00F59E0B);
    fill_rect(fb, w, h, x + 42, y + 8, 10, 10, 0x0010B981);
    /* Client body */
    fill_rect(fb, w, h, x + 2, y + 24, ww - 4, wh - 26, bg);
}

/* Fixed-point 16.16 DDA 3D raycaster (zero FP needed; uses integer math only) */
static void render_raycast(uint32_t *fb, uint32_t w, uint32_t h,
                           uint32_t vx, uint32_t vy, uint32_t vw, uint32_t vh) {
    /* Player at (1.5, 1.5), facing (+0.93, +0.37) */
    const int32_t FP = 65536;
    int32_t pos_x   = (3 * FP) / 2;
    int32_t pos_y   = (3 * FP) / 2;
    int32_t dir_x   = 60948;  /* ~0.93 */
    int32_t dir_y   = 24248;  /* ~0.37 */
    int32_t plane_x = -16000;
    int32_t plane_y =  40200;

    for (uint32_t col = 0; col < vw; col++) {
        /* cam_x in [-FP, +FP] */
        int64_t cam_x = ((int64_t)(2 * col) * FP) / (int64_t)vw - FP;
        int32_t ray_x = dir_x + (int32_t)((plane_x * cam_x) >> 16);
        int32_t ray_y = dir_y + (int32_t)((plane_y * cam_x) >> 16);

        int32_t map_x = pos_x >> 16;
        int32_t map_y = pos_y >> 16;

        int32_t abs_rx = ray_x < 0 ? -ray_x : ray_x;
        int32_t abs_ry = ray_y < 0 ? -ray_y : ray_y;
        int32_t delta_x = abs_rx < 64 ? (1 << 28) : (int32_t)(((int64_t)FP * FP) / abs_rx);
        int32_t delta_y = abs_ry < 64 ? (1 << 28) : (int32_t)(((int64_t)FP * FP) / abs_ry);

        int32_t step_x, step_y;
        int32_t side_x, side_y;

        if (ray_x < 0) {
            step_x = -1;
            side_x = (int32_t)(((int64_t)(pos_x - (map_x << 16)) * delta_x) >> 16);
        } else {
            step_x = 1;
            side_x = (int32_t)(((int64_t)(((map_x + 1) << 16) - pos_x) * delta_x) >> 16);
        }
        if (ray_y < 0) {
            step_y = -1;
            side_y = (int32_t)(((int64_t)(pos_y - (map_y << 16)) * delta_y) >> 16);
        } else {
            step_y = 1;
            side_y = (int32_t)(((int64_t)(((map_y + 1) << 16) - pos_y) * delta_y) >> 16);
        }

        uint8_t hit = 0;
        int side = 0;
        for (int step = 0; step < 32; step++) {
            if (side_x < side_y) {
                side_x += delta_x;
                map_x  += step_x;
                side    = 0;
            } else {
                side_y += delta_y;
                map_y  += step_y;
                side    = 1;
            }
            if (map_x < 0 || map_x >= 8 || map_y < 0 || map_y >= 8) {
                hit = 1;
                break;
            }
            if (world_map[map_y][map_x] != 0) {
                hit = world_map[map_y][map_x];
                break;
            }
        }

        int32_t dist = (side == 0) ? (side_x - delta_x) : (side_y - delta_y);
        if (dist < 4096) dist = 4096;

        int32_t line_h = (int32_t)(((int64_t)vh * FP) / dist);
        int32_t draw_s = (int32_t)(vh / 2) - line_h / 2;
        int32_t draw_e = (int32_t)(vh / 2) + line_h / 2;
        if (draw_s < 0) draw_s = 0;
        if (draw_e > (int32_t)vh) draw_e = (int32_t)vh;

        uint32_t base_col = 0x00DC2626;
        if (hit == 2) base_col = 0x0022C55E;
        else if (hit == 3) base_col = 0x003B82F6;
        else if (hit == 4) base_col = 0x00F59E0B;

        if (side == 1) {
            base_col = ((base_col >> 1) & 0x007F7F7F);
        }

        uint32_t sx = vx + col;
        for (uint32_t row = 0; row < vh; row++) {
            uint32_t c;
            if ((int32_t)row < draw_s) {
                /* Ceiling gradient */
                uint32_t g = 18U + (row * 40U) / (vh / 2 + 1);
                c = (g << 16) | (g << 8) | (g + 32U);
            } else if ((int32_t)row < draw_e) {
                c = base_col;
            } else {
                /* Floor gradient */
                uint32_t f = 24U + ((row - vh / 2) * 56U) / (vh / 2 + 1);
                c = ((f + 16U) << 16) | (f << 8) | (f / 2);
            }
            if (sx < w && vy + row < h) {
                fb[(vy + row) * w + sx] = c;
            }
        }
    }
}

/* --input [n]: read n events (default 1), one line per event.
 * --input-nb [n]: the same on a non-blocking descriptor: stops with one
 * EAGAIN line when the queue has nothing more */
static int read_input_events(int count, int nonblock) {
    int fd = open("/dev/input", O_RDONLY | (nonblock ? O_NONBLOCK : 0));
    if (fd < 0) {
        dprintf(STDERR_FILENO, "gfx: cannot open /dev/input\n");
        return 1;
    }
    for (int i = 0; i < count; i++) {
        struct input_event ev;
        ssize_t n = read(fd, &ev, sizeof(ev));
        if (nonblock && n == -EAGAIN) {
            printf("[input] nothing waiting (EAGAIN)\n");
            break;
        }
        if (n != (ssize_t)sizeof(ev)) {
            dprintf(STDERR_FILENO, "gfx: input read failed (%ld)\n", n);
            close(fd);
            return 1;
        }
        printf("[input] type=%u code=%u value=%u\n", ev.type, ev.code, ev.value);
    }
    close(fd);
    return 0;
}

/* --input-storm ms: drain /dev/input without blocking for ms milliseconds
 * and report how many events arrived -- a reader that keeps running while
 * a device floods the queue */
static int input_storm(int ms) {
    int fd = open("/dev/input", O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "gfx: cannot open /dev/input\n");
        return 1;
    }
    int64_t t0 = uptime_ms();
    long total = 0;
    for (;;) {
        struct pollfd pf;
        pf.fd = fd;
        pf.events = POLLIN;
        pf.revents = 0;
        int prc = poll(&pf, 1, 50);
        if (prc < 0) {
            dprintf(STDERR_FILENO, "gfx: input poll failed (%d)\n", prc);
            close(fd);
            return 1;
        }
        for (;;) {
            struct input_event ev;
            ssize_t n = read(fd, &ev, sizeof(ev));
            if (n == (ssize_t)sizeof(ev)) {
                total++;
                continue;
            }
            if (n != -EAGAIN) {
                dprintf(STDERR_FILENO, "gfx: input read failed (%ld)\n", n);
                close(fd);
                return 1;
            }
            break;
        }
        if (uptime_ms() - t0 >= ms) {
            break;
        }
    }
    close(fd);
    printf("[input] storm: %ld events in %d ms\n", total, ms);
    return 0;
}

/* --blit: four coloured quadrants painted through FBIO_BLIT and shown
 * with FBIO_FLUSH_RECT per quadrant -- a whole-frame write is never used.
 * The scanout is B8G8R8X8, whose little-endian words take a plain
 * 0x00RRGGBB value (byte 0 becomes the blue channel). */
static int blit_quadrants(void) {
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "gfx: /dev/fb0 not available\n");
        return 1;
    }
    struct fb_info info;
    if (ioctl(fd, FBIO_GET_INFO, (uint64_t)(uintptr_t)&info) < 0) {
        dprintf(STDERR_FILENO, "gfx: FBIO_GET_INFO failed\n");
        close(fd);
        return 1;
    }

    uint32_t qw = info.width / 2;
    uint32_t qh = info.height / 2;
    size_t bufsz = (size_t)qw * (size_t)qh * 4UL;
    uint32_t *buf = (uint32_t *)mmap(NULL, bufsz, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS);
    if (buf == MAP_FAILED) {
        dprintf(STDERR_FILENO, "gfx: mmap failed\n");
        close(fd);
        return 1;
    }

    static const uint32_t quad_rgb[4] = {
        0x00DC2626, /* red    (top left)     */
        0x0022C55E, /* green  (top right)    */
        0x003B82F6, /* blue   (bottom left)  */
        0x00F5F5F5, /* white  (bottom right) */
    };

    for (uint32_t q = 0; q < 4; q++) {
        uint32_t px = quad_rgb[q];
        for (uint32_t i = 0; i < (size_t)qw * qh; i++) {
            buf[i] = px;
        }
        struct fb_blit bl;
        bl.data   = buf;
        bl.stride = qw * 4U;
        bl.x      = (int32_t)((q & 1U) * qw);
        bl.y      = (int32_t)((q >> 1) * qh);
        bl.w      = (int32_t)qw;
        bl.h      = (int32_t)qh;
        if (ioctl(fd, FBIO_BLIT, (uint64_t)(uintptr_t)&bl) < 0) {
            dprintf(STDERR_FILENO, "gfx: FBIO_BLIT failed\n");
            munmap(buf, bufsz);
            close(fd);
            return 1;
        }
        struct fb_rect rc;
        rc.x = bl.x;
        rc.y = bl.y;
        rc.w = bl.w;
        rc.h = bl.h;
        if (ioctl(fd, FBIO_FLUSH_RECT, (uint64_t)(uintptr_t)&rc) < 0) {
            dprintf(STDERR_FILENO, "gfx: FBIO_FLUSH_RECT failed\n");
            munmap(buf, bufsz);
            close(fd);
            return 1;
        }
    }

    munmap(buf, bufsz);
    close(fd);
    printf("[gfx] blitted 2x2 quadrants over %ux%u via FBIO_BLIT\n",
           info.width, info.height);
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && (strcmp(argv[1], "--input") == 0 ||
                     strcmp(argv[1], "--input-nb") == 0)) {
        int count = 1;
        if (argc > 2) {
            count = atoi(argv[2]);
            if (count < 1) {
                count = 1;
            }
        }
        return read_input_events(count, argv[1][7] == '-');
    }
    if (argc > 1 && strcmp(argv[1], "--blit") == 0) {
        return blit_quadrants();
    }
    if (argc > 1 && strcmp(argv[1], "--input-storm") == 0) {
        int ms = argc > 2 ? atoi(argv[2]) : 1000;
        if (ms < 1) {
            ms = 1;
        }
        return input_storm(ms);
    }

    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) {
        dprintf(STDERR_FILENO, "gfx: /dev/fb0 not available\n");
        return 1;
    }

    struct fb_info info;
    if (ioctl(fd, FBIO_GET_INFO, (uint64_t)(uintptr_t)&info) < 0) {
        dprintf(STDERR_FILENO, "gfx: FBIO_GET_INFO failed\n");
        close(fd);
        return 1;
    }

    size_t fb_bytes = (size_t)info.width * (size_t)info.height * 4UL;
    uint32_t *fb = (uint32_t *)mmap(NULL, fb_bytes, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS);
    if (fb == MAP_FAILED) {
        dprintf(STDERR_FILENO, "gfx: mmap failed\n");
        close(fd);
        return 1;
    }

    /* Desktop wallpaper gradient */
    for (uint32_t y = 0; y < info.height; y++) {
        uint32_t r = 15U + (y * 30U) / info.height;
        uint32_t g = 23U + (y * 45U) / info.height;
        uint32_t b = 42U + (y * 90U) / info.height;
        uint32_t col = (r << 16) | (g << 8) | b;
        for (uint32_t x = 0; x < info.width; x++) {
            fb[y * info.width + x] = col;
        }
    }

    /* Top taskbar */
    fill_rect(fb, info.width, info.height, 0, 0, info.width, 26, 0x000F172A);
    fill_rect(fb, info.width, info.height, 0, 26, info.width, 2, 0x0038BDF8);

    /* Main window with 3D raycaster viewport */
    draw_window(fb, info.width, info.height, 32, 48, 420, 340, 0x00000000);
    render_raycast(fb, info.width, info.height, 34, 72, 416, 314);

    /* Side status window with color palette swatches */
    draw_window(fb, info.width, info.height, 472, 76, 144, 240, 0x001E293B);
    static const uint32_t swatches[6] = {
        0x00EF4444, 0x00F59E0B, 0x0010B981, 0x003B82F6, 0x00A855F7, 0x00EC4899
    };
    for (uint32_t i = 0; i < 6; i++) {
        fill_rect(fb, info.width, info.height, 486, 112 + i * 32, 116, 22, swatches[i]);
    }

    ssize_t written = write(fd, fb, fb_bytes);
    if (written != (ssize_t)fb_bytes) {
        dprintf(STDERR_FILENO, "gfx: short write (%ld/%lu)\n", written, (uint64_t)fb_bytes);
        munmap(fb, fb_bytes);
        close(fd);
        return 1;
    }

    ioctl(fd, FBIO_FLUSH, 0);
    munmap(fb, fb_bytes);
    close(fd);

    printf("[gfx] rendered %ux%ux%u desktop + 3D raycaster to /dev/fb0\n",
           info.width, info.height, info.bpp);
    return 0;
}
