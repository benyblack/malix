#include "ulibc.h"
#include "gui.h"
#include <malix/input.h>
#include <malix/termios.h>

/* gterm: a terminal emulator window for the Malix desktop.  It runs a
 * program (default /bin/sh) on a pty, renders its output into an 80x25
 * window of the desktop and feeds it typed characters and escape
 * sequences.  The model keeps 200 lines of scrollback (Shift-PgUp /
 * Shift-PgDn) and an alternate screen; the sequences Malix's sh and vi
 * and Debian's programs emit are understood, anything else is parsed
 * and ignored, never printed.  Only changed rows are sent to the
 * desktop, as one GUI_FILL for the background plus GUI_TEXT runs. */

#define COLS 80
#define ROWS 25
#define HIST 200
#define TOTROWS (HIST + ROWS)

#define WIN_W 640
#define WIN_H 400

/* Cell attributes: fg / bg 4 bits each, bold and reverse flags */
#define AT_BG    0x00F0u
#define AT_BOLD  0x0100u
#define AT_REV   0x0200u
#define AT_FG(a) ((a) & 0xFu)
#define AT_BGB(a) (((a) >> 4) & 0xFu)

struct cell {
    uint8_t  ch;
    uint16_t at;
};

/* The classic 16 console colours */
static const uint32_t pal[16] = {
    0x000000u, 0xCD0000u, 0x00CD00u, 0xCDCD00u,
    0x0000EEu, 0xCD00CDu, 0x00CDCDu, 0xE5E5E5u,
    0x7F7F7Fu, 0xFF0000u, 0x00FF00u, 0xFFFF00u,
    0x5C5CFFu, 0xFF00FFu, 0x00FFFFu, 0xFFFFFFu,
};

static int gfd = -1;                 /* the desktop connection */
static int mfd = -1;                 /* pty master */
static int focused;

static struct cell *term;            /* history + main screen */
static struct cell *alt_cells;       /* the alternate screen */
static int alt_active;
static char row_dirty[ROWS];
static int view_off;                 /* how far we scrolled back */

static int tcx, tcy;                 /* cursor, 0-based */
static int wrap_pending;             /* at the last column, wrap on next char */
static uint16_t cur_at = 0x07;       /* light grey on black */
static int sreg_top, sreg_bot;       /* scroll region, screen-relative */
static int cur_shown = 1;
static int scx, scy;                 /* saved cursor (ESC 7 / ESC [s) */
static uint16_t sat;

/* Parser state */
#define ST_GROUND 0
#define ST_ESC    1
#define ST_CSI    2
#define ST_STR    3                     /* OSC / DCS: skipped to BEL or ESC \ */
#define ST_STRESC 4
#define ST_CHARSET 5
static int st = ST_GROUND;
static int csi_priv;
static int params[16];
static int nparams;
static int cur_param;

static char tbuf[COLS + 1];

static void view_home(void);
static void shutdown_gterm(void);

static int imax1(int v) {
    return v > 1 ? v : 1;
}

static int imin(int a, int b) {
    return a < b ? a : b;
}

static struct cell *screen_base(void) {
    if (alt_active) {
        return alt_cells;
    }
    return term + (size_t)HIST * COLS;
}

static uint16_t blank_attr(void) {
    /* erased cells take the current background (BCE), default fg */
    return (uint16_t)((cur_at & AT_BG) | 0x7u);
}

static void blank_row(int r) {
    struct cell *row = screen_base() + (size_t)r * COLS;
    uint16_t at = blank_attr();
    for (int c = 0; c < COLS; c++) {
        row[c].ch = ' ';
        row[c].at = at;
    }
    row_dirty[r] = 1;
}

static void mark_all(void) {
    memset(row_dirty, 1, sizeof(row_dirty));
}

static void cell_colors(uint16_t at, uint32_t *fg, uint32_t *bg) {
    int f = (int)AT_FG(at);
    int b = (int)AT_BGB(at);
    if (at & AT_REV) {
        int t = f;
        f = b;
        b = t;
    }
    if ((at & AT_BOLD) && f < 8) {
        f += 8;
    }
    *fg = pal[f];
    *bg = pal[b];
}

/* --- Model: scrolling, erasing, SGR --- */

static void scroll_up(int top, int bot) {
    struct cell *base = screen_base();
    if (!alt_active && top == 0 && bot == ROWS - 1) {
        /* the whole screen: the top line feeds the scrollback, the oldest
         * history line is dropped */
        memmove(term, term + COLS, (size_t)(TOTROWS - 1) * COLS * sizeof(struct cell));
    } else {
        memmove(base + (size_t)top * COLS, base + (size_t)(top + 1) * COLS,
                (size_t)(bot - top) * COLS * sizeof(struct cell));
    }
    blank_row(bot);
    mark_all();
}

static void scroll_down(int top, int bot) {
    struct cell *base = screen_base();
    memmove(base + (size_t)(top + 1) * COLS, base + (size_t)top * COLS,
            (size_t)(bot - top) * COLS * sizeof(struct cell));
    blank_row(top);
    mark_all();
}

static void do_lf(void) {
    if (tcy == sreg_bot) {
        scroll_up(sreg_top, sreg_bot);
    } else if (tcy < ROWS - 1) {
        tcy++;
        row_dirty[tcy] = 1;
    }
}

static void do_index(void) {
    do_lf();
}

static void do_reverse_index(void) {
    if (tcy == sreg_top) {
        scroll_down(sreg_top, sreg_bot);
    } else if (tcy > 0) {
        tcy--;
        row_dirty[tcy] = 1;
    }
}

static void blank_span(int r, int c0, int c1) {
    struct cell *row = screen_base() + (size_t)r * COLS;
    uint16_t at = blank_attr();
    for (int c = c0; c < c1; c++) {
        row[c].ch = ' ';
        row[c].at = at;
    }
    row_dirty[r] = 1;
}

static void erase_display(int m) {
    if (m == 0) {
        blank_span(tcy, tcx, COLS);
        for (int r = tcy + 1; r < ROWS; r++) {
            blank_span(r, 0, COLS);
        }
    } else if (m == 1) {
        for (int r = 0; r < tcy; r++) {
            blank_span(r, 0, COLS);
        }
        blank_span(tcy, 0, tcx + 1);
    } else {
        for (int r = 0; r < ROWS; r++) {
            blank_span(r, 0, COLS);
        }
    }
}

static void erase_line(int m) {
    if (m == 0) {
        blank_span(tcy, tcx, COLS);
    } else if (m == 1) {
        blank_span(tcy, 0, tcx + 1);
    } else {
        blank_span(tcy, 0, COLS);
    }
}

static void do_sgr(void) {
    int n = nparams > 0 ? nparams : 1;
    for (int i = 0; i < n; i++) {
        int p = nparams > 0 ? params[i] : 0;
        if (p == 0) {
            cur_at = 0x07;
        } else if (p == 1) {
            cur_at |= AT_BOLD;
        } else if (p == 7) {
            cur_at |= AT_REV;
        } else if (p == 22) {
            cur_at &= (uint16_t)~AT_BOLD;
        } else if (p == 27) {
            cur_at &= (uint16_t)~AT_REV;
        } else if (p >= 30 && p <= 37) {
            cur_at = (uint16_t)((cur_at & ~0xFu) | (uint16_t)(p - 30));
        } else if (p == 39) {
            cur_at = (uint16_t)((cur_at & ~0xFu) | 7u);
        } else if (p >= 40 && p <= 47) {
            cur_at = (uint16_t)((cur_at & ~AT_BG) | (uint16_t)((p - 40) << 4));
        } else if (p == 49) {
            cur_at = (uint16_t)(cur_at & ~AT_BG);
        } else if (p >= 90 && p <= 97) {
            cur_at = (uint16_t)((cur_at & ~0xFu) | (uint16_t)(p - 90 + 8));
        } else if (p >= 100 && p <= 107) {
            cur_at = (uint16_t)((cur_at & ~AT_BG) | (uint16_t)((p - 100 + 8) << 4));
        }
    }
}

static void alt_set(int on) {
    if (on == alt_active) {
        return;
    }
    struct cell *main_base = term + (size_t)HIST * COLS;
    static struct cell saved[ROWS * COLS];
    static int scx_s, scy_s;
    static uint16_t sat_s;
    if (on) {
        memcpy(saved, main_base, (size_t)ROWS * COLS * sizeof(struct cell));
        scx_s = tcx;
        scy_s = tcy;
        sat_s = cur_at;
        alt_active = 1; /* first: blank the alt screen, not the main one */
        for (int r = 0; r < ROWS; r++) {
            blank_row(r);
        }
        tcx = 0;
        tcy = 0;
    } else {
        memcpy(main_base, saved, (size_t)ROWS * COLS * sizeof(struct cell));
        tcx = scx_s;
        tcy = scy_s;
        cur_at = sat_s;
        alt_active = 0;
    }
    view_home();
    wrap_pending = 0;
    mark_all();
}

static void save_cursor(void) {
    scx = tcx;
    scy = tcy;
    sat = cur_at;
}

static void restore_cursor(void) {
    row_dirty[tcy] = 1;
    tcx = scx;
    tcy = scy;
    cur_at = sat;
    wrap_pending = 0;
    row_dirty[tcy] = 1;
}

static void reset_terminal(void) {
    alt_set(0);
    for (int r = 0; r < ROWS; r++) {
        blank_span(r, 0, COLS);
    }
    tcx = 0;
    tcy = 0;
    cur_at = 0x07;
    sreg_top = 0;
    sreg_bot = ROWS - 1;
    cur_shown = 1;
    wrap_pending = 0;
    mark_all();
}

/* --- Printing --- */

static void put_char(uint8_t c) {
    if (wrap_pending) {
        /* deferred wrap: the cursor only steps at the next character */
        wrap_pending = 0;
        tcx = 0;
        do_lf();
    }
    struct cell *row = screen_base() + (size_t)tcy * COLS;
    row[tcx].ch = c;
    row[tcx].at = cur_at;
    row_dirty[tcy] = 1;
    if (tcx >= COLS - 1) {
        wrap_pending = 1;
    } else {
        tcx++;
    }
}

static void move_cursor(int nx, int ny) {
    if (nx < 0) nx = 0;
    if (nx > COLS - 1) nx = COLS - 1;
    if (ny < 0) ny = 0;
    if (ny > ROWS - 1) ny = ROWS - 1;
    if (nx != tcx || ny != tcy) {
        row_dirty[tcy] = 1;
        tcx = nx;
        tcy = ny;
        row_dirty[tcy] = 1;
    }
    wrap_pending = 0;
}

/* --- Escape sequence parser --- */

static int csi_get(int i) {
    return (i < nparams) ? params[i] : 0;
}

static void csi_dispatch(int final) {
    int p0 = csi_get(0);
    int p1 = csi_get(1);
    if (final == 'A') {
        move_cursor(tcx, tcy - imax1(p0));
    } else if (final == 'B') {
        move_cursor(tcx, tcy + imax1(p0));
    } else if (final == 'C') {
        move_cursor(tcx + imax1(p0), tcy);
    } else if (final == 'D') {
        move_cursor(tcx - imax1(p0), tcy);
    } else if (final == 'G') {
        move_cursor(imax1(p0) - 1, tcy);
    } else if (final == 'H' || final == 'f') {
        move_cursor(imax1(p1) - 1, imax1(p0) - 1);
    } else if (final == 'J') {
        erase_display(p0);
    } else if (final == 'K') {
        erase_line(p0);
    } else if (final == 'm') {
        do_sgr();
    } else if (final == 'r') {
        int top = imax1(p0);
        int bot = p1 > 0 ? imin(p1, ROWS) : ROWS;
        if (top < bot) {
            sreg_top = top - 1;
            sreg_bot = bot - 1;
            move_cursor(0, 0);
        }
    } else if (final == 's') {
        save_cursor();
    } else if (final == 'u') {
        restore_cursor();
    } else if (final == 'h' || final == 'l') {
        int on = final == 'h';
        for (int i = 0; i < nparams; i++) {
            if (params[i] == 25) {
                cur_shown = on;
                row_dirty[tcy] = 1;
            } else if (params[i] == 47 || params[i] == 1047 || params[i] == 1049) {
                alt_set(on);
            }
        }
    }
    /* anything else: parsed above, ignored here */
}

static void feed(const char *buf, int n) {
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)buf[i];
        switch (st) {
        case ST_GROUND:
            if (c == 0x1Bu) {
                st = ST_ESC;
            } else if (c < 0x20u) {
                switch (c) {
                case 8:  /* backspace */
                    if (tcx > 0) {
                        tcx--;
                        row_dirty[tcy] = 1;
                    }
                    wrap_pending = 0;
                    break;
                case 9:  /* tab: the next 8-column stop */
                    move_cursor(imin((tcx / 8 + 1) * 8, COLS - 1), tcy);
                    break;
                case 10:
                case 11:
                case 12: /* LF, VT, FF */
                    do_lf();
                    break;
                case 13: /* CR */
                    tcx = 0;
                    wrap_pending = 0;
                    row_dirty[tcy] = 1;
                    break;
                default: /* BEL and the rest: nothing */
                    break;
                }
            } else if (c <= 0x7Eu) {
                put_char(c);
            }
            /* bytes above printable ASCII are skipped */
            break;
        case ST_ESC:
            if (c == '[') {
                st = ST_CSI;
                csi_priv = 0;
                nparams = 0;
                cur_param = 0;
            } else if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_') {
                st = ST_STR; /* OSC / DCS / SOS / PM / APC: skipped */
            } else if (c == '(' || c == ')') {
                st = ST_CHARSET;
            } else {
                st = ST_GROUND;
                switch (c) {
                case '7': save_cursor(); break;
                case '8': restore_cursor(); break;
                case 'M': do_reverse_index(); break;
                case 'D': do_index(); break;
                case 'E': tcx = 0; do_index(); break;
                case 'c': reset_terminal(); break;
                default: break; /* keypad modes and friends: ignored */
                }
            }
            break;
        case ST_CSI:
            if (c == 0x1Bu) {
                st = ST_ESC; /* a new escape aborts the sequence */
            } else if (c >= '0' && c <= '9') {
                /* clamped: a runaway parameter must not overflow */
                if (cur_param < 100000) {
                    cur_param = cur_param * 10 + (c - '0');
                }
            } else if (c == ';') {
                if (nparams < 16) {
                    params[nparams++] = cur_param;
                }
                cur_param = 0;
            } else if (c == '?' || c == '>' || c == '<' || c == '=') {
                csi_priv = 1;
            } else if (c >= 0x40 && c <= 0x7E) {
                if (nparams < 16) {
                    params[nparams++] = cur_param;
                }
                st = ST_GROUND;
                csi_dispatch(c);
            }
            /* intermediate bytes (0x20..0x2F) fall through ignored */
            break;
        case ST_STR:
            if (c == 0x07u) {
                st = ST_GROUND;
            } else if (c == 0x1Bu) {
                st = ST_STRESC;
            }
            break;
        case ST_STRESC:
            st = (c == '\\') ? ST_GROUND : ST_STR;
            break;
        case ST_CHARSET:
            st = ST_GROUND; /* ESC ( B and friends: consume and ignore */
            break;
        default:
            st = ST_GROUND;
            break;
        }
    }
}

/* --- Rendering --- */

static struct cell *view_row(int r) {
    if (view_off == 0) {
        return screen_base() + (size_t)r * COLS;
    }
    return term + (size_t)(HIST - view_off + r) * COLS;
}

static void render_row(int r) {
    struct cell *row = view_row(r);
    int y = r * 16;
    gui_fill(gfd, 0, y, WIN_W, 16, pal[0]);
    int i = 0;
    while (i < COLS) {
        uint16_t at = row[i].at;
        int j = i;
        while (j < COLS && row[j].at == at) {
            j++;
        }
        uint32_t fg, bg;
        cell_colors(at, &fg, &bg);
        if (bg != pal[0]) {
            gui_fill(gfd, i * 8, y, (j - i) * 8, 16, bg);
        }
        int a = i, b = j;
        while (a < b && row[a].ch == ' ') {
            a++;
        }
        while (b > a && row[b - 1].ch == ' ') {
            b--;
        }
        if (b > a) {
            int k = 0;
            for (int t = a; t < b; t++) {
                tbuf[k++] = (char)row[t].ch;
            }
            gui_textn(gfd, a * 8, y, fg, tbuf, k);
        }
        i = j;
    }
    /* the cursor is a reversed cell while focused, hidden otherwise */
    if (focused && cur_shown && view_off == 0 && r == tcy) {
        struct cell *cp = screen_base() + (size_t)tcy * COLS + tcx;
        uint32_t fg, bg;
        cell_colors(cp->at, &fg, &bg);
        gui_fill(gfd, tcx * 8, y, 8, 16, fg);
        if (cp->ch != ' ') {
            tbuf[0] = (char)cp->ch;
            gui_textn(gfd, tcx * 8, y, bg, tbuf, 1);
        }
    }
}

static void render(void) {
    for (int r = 0; r < ROWS; r++) {
        if (row_dirty[r]) {
            render_row(r);
            row_dirty[r] = 0;
        }
    }
}

static void view_home(void) {
    if (view_off != 0) {
        view_off = 0;
        mark_all();
    }
}

static void view_scroll(int delta) {
    if (alt_active) {
        return; /* the alternate screen has no scrollback */
    }
    int nv = view_off + delta;
    if (nv < 0) {
        nv = 0;
    }
    if (nv > HIST) {
        nv = HIST;
    }
    if (nv != view_off) {
        view_off = nv;
        mark_all();
    }
}

/* --- Keys --- */

static int shift_l, shift_r;

static const char *key_seq(uint16_t code) {
    switch (code) {
    case KEY_UP:       return "\x1b[A";
    case KEY_DOWN:     return "\x1b[B";
    case KEY_RIGHT:    return "\x1b[C";
    case KEY_LEFT:     return "\x1b[D";
    case KEY_HOME:     return "\x1b[H";
    case KEY_END:      return "\x1b[F";
    case KEY_INSERT:   return "\x1b[2~";
    case KEY_DELETE:   return "\x1b[3~";
    case KEY_PAGEUP:   return "\x1b[5~";
    case KEY_PAGEDOWN: return "\x1b[6~";
    case KEY_F1:       return "\x1b[11~";
    case KEY_F2:       return "\x1b[12~";
    case KEY_F3:       return "\x1b[13~";
    case KEY_F4:       return "\x1b[14~";
    case KEY_F5:       return "\x1b[15~";
    case KEY_F6:       return "\x1b[17~";
    case KEY_F7:       return "\x1b[18~";
    case KEY_F8:       return "\x1b[19~";
    case KEY_F9:       return "\x1b[20~";
    case KEY_F10:      return "\x1b[21~";
    case KEY_F11:      return "\x1b[23~";
    case KEY_F12:      return "\x1b[24~";
    default:           return NULL;
    }
}

static void handle_gui_event(const struct gui_event *ev) {
    switch (ev->type) {
    case GUI_EV_KEY: {
        uint16_t code = (uint16_t)ev->a;
        if (code == KEY_LEFTSHIFT) {
            shift_l = ev->b != 0;
        }
        if (code == KEY_RIGHTSHIFT) {
            shift_r = ev->b != 0;
        }
        if (ev->b == 0) {
            break; /* releases produce nothing */
        }
        view_home(); /* any key returns to the live view */
        int sh = shift_l || shift_r;
        if (sh && code == KEY_PAGEUP) {
            view_scroll(ROWS - 1);
            break;
        }
        if (sh && code == KEY_PAGEDOWN) {
            view_scroll(-(ROWS - 1));
            break;
        }
        const char *seq = key_seq(code);
        if (seq) {
            write(mfd, seq, (size_t)strlen(seq));
        }
        break;
    }
    case GUI_EV_CHAR: {
        uint8_t ch = (uint8_t)(ev->a & 0xFF);
        view_home();
        write(mfd, &ch, 1);
        break;
    }
    case GUI_EV_FOCUS:
        focused = ev->a != 0;
        row_dirty[tcy] = 1;
        break;
    case GUI_EV_CLOSE:
        /* the user closed the window (close box, menu Exit, desktop
         * shutdown): hang up the shell and leave */
        shutdown_gterm();
        break;
    case GUI_EV_ERR:
        dprintf(STDERR_FILENO, "gterm: the desktop refused the window\n");
        exit(1);
        break;
    default:
        break; /* mouse and wheel: the terminal does not use them */
    }
}

static void shutdown_gterm(void) {
    /* one stderr line, then close the master (which hangs up the shell)
     * and the desktop connection; the desktop sees EOF too */
    dprintf(STDERR_FILENO, "gterm: leaving\n");
    if (mfd >= 0) {
        close(mfd);
    }
    gui_close(gfd);
    exit(0);
}

static void handle_gui(void) {
    struct gui_event evs[32];
    int n = gui_events(gfd, evs, 32);
    if (n < 0) {
        shutdown_gterm(); /* the desktop is gone */
    }
    for (int i = 0; i < n; i++) {
        handle_gui_event(&evs[i]);
    }
}

int main(int argc, char **argv) {
    const char *prog = "/bin/sh";
    const char *title = "Terminal"; /* bare gterm is the menu's Terminal */
    if (argc > 1) {
        prog = argv[1];
        title = prog;
        for (const char *q = prog; *q; q++) {
            if (*q == '/') {
                title = q + 1;
            }
        }
    }

    gfd = gui_connect();
    if (gfd < 0) {
        dprintf(STDERR_FILENO, "gterm: no desktop (%s)\n", GUI_SOCKET);
        return 1;
    }
    if (gui_window(gfd, WIN_W, WIN_H, title) < 0) {
        dprintf(STDERR_FILENO, "gterm: cannot talk to the desktop\n");
        return 1;
    }

    term = calloc((size_t)TOTROWS * COLS, sizeof(struct cell));
    alt_cells = calloc((size_t)ROWS * COLS, sizeof(struct cell));
    if (!term || !alt_cells) {
        dprintf(STDERR_FILENO, "gterm: out of memory\n");
        return 1;
    }
    sreg_top = 0;
    sreg_bot = ROWS - 1;
    mark_all();

    mfd = open("/dev/ptmx", O_RDWR);
    if (mfd < 0) {
        dprintf(STDERR_FILENO, "gterm: no pty master (/dev/ptmx)\n");
        return 1;
    }
    int ptyn = 0;
    if (ioctl(mfd, TIOCGPTN, (uint64_t)(uintptr_t)&ptyn) < 0) {
        dprintf(STDERR_FILENO, "gterm: cannot find the pty slave\n");
        return 1;
    }
    char slave[32];
    strcpy(slave, "/dev/pts/");
    char *p = slave + strlen(slave);
    char digits[12];
    int nd = 0;
    int v = ptyn;
    do {
        digits[nd++] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0);
    while (nd > 0) {
        *p++ = digits[--nd];
    }
    *p = 0;

    pid_t pid = fork();
    if (pid == 0) {
        /* the child: new session, slave as its controlling terminal,
         * raw-ish line discipline as Malix's console programs expect */
        setsid();
        int s = open(slave, O_RDWR);
        if (s < 0) {
            dprintf(STDERR_FILENO, "gterm: cannot open %s\n", slave);
            exit(1);
        }
        struct termios t;
        if (ioctl(s, TCGETS, (uint64_t)(uintptr_t)&t) == 0) {
            t.c_iflag = 0;
            t.c_oflag = OPOST | ONLCR;
            t.c_lflag = ISIG;
            ioctl(s, TCSETS, (uint64_t)(uintptr_t)&t);
        }
        struct winsize ws;
        ws.row = ROWS;
        ws.col = COLS;
        ws.xpixel = WIN_W;
        ws.ypixel = WIN_H;
        ioctl(s, TIOCSWINSZ, (uint64_t)(uintptr_t)&ws);
        dup2(s, 0);
        dup2(s, 1);
        dup2(s, 2);
        if (s > 2) {
            close(s);
        }
        for (int fd = 3; fd < 64; fd++) {
            close(fd);
        }
        char *gv[64];
        int gn = 0;
        for (int i = 1; i < argc && gn < 63; i++) {
            gv[gn++] = argv[i];
        }
        gv[gn] = NULL;
        exec(prog, gv);
        dprintf(STDERR_FILENO, "gterm: cannot exec %s\n", prog);
        exit(1);
    }

    render();
    for (;;) {
        struct pollfd pf[2];
        pf[0].fd = mfd;
        pf[0].events = POLLIN;
        pf[0].revents = 0;
        pf[1].fd = gfd;
        pf[1].events = POLLIN;
        pf[1].revents = 0;
        int n = poll(pf, 2, -1);
        if (n < 0) {
            continue;
        }
        if (pf[0].revents & (POLLIN | POLLHUP)) {
            char buf[4096];
            ssize_t got = read(mfd, buf, sizeof(buf));
            if (got <= 0) {
                shutdown_gterm(); /* the child exited */
            }
            feed(buf, (int)got);
            render();
        }
        if (pf[1].revents & (POLLIN | POLLHUP)) {
            handle_gui();
            render();
        }
    }
}
