#include "ulibc.h"
#include "gui.h"
#include <malix/fb.h>
#include <malix/input.h>

/* desktop: the Malix desktop server.  One process owns /dev/fb0 and
 * /dev/input: it paints the wallpaper, the panel, the windows and the
 * cursor into a screen-sized canvas and uploads changed rectangles with
 * FBIO_BLIT / FBIO_FLUSH_RECT.  Clients connect on the unix socket
 * GUI_SOCKET, create a window and draw into its backing store with the
 * gui.h requests; the desktop hands them the keyboard and pointer events
 * of their window.  See README and scripts/test_desktop.py for the
 * observable behaviour; the log lines on stderr are a contract with the
 * test, keep their formats. */

extern const uint8_t font8x16[95][16];

#define PANEL_H   22
#define TITLE_H   20
#define CLOSE_BOX 12

#define MAX_WIN     16
#define MAX_CLIENTS 20
#define MAX_DIRTY   64

#define MENU_BTN_W  46
#define MENU_W      100
#define MENU_ITEMS  4
#define MENU_ITEM_H 18
#define MENU_H      (MENU_ITEMS * MENU_ITEM_H + 8)

/* Theme in 0xRRGGBB; the startup line reports the four main colours */
#define C_PANEL     0x232733u
#define C_WALLPAPER 0x1A2A44u
#define C_FOCUSED   0x2F6FEDu
#define C_UNFOCUSED 0x3A3F4Fu
#define C_BORDER    0x0B0E17u
#define C_TITLETEXT 0xE8EAF0u
#define C_PANELTEXT 0xE8EAF0u
#define C_CLOSE     0xA63A4Eu
#define C_MENUBTN   0x333A4Du
#define C_POPUP     0x2C3140u
#define C_CURSOR    0xFFFFFFu

#define OUTBOX_CAP 512              /* events; 8 KiB, the peer ring's size */

/* A client's request accumulator plus the events it has not taken yet */
struct client {
    int      fd;                     /* socket, -1 when the slot is free */
    int      win;                    /* index in wins[], -1 until WIN_NEW */
    uint32_t have;                   /* bytes held in buf */
    uint8_t  buf[sizeof(struct gui_req) + GUI_TEXT_MAX];
    /* the outbox: a client that stops reading gets its events queued here
     * (the socket is non-blocking) instead of freezing the desktop; when
     * the ring overflows the client is dropped like a disconnect */
    struct gui_event outbox[OUTBOX_CAP];
    uint32_t ob_head;                /* oldest queued event */
    uint32_t ob_count;               /* queued events */
    uint32_t ob_bytes;               /* head-event bytes already sent */
};

struct win {
    int      used;
    int      id;                     /* stable, logged number, 1 upward */
    int      fd;                     /* owning client's socket */
    int      ci;                     /* owning client's slot in clients[] */
    int      ox, oy;                 /* outer rectangle on screen */
    int      cw, ch;                 /* client area size */
    char     title[GUI_TITLE_MAX];
    uint32_t *pix;                   /* client backing store, cw x ch */
    uint64_t close_at;               /* GUI_EV_CLOSE sent; drop at this ms */
};

struct rect { int x, y, w, h; };

static int fbfd = -1;                /* /dev/fb0 */
static int inpf = -1;                /* /dev/input */
static int sfd  = -1;                /* the listening gui socket */
static int verbose;

static uint32_t  sw, sh;             /* screen size in pixels */
static uint32_t *canvas;             /* the whole screen, without the cursor */

static struct client clients[MAX_CLIENTS];
static struct win    wins[MAX_WIN];
static int           zorder[MAX_WIN];/* window indexes, bottom .. top */
static int           nz;
static int           focus = -1;     /* window index with the keyboard */
static int           cascade;        /* placement slot counter */
static int           next_id = 1;

static int drag = -1;                /* window dragged by its title bar */
static int drag_dx, drag_dy;
static int drag_moved;
static int grab = -1;                /* window with the implicit grab */
static uint32_t held_buttons;        /* live button bits, BTN_* */

static int px, py;                   /* pointer position, pixels */
static int ptr_moved;                /* position changed since last flush */
static int cursor_dirty;             /* the cursor needs re-uploading */
static int cur_x, cur_y;             /* last uploaded cursor position */
static int pend_btn_code[8];         /* button presses waiting for SYN */
static int pend_btn_val[8];
static int pend_btn_n;
static int wheel_steps;              /* pending wheel detents, + up / - down */

static int menu_open;
static int menu_x, menu_y;           /* the menu's top-left corner */
static int kb_shift, kb_ctrl, kb_alt, kb_caps;
static int rep_code = -1;            /* held key that auto-repeats */
static uint64_t rep_deadline;
static int last_sec = -1;            /* the second at which the panel's clock was last looked at */
static char last_clock[9] = "........"; /* what it said when it was last drawn */
static int running = 1;

static void drop_client(int ci);

static const char *menu_names[MENU_ITEMS] = { "Terminal", "Files", "Monitor", "Exit" };
static const char *menu_paths[MENU_ITEMS - 1] = { "/bin/gterm", "/bin/gfile", "/bin/gmon" };

/* The software cursor: X black outline, W white fill, . transparent.  The
 * hotspot is the tip, row 0 column 0. */
static const char *cursor_art[] = {
    "X.........",
    "XX........",
    "XWX.......",
    "XWWX......",
    "XWWWX.....",
    "XWWWWX....",
    "XWWWWWX...",
    "XWWWWWWX..",
    "XWWWWWWWX.",
    "XWWWWWWWWX",
    "XWWWWWWWWX",
    "XWWWWXXXXX",
    "XWWX......",
    "XWXX......",
    "XX.X......",
    "X..XX.....",
};
#define CUR_W 11
#define CUR_H 16
static uint32_t cur_buf[CUR_W * CUR_H];

static uint64_t now_ms(void) {
    return (uint64_t)uptime_ms();
}

/* What the panel's clock says, eight characters and their end: the time of
 * day, hh:mm:ss, where the clock of the kernel has been told, which is a
 * year from 2000 on; and until then the uptime, which is all that a machine
 * with no time of its own has to show. */
static void clock_text(char out[9]) {
    unsigned h, m, s;
    struct tm tm;
    gmtime(walltime_ns(), &tm);
    if (tm.tm_year + 1900 >= 2000) {
        h = (unsigned)tm.tm_hour;
        m = (unsigned)tm.tm_min;
        s = (unsigned)tm.tm_sec;
    } else {
        uint64_t up = now_ms() / 1000;
        h = (unsigned)((up / 3600) % 100);
        m = (unsigned)((up / 60) % 60);
        s = (unsigned)(up % 60);
    }
    out[0] = (char)('0' + h / 10);
    out[1] = (char)('0' + h % 10);
    out[2] = ':';
    out[3] = (char)('0' + m / 10);
    out[4] = (char)('0' + m % 10);
    out[5] = ':';
    out[6] = (char)('0' + s / 10);
    out[7] = (char)('0' + s % 10);
    out[8] = 0;
}

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static int64_t imin64(int64_t a, int64_t b) { return a < b ? a : b; }

static int win_w(int wi) { return wins[wi].cw + 2; }
static int win_h(int wi) { return wins[wi].ch + TITLE_H + 2; }
static int win_client_x(int wi) { return wins[wi].ox + 1; }
static int win_client_y(int wi) { return wins[wi].oy + 1 + TITLE_H; }

static void win_close_box(int wi, struct rect *r) {
    r->x = wins[wi].ox + win_w(wi) - CLOSE_BOX - 5;
    r->y = wins[wi].oy + 5;
    r->w = CLOSE_BOX;
    r->h = CLOSE_BOX;
}

static int rects_touch(const struct rect *a, int x, int y, int w, int h) {
    return a->x < x + w && x < a->x + a->w && a->y < y + h && y < a->y + a->h;
}

/* --- Canvas primitives, all clipped to `clip` (screen bounds on top) --- */

static void fill_px(uint32_t *buf, int bw, int bh, int x, int y, int w, int h,
                    uint32_t px_color, const struct rect *clip) {
    int x0 = imax(x, 0), y0 = imax(y, 0);
    int x1 = imin(x + w, bw), y1 = imin(y + h, bh);
    if (clip) {
        x0 = imax(x0, clip->x);
        y0 = imax(y0, clip->y);
        x1 = imin(x1, clip->x + clip->w);
        y1 = imin(y1, clip->y + clip->h);
    }
    for (int ry = y0; ry < y1; ry++) {
        uint32_t *row = buf + (size_t)ry * bw;
        for (int rx = x0; rx < x1; rx++) {
            row[rx] = px_color;
        }
    }
}

static void outline_px(uint32_t *buf, int bw, int bh, int x, int y, int w, int h,
                       uint32_t px_color, const struct rect *clip) {
    fill_px(buf, bw, bh, x, y, w, 1, px_color, clip);
    fill_px(buf, bw, bh, x, y + h - 1, w, 1, px_color, clip);
    fill_px(buf, bw, bh, x, y, 1, h, px_color, clip);
    fill_px(buf, bw, bh, x + w - 1, y, 1, h, px_color, clip);
}

/* Text with a TRANSPARENT background (the caller fills the background
 * first).  Characters outside ASCII 0x20..0x7E are skipped. */
static void text_px(uint32_t *buf, int bw, int bh, int x, int y,
                    const char *s, int n, uint32_t px_color,
                    const struct rect *clip) {
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c > 0x7Eu) {
            continue;
        }
        const uint8_t *glyph = font8x16[c - 0x20];
        for (int ry = 0; ry < 16; ry++) {
            int sy = y + ry;
            if (sy < 0 || sy >= bh) {
                continue;
            }
            if (clip && (sy < clip->y || sy >= clip->y + clip->h)) {
                continue;
            }
            uint8_t bits = glyph[ry];
            for (int rx = 0; rx < 8; rx++) {
                if (!(bits & (0x80u >> rx))) {
                    continue;
                }
                int sx = x + i * 8 + rx;
                if (sx < 0 || sx >= bw) {
                    continue;
                }
                if (clip && (sx < clip->x || sx >= clip->x + clip->w)) {
                    continue;
                }
                buf[(size_t)sy * bw + sx] = px_color;
            }
        }
    }
}

/* --- Dirty rectangles --- */

static struct rect dirty[MAX_DIRTY];
static int ndirty;

static void dirty_add(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)sw) w = (int)sw - x;
    if (y + h > (int)sh) h = (int)sh - y;
    if (w <= 0 || h <= 0) {
        return;
    }
    for (int i = 0; i < ndirty; i++) {
        if (rects_touch(&dirty[i], x, y, w, h)) {
            /* grow the first touching rect to cover both */
            int x1 = imax(dirty[i].x + dirty[i].w, x + w);
            int y1 = imax(dirty[i].y + dirty[i].h, y + h);
            dirty[i].x = imin(dirty[i].x, x);
            dirty[i].y = imin(dirty[i].y, y);
            dirty[i].w = x1 - dirty[i].x;
            dirty[i].h = y1 - dirty[i].y;
            return;
        }
    }
    if (ndirty == MAX_DIRTY) {
        /* full: fold into the first rect, correctness beats tightness */
        int x1 = imax(dirty[0].x + dirty[0].w, x + w);
        int y1 = imax(dirty[0].y + dirty[0].h, y + h);
        dirty[0].x = imin(dirty[0].x, x);
        dirty[0].y = imin(dirty[0].y, y);
        dirty[0].w = x1 - dirty[0].x;
        dirty[0].h = y1 - dirty[0].y;
        return;
    }
    dirty[ndirty].x = x;
    dirty[ndirty].y = y;
    dirty[ndirty].w = w;
    dirty[ndirty].h = h;
    ndirty++;
}

static void dirty_win(int wi) {
    dirty_add(wins[wi].ox, wins[wi].oy, win_w(wi), win_h(wi));
}

static void dirty_win_title(int wi) {
    dirty_add(wins[wi].ox + 1, wins[wi].oy + 1, win_w(wi) - 2, TITLE_H);
}

static void dirty_panel(void) {
    dirty_add(0, 0, (int)sw, PANEL_H);
}

/* --- Painting --- */

static void paint_win(int wi, const struct rect *clip) {
    struct win *w = &wins[wi];
    int ww = win_w(wi), wh = win_h(wi);
    fill_px(canvas, (int)sw, (int)sh, w->ox, w->oy, ww, wh, C_BORDER, clip);
    uint32_t bar = wi == focus ? C_FOCUSED : C_UNFOCUSED;
    fill_px(canvas, (int)sw, (int)sh, w->ox + 1, w->oy + 1, ww - 2, TITLE_H, bar, clip);
    int maxch = (ww - 2 - 5 - CLOSE_BOX - 8) / 8;
    int tl = (int)strlen(w->title);
    if (tl > maxch) {
        tl = imax(maxch, 0);
    }
    text_px(canvas, (int)sw, (int)sh, w->ox + 5, w->oy + 3, w->title, tl,
            C_TITLETEXT, clip);
    struct rect cb;
    win_close_box(wi, &cb);
    fill_px(canvas, (int)sw, (int)sh, cb.x, cb.y, cb.w, cb.h, C_CLOSE, clip);
    outline_px(canvas, (int)sw, (int)sh, cb.x, cb.y, cb.w, cb.h, C_BORDER, clip);
    /* the client's own pixels */
    int cx = win_client_x(wi), cy = win_client_y(wi);
    for (int r = 0; r < w->ch; r++) {
        int sy = cy + r;
        if (sy < clip->y || sy >= clip->y + clip->h) {
            continue;
        }
        int x0 = imax(cx, clip->x);
        int x1 = imin(cx + w->cw, clip->x + clip->w);
        for (int sx = x0; sx < x1; sx++) {
            canvas[(size_t)sy * sw + sx] = w->pix[(size_t)r * w->cw + (sx - cx)];
        }
    }
}

/* Geometry of the k-th of n task buttons; shared with the hit test */
static void task_rect(int k, int n, struct rect *r) {
    int gap = 4;
    int x0 = MENU_BTN_W + gap;
    int x1 = (int)sw - 74;
    int bw = (x1 - x0 - (n - 1) * gap) / n;
    bw = imin(imax(bw, 24), 160);
    r->x = x0 + k * (bw + gap);
    r->y = 2;
    r->w = bw;
    r->h = PANEL_H - 4;
}

/* Live windows in creation order (by id); fills order[], returns the count */
static int panel_list(int *order) {
    int n = 0;
    for (int i = 0; i < MAX_WIN; i++) {
        if (wins[i].used) {
            order[n++] = i;
        }
    }
    /* insertion sort by id so the panel never reshuffles */
    for (int a = 1; a < n; a++) {
        int v = order[a];
        int b = a - 1;
        while (b >= 0 && wins[order[b]].id > wins[v].id) {
            order[b + 1] = order[b];
            b--;
        }
        order[b + 1] = v;
    }
    return n;
}

static void paint_panel(const struct rect *clip) {
    fill_px(canvas, (int)sw, (int)sh, 0, 0, (int)sw, PANEL_H, C_PANEL, clip);
    fill_px(canvas, (int)sw, (int)sh, 0, 2, MENU_BTN_W, PANEL_H - 4,
            C_MENUBTN, clip);
    text_px(canvas, (int)sw, (int)sh, 7, 3, "Menu", 4, C_PANELTEXT, clip);
    int order[MAX_WIN];
    int n = panel_list(order);
    for (int k = 0; k < n; k++) {
        struct rect r;
        task_rect(k, n, &r);
        uint32_t col = (order[k] == focus) ? C_FOCUSED : C_UNFOCUSED;
        fill_px(canvas, (int)sw, (int)sh, r.x, r.y, r.w, r.h, col, clip);
        int maxch = (r.w - 6) / 8;
        const char *t = wins[order[k]].title;
        int tl = (int)strlen(t);
        if (tl > maxch) {
            tl = imax(maxch, 0);
        }
        text_px(canvas, (int)sw, (int)sh, r.x + 3, 3, t, tl, C_PANELTEXT, clip);
    }
    /* the clock of the panel: the time of day, or the uptime where the clock
     * was never told */
    char ub[9];
    clock_text(ub);
    text_px(canvas, (int)sw, (int)sh, (int)sw - 72, 3, ub, 8, C_PANELTEXT, clip);
}

static void menu_rect(struct rect *r) {
    r->x = menu_x;
    r->y = menu_y;
    r->w = MENU_W;
    r->h = MENU_H;
}

/* Mark the menu's place for repainting: also what clears it once closed,
 * since its corner stays where the menu was */
static void menu_dirty(void) {
    struct rect r;
    menu_rect(&r);
    dirty_add(r.x, r.y, r.w, r.h);
}

/* Bring the menu up with its corner at (x, y), kept on the screen.  From
 * the Menu button that is right below the panel; the right mouse button
 * puts it where the pointer is, wherever the menu was before. */
static void menu_open_at(int x, int y) {
    if (menu_open) {
        menu_dirty(); /* clear it where it was */
    }
    menu_x = imin(imax(x, 0), (int)sw - MENU_W);
    menu_y = imin(imax(y, 0), (int)sh - MENU_H);
    menu_open = 1;
    menu_dirty();
    dprintf(STDERR_FILENO, "[desktop] menu open at (%d,%d)\n", menu_x, menu_y);
}

static int menu_hit(int x, int y) {
    struct rect r;
    menu_rect(&r);
    return menu_open && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void menu_entry_rect(int i, struct rect *r) {
    r->x = menu_x + 4;
    r->y = menu_y + 4 + i * MENU_ITEM_H;
    r->w = MENU_W - 8;
    r->h = 16;
}

static void paint_menu(const struct rect *clip) {
    fill_px(canvas, (int)sw, (int)sh, menu_x, menu_y, MENU_W, MENU_H, C_POPUP, clip);
    outline_px(canvas, (int)sw, (int)sh, menu_x, menu_y, MENU_W, MENU_H, C_BORDER, clip);
    for (int i = 0; i < MENU_ITEMS; i++) {
        struct rect r;
        menu_entry_rect(i, &r);
        text_px(canvas, (int)sw, (int)sh, r.x + 4, r.y, menu_names[i],
                (int)strlen(menu_names[i]), C_PANELTEXT, clip);
    }
}

/* Repaint one region of the canvas: wallpaper, windows bottom-up, panel,
 * then the open menu on top */
static void repaint_region(const struct rect *clip) {
    fill_px(canvas, (int)sw, (int)sh, 0, 0, (int)sw, (int)sh, C_WALLPAPER, clip);
    for (int k = 0; k < nz; k++) {
        int wi = zorder[k];
        if (rects_touch(clip, wins[wi].ox, wins[wi].oy, win_w(wi), win_h(wi))) {
            paint_win(wi, clip);
        }
    }
    if (clip->y < PANEL_H) {
        paint_panel(clip);
    }
    if (menu_open) {
        struct rect mr;
        menu_rect(&mr);
        if (rects_touch(clip, mr.x, mr.y, mr.w, mr.h)) {
            paint_menu(clip);
        }
    }
}

/* --- Framebuffer upload --- */

/* Upload a canvas rectangle and show it */
static void fb_show(int x, int y, int w, int h) {
    if (w <= 0 || h <= 0) {
        return;
    }
    struct fb_blit b;
    b.data   = canvas + (size_t)y * sw + x;
    b.stride = sw * 4u;
    b.x = x;
    b.y = y;
    b.w = w;
    b.h = h;
    ioctl(fbfd, FBIO_BLIT, (uint64_t)(uintptr_t)&b);
    struct fb_rect fr;
    fr.x = x;
    fr.y = y;
    fr.w = w;
    fr.h = h;
    ioctl(fbfd, FBIO_FLUSH_RECT, (uint64_t)(uintptr_t)&fr);
}

/* Composite the cursor over the canvas pixels into cur_buf */
static void cursor_compose(int *vw, int *vh) {
    int w = CUR_W, h = CUR_H;
    if (cur_x + w > (int)sw) w = (int)sw - cur_x;
    if (cur_y + h > (int)sh) h = (int)sh - cur_y;
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    for (int r = 0; r < h; r++) {
        const char *art = cursor_art[r];
        for (int c = 0; c < w; c++) {
            cur_buf[r * CUR_W + c] = art[c] == 'X' ? 0x000000u : C_CURSOR;
        }
    }
    *vw = w;
    *vh = h;
}

static void cursor_upload(void) {
    int vw, vh;
    cursor_compose(&vw, &vh);
    if (vw <= 0 || vh <= 0) {
        return;
    }
    struct fb_blit b;
    b.data   = cur_buf;
    b.stride = CUR_W * 4u;
    b.x = cur_x;
    b.y = cur_y;
    b.w = vw;
    b.h = vh;
    ioctl(fbfd, FBIO_BLIT, (uint64_t)(uintptr_t)&b);
    struct fb_rect fr;
    fr.x = cur_x;
    fr.y = cur_y;
    fr.w = vw;
    fr.h = vh;
    ioctl(fbfd, FBIO_FLUSH_RECT, (uint64_t)(uintptr_t)&fr);
}

/* Repaint and upload everything dirty; keep the cursor on top of it all */
static void flush_dirty(void) {
    int touched = 0;
    for (int i = 0; i < ndirty; i++) {
        struct rect *r = &dirty[i];
        if (r->w <= 0 || r->h <= 0) {
            continue;
        }
        repaint_region(r);
        fb_show(r->x, r->y, r->w, r->h);
        if (rects_touch(r, cur_x, cur_y, CUR_W, CUR_H)) {
            touched = 1;
        }
    }
    ndirty = 0;
    if (cursor_dirty) {
        /* restore the canvas under the old cursor, then draw the new one */
        int ox = cur_x, oy = cur_y;
        int w = imin(CUR_W, (int)sw - ox);
        int h = imin(CUR_H, (int)sh - oy);
        if (w > 0 && h > 0) {
            fb_show(ox, oy, w, h);
        }
        cur_x = px;
        cur_y = py;
        cursor_upload();
        cursor_dirty = 0;
    } else if (touched) {
        cursor_upload();
    }
}

/* --- Windows --- */

static void drop_client(int ci);

/* Queue one event; a MOUSE/BUTTON/WHEEL supersedes an unconsumed MOUSE
 * (a stalled client needs no stale positions), an overflow drops it */
static void outbox_push(int ci, const struct gui_event *ev) {
    struct client *c = &clients[ci];
    if (c->ob_count > 0 &&
        (ev->type == GUI_EV_MOUSE || ev->type == GUI_EV_BUTTON ||
         ev->type == GUI_EV_WHEEL)) {
        struct gui_event *last =
            &c->outbox[(c->ob_head + c->ob_count - 1) % OUTBOX_CAP];
        if (last->type == GUI_EV_MOUSE) {
            *last = *ev;
            return;
        }
    }
    if (c->ob_count == OUTBOX_CAP) {
        int wi = c->win;
        if (wi >= 0 && wins[wi].used) {
            dprintf(STDERR_FILENO, "[desktop] drop %d '%s' stalled\n",
                    wins[wi].id, wins[wi].title);
        } else {
            dprintf(STDERR_FILENO, "[desktop] drop stalled\n");
        }
        drop_client(ci);
        return;
    }
    c->outbox[(c->ob_head + c->ob_count) % OUTBOX_CAP] = *ev;
    c->ob_count++;
}

/* Write from the outbox while the peer's ring takes more; a partial send
 * keeps the unsent tail of the head event queued in front of the rest */
static void outbox_flush(int ci) {
    struct client *c = &clients[ci];
    while (c->fd >= 0 && c->ob_count > 0) {
        const uint8_t *p = (const uint8_t *)&c->outbox[c->ob_head] + c->ob_bytes;
        size_t len = sizeof(struct gui_event) - c->ob_bytes;
        ssize_t n = send(c->fd, p, len);
        if (n == (ssize_t)len) {
            c->ob_bytes = 0;
            c->ob_head = (c->ob_head + 1) % OUTBOX_CAP;
            c->ob_count--;
        } else if (n < 0 && n != -EAGAIN) {
            drop_client(ci);         /* -EPIPE: the client is gone */
            return;
        } else if (n > 0) {
            c->ob_bytes += (uint32_t)n;
        } else {
            return;                  /* the peer's ring is full again */
        }
    }
}

/* The only way an event reaches a client: straight to the socket, or
 * lined up in the outbox behind the unsent tail when the peer is slow */
static void client_send(int ci, const struct gui_event *ev) {
    struct client *c = &clients[ci];
    if (c->fd < 0) {
        return;
    }
    if (c->ob_count > 0) {
        outbox_push(ci, ev);
        return;
    }
    ssize_t n = send(c->fd, ev, sizeof(*ev));
    if (n == (ssize_t)sizeof(*ev)) {
        return;
    }
    if (n < 0 && n != -EAGAIN) {
        drop_client(ci);             /* -EPIPE: the client is gone */
        return;
    }
    c->ob_bytes = n > 0 ? (uint32_t)n : 0;
    outbox_push(ci, ev);
}

static void win_event(int wi, uint32_t type, int32_t a, int32_t b) {
    struct gui_event ev;
    ev.type = type;
    ev.a = a;
    ev.b = b;
    ev.c = 0;
    if (wi < 0 || wi >= MAX_WIN || !wins[wi].used || wins[wi].fd < 0) {
        return;
    }
    client_send(wins[wi].ci, &ev);
}

static void focus_set(int wi) {
    if (wi == focus) {
        return;
    }
    if (focus >= 0 && wins[focus].used && wins[focus].fd >= 0) {
        win_event(focus, GUI_EV_FOCUS, 0, 0);
        dirty_win_title(focus);
    }
    focus = wi;
    if (wi >= 0) {
        if (wins[wi].fd >= 0) {
            win_event(wi, GUI_EV_FOCUS, 1, 0);
        }
        dirty_win_title(wi);
        dprintf(STDERR_FILENO, "[desktop] focus %d '%s'\n", wins[wi].id, wins[wi].title);
    }
    dirty_panel();
}

static void raise_win(int wi) {
    int k = 0;
    while (k < nz && zorder[k] != wi) {
        k++;
    }
    if (k >= nz) {
        return;
    }
    for (int j = k; j < nz - 1; j++) {
        zorder[j] = zorder[j + 1];
    }
    zorder[nz - 1] = wi;
    dirty_win(wi);
}

static void remove_window(int wi, int logit) {
    struct win *w = &wins[wi];
    if (!w->used) {
        return;
    }
    if (logit) {
        dprintf(STDERR_FILENO, "[desktop] window %d '%s' closed\n", w->id, w->title);
    }
    dirty_win(wi);
    dirty_panel();
    int k = 0;
    while (k < nz && zorder[k] != wi) {
        k++;
    }
    if (k < nz) {
        for (int j = k; j < nz - 1; j++) {
            zorder[j] = zorder[j + 1];
        }
        nz--;
    }
    if (focus == wi) {
        focus = -1;
    }
    if (grab == wi) {
        grab = -1;
        held_buttons = 0;
    }
    if (drag == wi) {
        drag = -1;
    }
    if (w->pix) {
        munmap(w->pix, (size_t)w->cw * (size_t)w->ch * 4u);
        w->pix = NULL;
    }
    w->used = 0;
    w->fd = -1;
    w->close_at = 0;
}

/* Cascade placement: the first window at (24, 34), each next one 24 px
 * further right and down, wrapping back before it leaves the screen */
static void place_window(struct win *w) {
    int ww = w->cw + 2, wh = w->ch + TITLE_H + 2;
    int k = cascade;
    int x = 24 + 24 * k, y = 34 + 24 * k;
    if (x + ww > (int)sw || y + wh > (int)sh) {
        k = 0;
        x = 24;
        y = 34;
    }
    cascade = (k + 1) % 40;
    if (x + ww > (int)sw) {
        x = 0;
    }
    if (y + wh > (int)sh) {
        y = PANEL_H;
    }
    w->ox = x;
    w->oy = imax(y, PANEL_H);
}

/* --- Client requests --- */

static void req_err(int ci, int32_t err) {
    struct gui_event ev;
    ev.type = GUI_EV_ERR;
    ev.a = err;
    ev.b = 0;
    ev.c = 0;
    int fd = clients[ci].fd;
    if (fd >= 0) {
        send(fd, &ev, sizeof(ev));
    }
    drop_client(ci);
}

static void client_fill(int ci, const struct gui_req *r) {
    struct win *w = &wins[clients[ci].win];
    if (r->c < 0 || r->d < 0) {
        return;
    }
    /* 64-bit intermediates: a hostile client can send huge coordinates */
    int64_t fx1 = (int64_t)r->a + r->c;
    int64_t fy1 = (int64_t)r->b + r->d;
    int x0 = imax(r->a, 0), y0 = imax(r->b, 0);
    int x1 = (int)imin64(fx1, w->cw), y1 = (int)imin64(fy1, w->ch);
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    uint32_t col = r->color;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = w->pix + (size_t)y * w->cw;
        for (int x = x0; x < x1; x++) {
            row[x] = col;
        }
    }
    dirty_add(win_client_x(clients[ci].win) + x0, win_client_y(clients[ci].win) + y0,
              x1 - x0, y1 - y0);
}

static void client_text(int ci, const struct gui_req *r, const uint8_t *payload) {
    struct win *w = &wins[clients[ci].win];
    int n = (int)r->len;
    if (n <= 0) {
        return;
    }
    /* transparent background; characters outside 0x20..0x7E are skipped */
    text_px(w->pix, w->cw, w->ch, r->a, r->b, (const char *)payload, n,
            r->color, NULL);
    int x0 = imax(r->a, 0);
    int y0 = imax(r->b, 0);
    int x1 = (int)imin64((int64_t)r->a + (int64_t)n * 8, w->cw);
    int y1 = (int)imin64((int64_t)r->b + 16, w->ch);
    if (x1 > x0 && y1 > y0) {
        dirty_add(win_client_x(clients[ci].win) + x0, win_client_y(clients[ci].win) + y0,
                  x1 - x0, y1 - y0);
    }
}

/* One parsed request from a client; may drop the client */
static void handle_request(int ci, const struct gui_req *r, const uint8_t *payload) {
    struct client *c = &clients[ci];
    switch (r->op) {
    case GUI_WIN_NEW: {
        if (c->win >= 0 || r->a < 1 || r->b < 1) {
            req_err(ci, EINVAL);
            return;
        }
        int nwin = 0;
        for (int i = 0; i < MAX_WIN; i++) {
            if (wins[i].used) {
                nwin++;
            }
        }
        if (nwin >= MAX_WIN) {
            req_err(ci, ENOMEM);
            return;
        }
        int cw = r->a, ch = r->b;
        /* windows must fit the screen; larger requests are clamped */
        if (cw > (int)sw - 2) {
            cw = (int)sw - 2;
        }
        if (ch > (int)sh - PANEL_H - TITLE_H - 2) {
            ch = (int)sh - PANEL_H - TITLE_H - 2;
        }
        uint32_t *pix = mmap(NULL, (size_t)cw * (size_t)ch * 4u,
                             PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS);
        if (pix == MAP_FAILED) {
            req_err(ci, ENOMEM);
            return;
        }
        memset(pix, 0, (size_t)cw * (size_t)ch * 4u);
        int wi = 0;
        while (wi < MAX_WIN && wins[wi].used) {
            wi++;
        }
        struct win *w = &wins[wi];
        memset(w, 0, sizeof(*w));
        w->used = 1;
        w->id = next_id++;
        w->fd = c->fd;
        w->ci = ci;
        w->cw = cw;
        w->ch = ch;
        w->pix = pix;
        uint32_t tl = r->len < GUI_TITLE_MAX ? r->len : GUI_TITLE_MAX - 1;
        memcpy(w->title, payload, tl);
        w->title[tl] = 0;
        place_window(w);
        zorder[nz++] = wi;
        c->win = wi;
        dprintf(STDERR_FILENO, "[desktop] window %d '%s' at (%d,%d) %dx%d\n",
                w->id, w->title, w->ox, w->oy, win_w(wi), win_h(wi));
        dirty_win(wi);
        dirty_panel();
        if (focus < 0) {
            focus_set(wi);
        }
        break;
    }
    case GUI_WIN_TITLE: {
        if (c->win < 0) {
            return;
        }
        struct win *w = &wins[c->win];
        uint32_t tl = r->len < GUI_TITLE_MAX ? r->len : GUI_TITLE_MAX - 1;
        memcpy(w->title, payload, tl);
        w->title[tl] = 0;
        dirty_win_title(c->win);
        dirty_panel();
        break;
    }
    case GUI_WIN_CLOSE: {
        /* the client is done with its window; the connection ends too */
        int wi = c->win;
        c->win = -1;
        if (wi >= 0) {
            remove_window(wi, 1);
        }
        drop_client(ci);
        break;
    }
    case GUI_FILL:
        if (c->win >= 0) {
            client_fill(ci, r);
        }
        break;
    case GUI_TEXT:
        if (c->win >= 0) {
            client_text(ci, r, payload);
        }
        break;
    default:
        break; /* unknown op: ignore */
    }
}

/* Parse the accumulator of one client: a gui_req record, then its payload */
static void parse_client(int ci) {
    struct client *c = &clients[ci];
    while (c->fd >= 0) {
        if (c->have < sizeof(struct gui_req)) {
            return;
        }
        struct gui_req r;
        memcpy(&r, c->buf, sizeof(r));
        if (r.len > GUI_TEXT_MAX) {
            drop_client(ci); /* malformed stream */
            return;
        }
        size_t total = sizeof(r) + r.len;
        if (c->have < total) {
            return;
        }
        handle_request(ci, &r, c->buf + sizeof(r));
        if (c->fd < 0) {
            return; /* the request dropped us */
        }
        c->have -= (uint32_t)total;
        if (c->have > 0) {
            memmove(c->buf, c->buf + total, c->have);
        }
    }
}

static void drop_client(int ci) {
    struct client *c = &clients[ci];
    if (c->fd >= 0) {
        close(c->fd);
    }
    c->fd = -1;
    if (c->win >= 0) {
        int wi = c->win;
        c->win = -1;
        remove_window(wi, 1); /* a client that disconnects loses its window */
    }
    c->have = 0;
    c->ob_head = 0;
    c->ob_count = 0;
    c->ob_bytes = 0;
}

static void accept_new_client(void) {
    int fd = accept(sfd, NULL, NULL);
    if (fd < 0) {
        return; /* -EAGAIN: a stale readiness, nothing to accept */
    }
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd < 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        close(fd); /* too many clients */
        return;
    }
    clients[slot].fd = fd;
    /* non-blocking: a client that stops reading must not freeze the whole
     * desktop; its events queue in the outbox (and it is dropped on
     * overflow) instead of a send sleeping in the kernel */
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0) {
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    clients[slot].win = -1;
    clients[slot].have = 0;
    clients[slot].ob_head = 0;
    clients[slot].ob_count = 0;
    clients[slot].ob_bytes = 0;
}

/* --- Keyboard --- */

static int is_modifier(uint16_t code) {
    return code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT ||
           code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL ||
           code == KEY_LEFTALT || code == KEY_RIGHTALT ||
           code == KEY_CAPSLOCK || code == KEY_LEFTMETA || code == KEY_RIGHTMETA;
}

/* The character a key types under the current modifiers (US layout),
 * or -1 when it types nothing.  Linux key codes are NOT contiguous for
 * the letters (Q..P = 16..25, A..L = 30..38, Z..M = 44..50, with the
 * punctuation row in between), so every key is matched by name. */
static int key_char(uint16_t code) {
    int c = -1;
    switch (code) {
    /* the letters, top row down */
    case KEY_Q: c = 'q'; break;
    case KEY_W: c = 'w'; break;
    case KEY_E: c = 'e'; break;
    case KEY_R: c = 'r'; break;
    case KEY_T: c = 't'; break;
    case KEY_Y: c = 'y'; break;
    case KEY_U: c = 'u'; break;
    case KEY_I: c = 'i'; break;
    case KEY_O: c = 'o'; break;
    case KEY_P: c = 'p'; break;
    case KEY_A: c = 'a'; break;
    case KEY_S: c = 's'; break;
    case KEY_D: c = 'd'; break;
    case KEY_F: c = 'f'; break;
    case KEY_G: c = 'g'; break;
    case KEY_H: c = 'h'; break;
    case KEY_J: c = 'j'; break;
    case KEY_K: c = 'k'; break;
    case KEY_L: c = 'l'; break;
    case KEY_Z: c = 'z'; break;
    case KEY_X: c = 'x'; break;
    case KEY_C: c = 'c'; break;
    case KEY_V: c = 'v'; break;
    case KEY_B: c = 'b'; break;
    case KEY_N: c = 'n'; break;
    case KEY_M: c = 'm'; break;
    }
    if (c >= 0) {
        /* Shift and Caps Lock flip the case (but not together), Ctrl
         * combos are the control characters: Ctrl+C = 3, D = 4, Z = 26 */
        if (kb_shift != kb_caps) {
            c -= 32;
        }
        if (kb_ctrl) {
            c &= 0x1F;
        }
        return c;
    }
    if (code >= KEY_1 && code <= KEY_0) {
        /* the digits 1..0, shifted: !@#$%^&*() */
        static const char dshift[10] = { ')', '!', '@', '#', '$', '%', '^', '&', '*', '(' };
        int d = (code == KEY_0) ? 0 : (code - KEY_1 + 1);
        c = kb_shift ? dshift[d] : '0' + d;
    } else {
        switch (code) {
        case KEY_MINUS:      c = kb_shift ? '_' : '-';  break;
        case KEY_EQUAL:      c = kb_shift ? '+' : '=';  break;
        case KEY_LEFTBRACE:  c = kb_shift ? '{' : '[';  break;
        case KEY_RIGHTBRACE: c = kb_shift ? '}' : ']';  break;
        case KEY_BACKSLASH:  c = kb_shift ? '|' : 92;   break;
        case KEY_SEMICOLON:  c = kb_shift ? ':' : ';';  break;
        case KEY_APOSTROPHE: c = kb_shift ? '"' : '\''; break;
        case KEY_GRAVE:      c = kb_shift ? '~' : '`';  break;
        case KEY_COMMA:      c = kb_shift ? '<' : ',';  break;
        case KEY_DOT:        c = kb_shift ? '>' : '.';  break;
        case KEY_SLASH:      c = kb_shift ? '?' : '/';  break;
        case KEY_SPACE:      c = ' ';                   break;
        case KEY_ESC:        c = 27;                    break;
        case KEY_ENTER:
        case KEY_KPENTER:    c = 13;                    break;
        case KEY_TAB:        c = 9;                     break;
        case KEY_BACKSPACE:  c = 8;                     break;
        case KEY_KP7:        c = '7';                   break;
        case KEY_KP8:        c = '8';                   break;
        case KEY_KP9:        c = '9';                   break;
        case KEY_KPMINUS:    c = '-';                   break;
        case KEY_KP4:        c = '4';                   break;
        case KEY_KP5:        c = '5';                   break;
        case KEY_KP6:        c = '6';                   break;
        case KEY_KPPLUS:     c = '+';                   break;
        case KEY_KP1:        c = '1';                   break;
        case KEY_KP2:        c = '2';                   break;
        case KEY_KP3:        c = '3';                   break;
        case KEY_KP0:        c = '0';                   break;
        case KEY_KPDOT:      c = '.';                   break;
        case KEY_KPASTERISK: c = '*';                   break;
        default:             c = -1;                    break;
        }
        if (kb_ctrl && c >= 0x20 && c <= 0x7E) {
            c &= 0x1F;
        }
    }
    return c;
}

static void handle_key(uint16_t code, int val) {
    /* track the modifiers first: they colour both this key and later ones
     * (count presses and releases only; a repeat must not pile up) */
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
        kb_shift += val == 1 ? 1 : (val == 0 ? -1 : 0);
        if (kb_shift < 0) {
            kb_shift = 0;
        }
    } else if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL) {
        kb_ctrl += val == 1 ? 1 : (val == 0 ? -1 : 0);
        if (kb_ctrl < 0) {
            kb_ctrl = 0;
        }
    } else if (code == KEY_LEFTALT || code == KEY_RIGHTALT) {
        kb_alt += val == 1 ? 1 : (val == 0 ? -1 : 0);
        if (kb_alt < 0) {
            kb_alt = 0;
        }
    } else if (code == KEY_CAPSLOCK && val == 1) {
        kb_caps = !kb_caps;
    }

    if (verbose) {
        dprintf(STDERR_FILENO, "[desktop] key %d %s\n", (int)code,
                val == 0 ? "up" : (val == 1 ? "down" : "repeat"));
    }

    if (code == KEY_BACKSPACE && val == 1 && kb_ctrl && kb_alt) {
        running = 0;
        return;
    }

    if (menu_open) {
        if (code == KEY_ESC && val == 1) {
            menu_open = 0;
            menu_dirty();
            dprintf(STDERR_FILENO, "[desktop] menu close\n");
        }
        return;
    }

    int wi = focus;
    if (wi < 0 || !wins[wi].used || wins[wi].fd < 0) {
        if (val == 0 && rep_code == (int)code) {
            rep_code = -1;
        }
        return; /* keys fall on the floor without a focused window */
    }

    win_event(wi, GUI_EV_KEY, (int32_t)code, (int32_t)val);

    if (val == 0) {
        if (rep_code == (int)code) {
            rep_code = -1;
        }
        return;
    }

    int c = key_char(code);
    if (c >= 0) {
        if (verbose) {
            dprintf(STDERR_FILENO, "[desktop] char %d\n", c);
        }
        win_event(wi, GUI_EV_CHAR, c, 0);
    }
    if (val == 1 && !is_modifier(code)) {
        rep_code = code;
        rep_deadline = now_ms() + 500;
    }
}

/* --- Pointer --- */

static void on_abs(uint16_t code, uint32_t value) {
    /* devices are normalised to 0..32767; scale to pixels */
    int v = value > 32767u ? 32767 : (int)value;
    if (code == ABS_X) {
        int nx = v * ((int)sw - 1) / 32767;
        if (nx != px) {
            px = nx;
            ptr_moved = 1;
        }
    } else {
        int ny = v * ((int)sh - 1) / 32767;
        if (ny != py) {
            py = ny;
            ptr_moved = 1;
        }
    }
}

static void on_rel(uint16_t code, int32_t value) {
    if (code == REL_X) {
        int nx = px + value;
        if (nx < 0) nx = 0;
        if (nx > (int)sw - 1) nx = (int)sw - 1;
        if (nx != px) {
            px = nx;
            ptr_moved = 1;
        }
    } else if (code == REL_Y) {
        int ny = py + value;
        if (ny < 0) ny = 0;
        if (ny > (int)sh - 1) ny = (int)sh - 1;
        if (ny != py) {
            py = ny;
            ptr_moved = 1;
        }
    } else if (code == REL_WHEEL) {
        wheel_steps += value > 0 ? 1 : -1;
    }
}

static int win_at(int x, int y) {
    if (y < PANEL_H) {
        return -1;
    }
    for (int k = nz - 1; k >= 0; k--) {
        int wi = zorder[k];
        if (x >= wins[wi].ox && x < wins[wi].ox + win_w(wi) &&
            y >= wins[wi].oy && y < wins[wi].oy + win_h(wi)) {
            return wi;
        }
    }
    return -1;
}

static void send_mouse(int wi) {
    win_event(wi, GUI_EV_MOUSE, px - win_client_x(wi), py - win_client_y(wi));
}

static void drag_step(void) {
    struct win *w = &wins[drag];
    int nx = px - drag_dx, ny = py - drag_dy;
    if (nx < 0) nx = 0;
    if (nx + win_w(drag) > (int)sw) nx = (int)sw - win_w(drag);
    if (ny < PANEL_H) ny = PANEL_H;
    if (ny + win_h(drag) > (int)sh) ny = (int)sh - win_h(drag);
    if (nx == w->ox && ny == w->oy) {
        return;
    }
    dirty_win(drag);
    w->ox = nx;
    w->oy = ny;
    dirty_win(drag);
    drag_moved = 1;
}

static void launch_program(const char *name);

static void menu_choose(int idx) {
    menu_open = 0;
    menu_dirty();
    if (idx == MENU_ITEMS - 1) {
        dprintf(STDERR_FILENO, "[desktop] menu close 'Exit'\n");
        running = 0;
        return;
    }
    dprintf(STDERR_FILENO, "[desktop] menu close '%s'\n", menu_names[idx]);
    launch_program(menu_paths[idx]);
}

/* A click while the menu is open: choose the entry under the pointer or
 * just close the menu; the click is consumed either way */
static void menu_click(int x, int y) {
    for (int i = 0; i < MENU_ITEMS; i++) {
        struct rect r;
        menu_entry_rect(i, &r);
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) {
            menu_choose(i);
            return;
        }
    }
    menu_open = 0;
    menu_dirty();
    dprintf(STDERR_FILENO, "[desktop] menu close\n");
}

/* Click on the panel: the Menu button or a task button */
static void panel_click(int x, int y) {
    if (x < MENU_BTN_W) {
        menu_open_at(0, PANEL_H);
        return;
    }
    int order[MAX_WIN];
    int n = panel_list(order);
    for (int k = 0; k < n; k++) {
        struct rect r;
        task_rect(k, n, &r);
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) {
            raise_win(order[k]);
            focus_set(order[k]);
            return;
        }
    }
}

static void handle_button(uint16_t code, int val) {
    int btn = (code == BTN_LEFT) ? 1 : (code == BTN_MIDDLE) ? 2 : 3;
    if (verbose) {
        dprintf(STDERR_FILENO, "[desktop] button %d %s\n", btn, val ? "down" : "up");
    }
    if (val) {
        held_buttons |= 1u << (btn - 1);
    } else {
        held_buttons &= ~(1u << (btn - 1));
    }

    if (val) {
        /* press */
        if (drag >= 0) {
            return; /* one desktop interaction at a time */
        }
        if (grab >= 0) {
            /* a client holds the pointer until every button is up again: one
             * more pressed meanwhile is the client's as well */
            send_mouse(grab);
            win_event(grab, GUI_EV_BUTTON, btn, 1);
            return;
        }
        if (btn == 3 && (menu_hit(px, py) || (py >= PANEL_H && win_at(px, py) < 0))) {
            /* The right button on the wallpaper - or on the menu it brought
             * up - puts the menu at the pointer */
            menu_open_at(px, py);
            return;
        }
        if (menu_open) {
            menu_click(px, py);
            return;
        }
        if (py < PANEL_H) {
            panel_click(px, py);
            return;
        }
        int wi = win_at(px, py);
        if (wi < 0) {
            return; /* click on the wallpaper */
        }
        raise_win(wi);
        focus_set(wi);
        if (btn == 3) {
            /* On a window the right button is the app's, now that the window
             * has the focus; the desktop itself moves and closes windows
             * with the left button only */
            grab = wi;
            send_mouse(wi);
            win_event(wi, GUI_EV_BUTTON, btn, 1);
            return;
        }
        struct rect cb;
        win_close_box(wi, &cb);
        if (px >= cb.x && px < cb.x + cb.w && py >= cb.y && py < cb.y + cb.h) {
            /* ask the client to exit; drop it in two seconds if it stays */
            win_event(wi, GUI_EV_CLOSE, 0, 0);
            wins[wi].close_at = now_ms() + 2000;
            return;
        }
        if (py < win_client_y(wi)) {
            /* title bar or border: start a drag */
            drag = wi;
            drag_dx = px - wins[wi].ox;
            drag_dy = py - wins[wi].oy;
            drag_moved = 0;
            return;
        }
        /* client area: implicit grab until all buttons are up */
        grab = wi;
        send_mouse(wi);
        win_event(wi, GUI_EV_BUTTON, btn, 1);
        return;
    }

    /* release */
    if (grab >= 0) {
        send_mouse(grab);
        win_event(grab, GUI_EV_BUTTON, btn, 0);
        if (held_buttons == 0) {
            grab = -1;
        }
        return;
    }
    if (drag >= 0) {
        if (drag_moved) {
            dprintf(STDERR_FILENO, "[desktop] window %d '%s' moved to (%d,%d)\n",
                    wins[drag].id, wins[drag].title, wins[drag].ox, wins[drag].oy);
        }
        drag = -1;
        return;
    }
}

/* Dispatch everything the input device queued since SYN_REPORT */
static void pointer_flush(void) {
    if (ptr_moved) {
        ptr_moved = 0;
        cursor_dirty = 1;
        if (verbose) {
            dprintf(STDERR_FILENO, "[desktop] pointer %d,%d\n", px, py);
        }
        if (drag >= 0) {
            drag_step();
        } else if (grab >= 0) {
            send_mouse(grab);
        } else {
            int wi = win_at(px, py);
            if (wi >= 0) {
                send_mouse(wi);
            }
        }
    }
    while (pend_btn_n > 0) {
        uint16_t code = (uint16_t)pend_btn_code[0];
        int val = pend_btn_val[0];
        pend_btn_n--;
        for (int i = 0; i < pend_btn_n; i++) {
            pend_btn_code[i] = pend_btn_code[i + 1];
            pend_btn_val[i] = pend_btn_val[i + 1];
        }
        handle_button(code, val);
    }
    if (wheel_steps != 0) {
        /* the wheel follows the pointer, grab or not */
        int a = wheel_steps > 0 ? 1 : -1;
        wheel_steps = 0;
        int wi = win_at(px, py);
        if (wi >= 0) {
            win_event(wi, GUI_EV_WHEEL, a, 0);
        }
    }
}

static void handle_input_record(const struct input_event *ev) {
    if (ev->type == EV_KEY) {
        if (ev->code == BTN_LEFT || ev->code == BTN_MIDDLE || ev->code == BTN_RIGHT) {
            if (pend_btn_n < 8) {
                pend_btn_code[pend_btn_n] = ev->code;
                pend_btn_val[pend_btn_n] = (int)ev->value;
                pend_btn_n++;
            }
            return; /* dispatched together with the position at SYN_REPORT */
        }
        handle_key(ev->code, (int)ev->value);
        return;
    }
    if (ev->type == EV_ABS && (ev->code == ABS_X || ev->code == ABS_Y)) {
        on_abs(ev->code, ev->value);
        return;
    }
    if (ev->type == EV_REL) {
        if (ev->code == REL_X || ev->code == REL_Y || ev->code == REL_WHEEL) {
            on_rel(ev->code, (int32_t)ev->value);
        }
        return;
    }
    if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
        pointer_flush();
    }
}

/* --- Programs --- */

/* fork+exec /bin/<name>; the child keeps only the standard descriptors */
static void launch_program(const char *name) {
    char path[64];
    if (name[0] == '/') {
        strncpy(path, name, sizeof(path) - 1);
        path[sizeof(path) - 1] = 0;
    } else {
        strcpy(path, "/bin/");
        if (strlen(path) + strlen(name) < sizeof(path)) {
            strcat(path, name);
        }
    }
    dprintf(STDERR_FILENO, "[desktop] launch %s\n", path);
    pid_t pid = fork();
    if (pid == 0) {
        for (int fd = 3; fd < 64; fd++) {
            close(fd);
        }
        char *gv[2];
        gv[0] = path;
        gv[1] = NULL;
        exec(path, gv);
        dprintf(STDERR_FILENO, "desktop: cannot exec %s\n", path);
        exit(1);
    }
}

/* Wait (bounded) until a client connects, so startup programs get their
 * windows, and their task buttons, in command line order */
static void wait_for_client(void) {
    uint64_t deadline = now_ms() + 5000;
    while (now_ms() < deadline) {
        struct pollfd pf;
        pf.fd = sfd;
        pf.events = POLLIN;
        pf.revents = 0;
        int n = poll(&pf, 1, 100);
        if (n > 0 && (pf.revents & POLLIN)) {
            int before = 0;
            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (clients[i].fd >= 0) {
                    before++;
                }
            }
            accept_new_client();
            int after = 0;
            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (clients[i].fd >= 0) {
                    after++;
                }
            }
            if (after > before) {
                return;
            }
        }
    }
}

/* --- Event loop --- */

static void reap_children(void) {
    int st;
    while (waitpid(-1, &st, WNOHANG) > 0) {
    }
}

/* What is left on the screen once the desktop is gone.  Without it the last
 * frame stays up, windows and all, and a desktop that left on
 * Ctrl-Alt-Backspace looks like one that froze. */
static void paint_stopped(void) {
    static const char *lines[] = {
        "The Malix desktop has stopped.",
        "The serial console still answers.",
        "Start it again from there:  desktop gterm gmon &",
    };
    int n = (int)(sizeof(lines) / sizeof(lines[0]));
    fill_px(canvas, (int)sw, (int)sh, 0, 0, (int)sw, (int)sh, C_WALLPAPER, NULL);
    int y = (int)sh / 2 - n * 12;
    for (int i = 0; i < n; i++) {
        int len = (int)strlen(lines[i]);
        text_px(canvas, (int)sw, (int)sh, ((int)sw - len * 8) / 2, y, lines[i], len,
                C_TITLETEXT, NULL);
        y += 24;
    }
    fb_show(0, 0, (int)sw, (int)sh);
}

static void shutdown_desktop(void) {
    /* closing the sockets hands every client an EOF, which is the gui.h
     * contract: the apps wake, print their exit line and leave */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd >= 0) {
            close(clients[i].fd);
            clients[i].fd = -1;
        }
    }
    if (sfd >= 0) {
        close(sfd);
    }
    if (inpf >= 0) {
        close(inpf);
    }
    if (fbfd >= 0) {
        paint_stopped();
        close(fbfd);
    }
    dprintf(STDERR_FILENO, "[desktop] exited\n");
    exit(0);
}

static void event_loop(void) {
    struct pollfd fds[2 + MAX_CLIENTS];
    while (running) {
        reap_children();

        /* timeout: the key repeat deadline, else the next panel second */
        uint64_t now = now_ms();
        int timeout = 1000;
        if (rep_code >= 0 && focus >= 0 && !menu_open) {
            int64_t t = (int64_t)(rep_deadline - now);
            if (t < 0) {
                t = 0;
            }
            if (t < timeout) {
                timeout = (int)t;
            }
        }
        int64_t tick = (int64_t)(1000u - now % 1000u);
        if (tick < 1) {
            tick = 1;
        }
        if (tick < timeout) {
            timeout = (int)tick;
        }

        int nfds = 0;
        int inp_i = -1, lis_i = -1;
        int cli_i[MAX_CLIENTS];
        if (inpf >= 0) {
            fds[nfds].fd = inpf;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            inp_i = nfds++;
        }
        if (sfd >= 0) {
            fds[nfds].fd = sfd;
            fds[nfds].events = POLLIN;
            fds[nfds].revents = 0;
            lis_i = nfds++;
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            cli_i[i] = -1;
            if (clients[i].fd >= 0) {
                fds[nfds].fd = clients[i].fd;
                fds[nfds].events = POLLIN |
                    (clients[i].ob_count > 0 ? POLLOUT : 0);
                fds[nfds].revents = 0;
                cli_i[i] = nfds++;
            }
        }

        int n = poll(fds, nfds, timeout);
        if (n < 0) {
            continue; /* interrupted: reap and retry */
        }

        if (inp_i >= 0 && (fds[inp_i].revents & POLLIN)) {
            /* the device is non-blocking: drain everything queued before
             * repainting, so one motion cannot paint half way through */
            for (;;) {
                struct input_event ev;
                ssize_t got = read(inpf, &ev, sizeof(ev));
                if (got != (ssize_t)sizeof(ev)) {
                    break; /* -EAGAIN: the queue is empty */
                }
                handle_input_record(&ev);
            }
            pointer_flush(); /* also covers devices that never send SYN */
        }
        if (lis_i >= 0 && (fds[lis_i].revents & POLLIN)) {
            accept_new_client();
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (cli_i[i] < 0 || clients[i].fd < 0) {
                continue;
            }
            if (fds[cli_i[i]].revents & (POLLIN | POLLHUP | POLLERR)) {
                struct client *c = &clients[i];
                ssize_t got = recv(c->fd, c->buf + c->have,
                                   sizeof(c->buf) - c->have);
                if (got <= 0) {
                    drop_client(i);
                    continue;
                }
                c->have += (uint32_t)got;
                parse_client(i);
            }
        }

        /* clients whose outbox the peer has drained again */
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (cli_i[i] < 0 || clients[i].fd < 0 || clients[i].ob_count == 0) {
                continue;
            }
            if (fds[cli_i[i]].revents & POLLOUT) {
                outbox_flush(i);
            }
        }

        /* key auto-repeat: after 500 ms, 30 per second */
        now = now_ms();
        if (rep_code >= 0 && focus >= 0 && !menu_open &&
            (int64_t)(now - rep_deadline) >= 0) {
            int wi = focus;
            if (wins[wi].used && wins[wi].fd >= 0) {
                if (verbose) {
                    dprintf(STDERR_FILENO, "[desktop] key %d repeat\n", rep_code);
                }
                win_event(wi, GUI_EV_KEY, rep_code, 2);
                int ch = key_char((uint16_t)rep_code);
                if (ch >= 0) {
                    if (verbose) {
                        dprintf(STDERR_FILENO, "[desktop] char %d\n", ch);
                    }
                    win_event(wi, GUI_EV_CHAR, ch, 0);
                }
            }
            rep_deadline = now + 33;
        }

        /* panel clock: looked at once a second, and drawn again when what it
         * says changed, at the turn of a second or after the time was set */
        int sec = (int)(now / 1000);
        if (sec != last_sec) {
            last_sec = sec;
            char ct[9];
            clock_text(ct);
            if (strcmp(ct, last_clock) != 0) {
                strcpy(last_clock, ct);
                dirty_add((int)sw - 74, 0, 74, PANEL_H);
            }
        }

        /* windows the client refused to close */
        for (int i = 0; i < MAX_WIN; i++) {
            if (wins[i].used && wins[i].close_at != 0 && now >= wins[i].close_at) {
                for (int ci = 0; ci < MAX_CLIENTS; ci++) {
                    if (clients[ci].fd == wins[i].fd) {
                        drop_client(ci);
                        break;
                    }
                }
            }
        }

        flush_dirty();
    }
}

int main(int argc, char **argv) {
    int first_prog = 1;
    if (argc > 1 && strcmp(argv[1], "-v") == 0) {
        verbose = 1;
        first_prog = 2;
    }

    fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) {
        dprintf(STDERR_FILENO, "desktop: no display device (/dev/fb0)\n");
        return 1;
    }
    struct fb_info info;
    if (ioctl(fbfd, FBIO_GET_INFO, (uint64_t)(uintptr_t)&info) < 0) {
        dprintf(STDERR_FILENO, "desktop: cannot read the framebuffer info\n");
        return 1;
    }
    sw = info.width;
    sh = info.height;
    canvas = mmap(NULL, (size_t)sw * sh * 4u, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS);
    if (canvas == MAP_FAILED) {
        dprintf(STDERR_FILENO, "desktop: out of memory for the canvas\n");
        return 1;
    }

    /* non-blocking: a flood can overflow the kernel's input queue and
     * drop events, which never wakes a reader sleeping in a blocking
     * read - the desktop then freezes.  Draining until -EAGAIN instead
     * means read() never blocks. */
    inpf = open("/dev/input", O_RDONLY | O_NONBLOCK);
    if (inpf < 0) {
        dprintf(STDERR_FILENO, "desktop: no input device (/dev/input)\n");
    }

    sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) {
        dprintf(STDERR_FILENO, "desktop: cannot create the gui socket\n");
        return 1;
    }
    /* non-blocking listener: poll can report POLLIN for the listen name
     * after its connection was already accepted, and a blocking accept
     * would then freeze the desktop waiting for a connection that is not
     * coming */
    {
        int fl = fcntl(sfd, F_GETFL);
        if (fl >= 0) {
            fcntl(sfd, F_SETFL, fl | O_NONBLOCK);
        }
    }
    if (bind_path(sfd, GUI_SOCKET) < 0) {
        /* the name is taken: a desktop is already running (any bind
         * failure means we cannot serve, and this is the honest message) */
        dprintf(STDERR_FILENO, "desktop: another desktop is running (%s)\n", GUI_SOCKET);
        return 1;
    }
    if (listen(sfd, 8) < 0) {
        dprintf(STDERR_FILENO, "desktop: cannot listen on %s\n", GUI_SOCKET);
        return 1;
    }

    dprintf(STDERR_FILENO,
            "[desktop] %ux%u panel=0x%06X wallpaper=0x%06X focused=0x%06X unfocused=0x%06X\n",
            sw, sh, C_PANEL, C_WALLPAPER, C_FOCUSED, C_UNFOCUSED);

    px = (int)sw / 2;
    py = (int)sh / 2;
    cur_x = px;
    cur_y = py;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].win = -1;
    }

    dirty_add(0, 0, (int)sw, (int)sh);
    flush_dirty();
    cursor_upload();

    for (int i = first_prog; i < argc; i++) {
        launch_program(argv[i]);
        wait_for_client();
    }

    event_loop();
    shutdown_desktop();
    return 0;
}
