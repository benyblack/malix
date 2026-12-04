/* gmon — a system monitor for the Malix desktop.  Once a second (and on
 * every focus) it repaints one window: memory totals with a used-share
 * bar and the uptime on top, the process table below.  Everything is
 * painted with GUI FILL/TEXT requests; the desktop sends the events. */

#include "ulibc.h"
#include "gui.h"

/* Layout geometry in pixels; the font cell is 8x16 */
#define WIN_W   560
#define WIN_H   360
#define MEM_Y   8
#define BAR_X   8
#define BAR_Y   30
#define BAR_W   480
#define BAR_H   12
#define PCT_X   (BAR_X + BAR_W + 8)
#define UP_Y    50
#define SEP_Y   68
#define HDR_Y   76
#define ROW0_Y  96
#define ROW_H   GUI_FONT_H
/* process table columns */
#define COL_PID   8
#define COL_PPID  56
#define COL_CPU   104
#define COL_STATE 144
#define COL_TICKS 224
#define COL_NAME  312

#define PROCS_MAX 128

/* Palette */
#define C_BG     GUI_RGB(16, 20, 28)     /* window background           */
#define C_PANEL  GUI_RGB(11, 14, 20)     /* the memory bar's trough     */
#define C_BORDER GUI_RGB(48, 58, 76)
#define C_TEXT   GUI_RGB(204, 212, 226)  /* regular text                */
#define C_DIM    GUI_RGB(122, 132, 150)  /* headers, idle states        */
#define C_FILL   GUI_RGB(74, 158, 255)   /* the bar's used share        */
#define C_ERR    GUI_RGB(235, 110, 110)  /* error messages, zombies     */
#define C_RUN    GUI_RGB(120, 220, 130)  /* runnable / running          */
#define C_WARN   GUI_RGB(235, 190, 100)  /* stopped                     */

static int                     fd;    /* the desktop connection       */
static struct malix_procinfo  *procs; /* the process table, on the heap */

/* ---- small formatting helpers (ulibc has no snprintf) ---- */

static void u64str(char *dst, uint64_t v) {
    char tmp[24];
    int  i = 0, j = 0;
    if (v == 0) {
        dst[0] = '0';
        dst[1] = '\0';
        return;
    }
    while (v > 0) {
        tmp[i++] = (char)('0' + (int)(v % 10));
        v /= 10;
    }
    while (i > 0) {
        dst[j++] = tmp[--i];
    }
    dst[j] = '\0';
}

/* Append src to dst, never writing past cap bytes including the NUL */
static void sappend(char *dst, size_t cap, const char *src) {
    size_t n = strlen(dst);
    size_t i = 0;
    while (n + 1 < cap && src[i] != '\0') {
        dst[n++] = src[i++];
    }
    dst[n] = '\0';
}

/* A KiB amount as "<n> MiB" or "<n> KiB", appended to dst */
static void sappend_kib(char *dst, size_t cap, uint64_t kib) {
    char b[24];
    u64str(b, kib >= 1024 ? kib / 1024 : kib);
    sappend(dst, cap, b);
    sappend(dst, cap, kib >= 1024 ? " MiB" : " KiB");
}

/* Milliseconds as hh:mm:ss (hours grow past two digits) */
static void fmt_hms(char *dst, uint64_t ms) {
    uint64_t total = ms / 1000;
    uint64_t h     = total / 3600;
    uint32_t m     = (uint32_t)((total % 3600) / 60);
    uint32_t s     = (uint32_t)(total % 60);
    if (h >= 100) {
        u64str(dst, h);
    } else {
        dst[0] = (char)('0' + (int)(h / 10));
        dst[1] = (char)('0' + (int)(h % 10));
        dst[2] = '\0';
    }
    char *p = dst + strlen(dst);
    *p++ = ':';
    *p++ = (char)('0' + (int)(m / 10));
    *p++ = (char)('0' + (int)(m % 10));
    *p++ = ':';
    *p++ = (char)('0' + (int)(s / 10));
    *p++ = (char)('0' + (int)(s % 10));
    *p   = '\0';
}

static const char *state_name(uint32_t s) {
    switch (s) {
    case PSTATE_RUNNABLE: return "RUNNABLE";
    case PSTATE_RUNNING:  return "RUNNING";
    case PSTATE_SLEEPING: return "SLEEPING";
    case PSTATE_STOPPED:  return "STOPPED";
    case PSTATE_ZOMBIE:   return "ZOMBIE";
    default:              return "?";
    }
}

static uint32_t state_color(uint32_t s) {
    switch (s) {
    case PSTATE_RUNNABLE:
    case PSTATE_RUNNING:  return C_RUN;
    case PSTATE_STOPPED:  return C_WARN;
    case PSTATE_ZOMBIE:   return C_ERR;
    default:              return C_DIM;
    }
}

/* One number cell, truncated to maxch characters so wide values cannot
 * run into the next column */
static void draw_cell(int x, int y, uint64_t v, int maxch, uint32_t color) {
    char b[24];
    u64str(b, v);
    if (maxch >= 0 && maxch < 24) {
        b[maxch] = '\0'; /* safe: u64str wrote at most 20 digits */
    }
    gui_text(fd, x, y, color, b);
}

static void draw_mem(void) {
    struct malix_meminfo mi;
    int      ok = (meminfo(&mi) == 0);
    uint64_t total_kib = 0, used_kib = 0, free_kib = 0, cached_kib = 0;
    if (ok) {
        total_kib  = mi.total_bytes / 1024;
        free_kib   = mi.free_bytes / 1024;
        used_kib   = (total_kib > free_kib) ? total_kib - free_kib : 0;
        cached_kib = mi.cached_pages * mi.page_size / 1024;
        char line[160];
        strcpy(line, "Mem:  total ");
        sappend_kib(line, sizeof(line), total_kib);
        sappend(line, sizeof(line), "   used ");
        sappend_kib(line, sizeof(line), used_kib);
        sappend(line, sizeof(line), "   free ");
        sappend_kib(line, sizeof(line), free_kib);
        gui_text(fd, 8, MEM_Y, C_TEXT, line);
    } else {
        gui_text(fd, 8, MEM_Y, C_ERR, "meminfo: syscall failed");
    }

    /* the used share as a bar: trough, then the fill, then a frame */
    int fill = 0;
    if (ok && total_kib > 0) {
        fill = (int)((used_kib * (uint64_t)BAR_W) / total_kib);
        if (fill > BAR_W) {
            fill = BAR_W;
        }
    }
    gui_fill(fd, BAR_X, BAR_Y, BAR_W, BAR_H, C_PANEL);
    gui_fill(fd, BAR_X, BAR_Y, fill, BAR_H, C_FILL);
    gui_fill(fd, BAR_X, BAR_Y, BAR_W, 1, C_BORDER);
    gui_fill(fd, BAR_X, BAR_Y + BAR_H - 1, BAR_W, 1, C_BORDER);
    gui_fill(fd, BAR_X, BAR_Y, 1, BAR_H, C_BORDER);
    gui_fill(fd, BAR_X + BAR_W - 1, BAR_Y, 1, BAR_H, C_BORDER);
    char pct[8];
    if (ok && total_kib > 0) {
        u64str(pct, used_kib * 100 / total_kib);
        sappend(pct, sizeof(pct), "%");
    } else {
        strcpy(pct, "-");
    }
    gui_text(fd, PCT_X, BAR_Y + 1, C_DIM, pct);

    /* uptime and the page cache alongside it */
    if (ok) {
        int64_t t = uptime_ms();
        if (t < 0) {
            t = 0;
        }
        char line[96];
        strcpy(line, "Up ");
        fmt_hms(line + 3, (uint64_t)t);
        sappend(line, sizeof(line), "   cached ");
        sappend_kib(line, sizeof(line), cached_kib);
        gui_text(fd, 8, UP_Y, C_TEXT, line);
    }
}

static void draw_procs(void) {
    gui_fill(fd, 0, SEP_Y, WIN_W, 1, C_BORDER);
    gui_text(fd, COL_PID,   HDR_Y, C_DIM, "PID");
    gui_text(fd, COL_PPID,  HDR_Y, C_DIM, "PPID");
    gui_text(fd, COL_CPU,   HDR_Y, C_DIM, "CPU");
    gui_text(fd, COL_STATE, HDR_Y, C_DIM, "STATE");
    gui_text(fd, COL_TICKS, HDR_Y, C_DIM, "TICKS");
    gui_text(fd, COL_NAME,  HDR_Y, C_DIM, "NAME");
    int n = ps(procs, PROCS_MAX);
    if (n < 0) {
        gui_text(fd, COL_PID, ROW0_Y, C_ERR, "ps: syscall failed");
        return;
    }
    int rows  = (WIN_H - ROW0_Y) / ROW_H;
    int count = (n < rows) ? n : rows;
    for (int i = 0; i < count; i++) {
        const struct malix_procinfo *p = &procs[i];
        if (p->state == PSTATE_UNUSED) {
            continue; /* an empty slot in the kernel's table */
        }
        int y = ROW0_Y + i * ROW_H;
        draw_cell(COL_PID,  y, (uint64_t)p->pid,  5, C_TEXT);
        draw_cell(COL_PPID, y, (uint64_t)p->ppid, 5, C_TEXT);
        draw_cell(COL_CPU,  y, (uint64_t)p->cpu_id, 4, C_TEXT);
        gui_text(fd, COL_STATE, y, state_color(p->state),
                 state_name(p->state));
        draw_cell(COL_TICKS, y, p->ticks, 10, C_TEXT);
        gui_text(fd, COL_NAME, y, C_TEXT, p->name);
    }
}

/* Repaint the whole window; -1 when the desktop connection is gone.  The
 * desktop normally drops the socket on exit so gui_events fails, but a
 * desktop that dies without closing leaves this socket silent: the tick's
 * first send failing is the reliable signal. */
static int refresh(void) {
    if (gui_fill(fd, 0, 0, WIN_W, WIN_H, C_BG) < 0) {
        return -1;
    }
    draw_mem();
    draw_procs();
    return 0;
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    fd = gui_connect();
    if (fd < 0) {
        dprintf(STDERR_FILENO, "gmon: no desktop (%s)\n", GUI_SOCKET);
        return 1;
    }
    procs = (struct malix_procinfo *)malloc(
        sizeof(struct malix_procinfo) * PROCS_MAX);
    if (procs == NULL) {
        dprintf(STDERR_FILENO, "gmon: out of memory\n");
        gui_close(fd);
        return 1;
    }
    if (gui_window(fd, WIN_W, WIN_H, "Monitor") < 0) {
        dprintf(STDERR_FILENO, "gmon: lost the desktop\n");
        gui_close(fd);
        return 1;
    }
    if (refresh() < 0) {
        dprintf(STDERR_FILENO, "gmon: desktop gone\n");
        gui_close(fd);
        return 0;
    }
    int64_t  t0   = uptime_ms();
    uint64_t next = (uint64_t)(t0 < 0 ? 0 : t0) + 1000;

    for (;;) {
        uint64_t now     = (uint64_t)(t0 < 0 ? 0 : t0);
        int      timeout = 0;
        if (next > now) {
            timeout = (int)(next - now);
        }
        struct pollfd pfd;
        pfd.fd      = fd;
        pfd.events  = POLLIN;
        pfd.revents = 0;
        int n = poll(&pfd, 1, timeout);
        int do_refresh = 0;
        if (n < 0) {
            if (n != -EINTR) {
                dprintf(STDERR_FILENO, "gmon: poll failed\n");
                gui_close(fd);
                return 1;
            }
        } else if (n > 0 && !(pfd.revents & POLLIN)) {
            break; /* POLLHUP/POLLERR without input: the desktop is gone */
        } else if (n > 0) {
            struct gui_event ev[16];
            int ne = gui_events(fd, ev, 16);
            if (ne < 0) {
                break; /* end of file: the desktop is gone */
            }
            int quit = 0;
            for (int i = 0; i < ne && quit == 0; i++) {
                if (ev[i].type == GUI_EV_CLOSE) {
                    quit = 1;
                } else if (ev[i].type == GUI_EV_ERR) {
                    dprintf(STDERR_FILENO, "gmon: window error %d\n", ev[i].a);
                    gui_close(fd);
                    return 1;
                } else if (ev[i].type == GUI_EV_FOCUS && ev[i].a != 0) {
                    do_refresh = 1;
                }
            }
            if (quit) {
                gui_close(fd);
                return 0; /* the user closed the window */
            }
        }
        t0  = uptime_ms();
        now = (uint64_t)(t0 < 0 ? 0 : t0);
        if (n == 0 || do_refresh || now >= next) {
            if (refresh() < 0) {
                break; /* a send failed: the desktop is gone */
            }
            next = now + 1000;
        }
    }
    dprintf(STDERR_FILENO, "gmon: desktop gone\n");
    gui_close(fd);
    return 0;
}
