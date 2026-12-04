/* gfile — a file manager for the Malix desktop.  One window: a path line
 * with an [ Up ] button, a scrolling two-column listing (directories
 * first, then files, each sorted by name) and a text preview pane for the
 * selected file.  Navigated by mouse, wheel and keyboard; everything is
 * painted with GUI FILL/TEXT requests, repainting only what changed. */

#include "ulibc.h"
#include "gui.h"
#include <malix/input.h>

/* Layout geometry in pixels; the font cell is 8x16 */
#define WIN_W      560
#define WIN_H      400
#define PATHBAR_H  24
#define BTN_X      4
#define BTN_Y      3
#define BTN_W      56
#define BTN_H      18
#define PATH_X     68

#define LIST_Y     PATHBAR_H
#define LIST_H     (WIN_H - LIST_Y)
#define LIST_W     280         /* content columns; a separator sits at the right edge */
#define ROW_H      GUI_FONT_H
#define VIS_ROWS   (LIST_H / ROW_H)
#define NAME_X     8
#define NAME_CHARS 21
#define SIZE_X     180

/* The rest of the window is the preview pane */
#define PREV_X     (LIST_W + 1)
#define PREV_CHARS ((WIN_W - PREV_X - 8) / GUI_FONT_W)
#define PREV_MAX   8192        /* bytes of a file shown as text */

#define MAX_ENTRIES 512

/* Palette */
#define C_BG     GUI_RGB(16, 20, 28)     /* window background           */
#define C_PANEL  GUI_RGB(11, 14, 20)     /* preview pane                */
#define C_BAR    GUI_RGB(26, 32, 44)     /* path line                   */
#define C_SEL    GUI_RGB(32, 76, 120)    /* selected row                */
#define C_BTN    GUI_RGB(44, 54, 72)     /* [ Up ] button               */
#define C_BORDER GUI_RGB(48, 58, 76)
#define C_TEXT   GUI_RGB(204, 212, 226)  /* regular text, file names    */
#define C_DIR    GUI_RGB(96, 178, 245)   /* directory names             */
#define C_DIM    GUI_RGB(122, 132, 150)  /* sizes, hints                */
#define C_SELTX  GUI_RGB(255, 255, 255)  /* text on the selected row    */
#define C_ERR    GUI_RGB(235, 110, 110)  /* error messages              */

struct fentry {
    char     name[NAME_MAX];
    uint32_t type;
    uint32_t size;
};

static int            fd;            /* the desktop connection          */
static struct fentry *entries;       /* the listing, on the heap        */
static int            nentries;
static int            truncated;     /* the listing hit MAX_ENTRIES     */
static int            sel;           /* selected row, -1 = none         */
static int            top;           /* first visible row               */
static int            focused;       /* the window has the keyboard     */
static int            mx, my;        /* last pointer position           */
static char           cwd[PATH_MAX]; /* the directory being listed      */
static char           listerr[128];  /* load failure shown in the list  */

static char          *prev_buf;      /* PREV_MAX bytes of preview text  */
static int            prev_len;
static int            prev_valid;    /* a file is selected              */
static int            prev_err;      /* it could not be read            */
static int            prev_notfile;  /* the selection is not FT_FILE    */
static char           prev_name[NAME_MAX];
static uint32_t       prev_size;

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

static void sappend_u64(char *dst, size_t cap, uint64_t v) {
    char b[24];
    u64str(b, v);
    sappend(dst, cap, b);
}

/* ---- paths ---- */

/* dst = base + "/" + name, bounded by PATH_MAX; -1 when it does not fit */
static int join_path(char dst[PATH_MAX], const char *base, const char *name) {
    int         n = 0;
    const char *p;
    for (p = base; *p != '\0'; p++) {
        if (n >= PATH_MAX - 1) {
            return -1;
        }
        dst[n++] = *p;
    }
    if (n > 0 && dst[n - 1] != '/') {
        if (n >= PATH_MAX - 1) {
            return -1;
        }
        dst[n++] = '/';
    }
    for (p = name; *p != '\0'; p++) {
        if (n >= PATH_MAX - 1) {
            return -1;
        }
        dst[n++] = *p;
    }
    if (n == 0) {
        dst[n++] = '/';
    }
    dst[n] = '\0';
    return 0;
}

/* Textually strip the last component ("/a/b" -> "/a", "/a" -> "/") */
static void parent_of(char *path) {
    int n = (int)strlen(path);
    while (n > 1 && path[n - 1] == '/') {
        n--;
    }
    while (n > 0 && path[n - 1] != '/') {
        n--;
    }
    if (n > 1) {
        n--; /* drop the slash itself unless it is the root */
    }
    if (n == 0) {
        n = 1; /* the root "/" */
    }
    path[n] = '\0';
}

/* ---- drawing ---- */

/* The displayed form of a name: truncated to the column, '/' for dirs */
static void row_name(char dst[NAME_CHARS + 2], const struct fentry *e) {
    int max = NAME_CHARS - (e->type == FT_DIR ? 1 : 0);
    int i   = 0;
    for (; i < max && e->name[i] != '\0'; i++) {
        dst[i] = e->name[i];
    }
    if (e->type == FT_DIR) {
        dst[i++] = '/';
    }
    dst[i] = '\0';
}

static void draw_row(int i) {
    int            y = LIST_Y + (i - top) * ROW_H;
    struct fentry *e = &entries[i];
    int            selected = (i == sel);
    char           nm[NAME_CHARS + 2];
    row_name(nm, e);
    gui_fill(fd, 0, y, LIST_W - 1, ROW_H, selected ? C_SEL : C_BG);
    gui_text(fd, NAME_X, y,
             selected ? C_SELTX : (e->type == FT_DIR ? C_DIR : C_TEXT), nm);
    if (e->type == FT_DIR) {
        gui_text(fd, SIZE_X, y, selected ? C_SELTX : C_DIM, "-");
    } else {
        char sz[16];
        u64str(sz, e->size);
        sappend(sz, sizeof(sz), " B");
        gui_text(fd, SIZE_X, y, selected ? C_SELTX : C_DIM, sz);
    }
}

static void draw_list(void) {
    gui_fill(fd, 0, LIST_Y, LIST_W - 1, LIST_H, C_BG);
    if (listerr[0] != '\0') {
        gui_text(fd, NAME_X, LIST_Y + 4, C_ERR, listerr);
        return;
    }
    if (nentries == 0) {
        gui_text(fd, NAME_X, LIST_Y + 4, C_DIM, "(empty)");
        return;
    }
    for (int i = top; i < nentries && i < top + VIS_ROWS; i++) {
        draw_row(i);
    }
    if (truncated && top + VIS_ROWS >= nentries) {
        /* the cap was hit and its last entry is on screen: say so where
         * the size column of that row would be */
        gui_text(fd, SIZE_X, LIST_Y + (nentries - 1 - top) * ROW_H, C_DIM,
                 "(truncated)");
    }
}

static void draw_preview(void) {
    gui_fill(fd, PREV_X, LIST_Y, WIN_W - PREV_X, LIST_H, C_PANEL);
    gui_fill(fd, PREV_X - 1, LIST_Y, 1, LIST_H, C_BORDER);
    if (!prev_valid) {
        gui_text(fd, PREV_X + 8, LIST_Y + 4, C_DIM, "select a file to preview");
        return;
    }
    char hdr[96];
    strcpy(hdr, prev_name);
    sappend(hdr, sizeof(hdr), "  ");
    sappend_u64(hdr, sizeof(hdr), prev_size);
    sappend(hdr, sizeof(hdr), " B");
    gui_text(fd, PREV_X + 8, LIST_Y + 4, C_TEXT, hdr);
    if (prev_notfile) {
        gui_text(fd, PREV_X + 8, LIST_Y + 24, C_DIM, "(not a regular file)");
        return;
    }
    if (prev_err) {
        gui_text(fd, PREV_X + 8, LIST_Y + 24, C_DIM, "(read failed)");
        return;
    }
    int lines = (LIST_H - 24) / ROW_H;
    for (int li = 0; li < lines; li++) {
        int off = li * PREV_CHARS;
        if (off >= prev_len) {
            break;
        }
        int n = prev_len - off;
        if (n > PREV_CHARS) {
            n = PREV_CHARS;
        }
        gui_textn(fd, PREV_X + 8, LIST_Y + 24 + li * ROW_H, C_TEXT,
                  prev_buf + off, n);
    }
}

static void draw_pathbar(void) {
    gui_fill(fd, 0, 0, WIN_W, PATHBAR_H, C_BAR);
    gui_fill(fd, 0, PATHBAR_H - 1, WIN_W, 1, C_BORDER);
    gui_fill(fd, BTN_X, BTN_Y, BTN_W, BTN_H, C_BTN);
    gui_text(fd, BTN_X + 4, BTN_Y + 1, C_TEXT, "[ Up ]");
    gui_text(fd, PATH_X, 4, C_TEXT, cwd);
}

/* ---- state changes ---- */

static void show_listerr(const char *msg, const char *path) {
    strcpy(listerr, msg);
    sappend(listerr, sizeof(listerr), path);
}

static void set_title(void) {
    char t[PATH_MAX + 8];
    strcpy(t, "Files: ");
    sappend(t, sizeof(t), cwd);
    gui_set_title(fd, t);
}

/* List `path`; on failure keep the old directory and say why in the list */
static void load_dir(const char *path) {
    int dfd = open(path, O_RDONLY);
    if (dfd < 0) {
        nentries  = 0;
        truncated = 0;
        sel       = -1;
        top       = 0;
        prev_valid = 0;
        show_listerr("cannot open ", path);
        draw_pathbar(); /* also paints the first frame's path line */
        draw_list();
        draw_preview();
        return;
    }
    nentries  = 0;
    truncated = 0;
    for (uint32_t i = 0; ; i++) {
        struct malix_dirent de;
        if (nentries >= MAX_ENTRIES) {
            truncated = 1;
            break;
        }
        if (readdir(dfd, i, &de) <= 0) {
            break; /* negative = error, 0 = end of the directory */
        }
        strncpy(entries[nentries].name, de.name, NAME_MAX);
        entries[nentries].name[NAME_MAX - 1] = '\0';
        entries[nentries].type = de.type;
        entries[nentries].size = de.size;
        nentries++;
    }
    close(dfd);

    /* selection sort: directories before files, each group by name */
    for (int i = 0; i + 1 < nentries; i++) {
        int best = i;
        for (int j = i + 1; j < nentries; j++) {
            int jdir = (entries[j].type == FT_DIR);
            int bdir = (entries[best].type == FT_DIR);
            if ((jdir && !bdir) ||
                (jdir == bdir && strcmp(entries[j].name, entries[best].name) < 0)) {
                best = j;
            }
        }
        if (best != i) {
            char     tn[NAME_MAX];
            uint32_t tv;
            strcpy(tn, entries[i].name);
            strcpy(entries[i].name, entries[best].name);
            strcpy(entries[best].name, tn);
            tv = entries[i].type;
            entries[i].type = entries[best].type;
            entries[best].type = tv;
            tv = entries[i].size;
            entries[i].size = entries[best].size;
            entries[best].size = tv;
        }
    }

    strcpy(cwd, path);
    sel        = -1;
    top        = 0;
    listerr[0] = '\0';
    prev_valid = 0;
    set_title();
    draw_pathbar();
    draw_list();
    draw_preview();
}

/* Read the file behind row i into the preview buffer */
static void load_preview(int i) {
    struct fentry *e = &entries[i];
    prev_valid   = 1;
    prev_err     = 0;
    prev_notfile = 0;
    prev_len     = 0;
    prev_size    = e->size;
    strcpy(prev_name, e->name);
    if (e->type != FT_FILE) {
        prev_notfile = 1;
        draw_preview();
        return;
    }
    char path[PATH_MAX];
    if (join_path(path, cwd, e->name) < 0) {
        prev_err = 1;
        draw_preview();
        return;
    }
    int f = open(path, O_RDONLY);
    if (f < 0) {
        prev_err = 1;
    } else {
        while (prev_len < PREV_MAX) {
            ssize_t n = read(f, prev_buf + prev_len,
                             (size_t)(PREV_MAX - prev_len));
            if (n < 0) {
                prev_err = 1; /* failed mid-way: show what was read */
                break;
            }
            if (n == 0) {
                break;
            }
            prev_len += (int)n;
        }
        close(f);
    }
    /* every byte that is not printable ASCII becomes '.' */
    for (int k = 0; k < prev_len; k++) {
        uint8_t c = (uint8_t)prev_buf[k];
        if (c < 0x20 || c > 0x7E) {
            prev_buf[k] = '.';
        }
    }
    draw_preview();
}

static void enter_row(int i) {
    char path[PATH_MAX];
    if (join_path(path, cwd, entries[i].name) < 0) {
        show_listerr("path too long: ", entries[i].name);
        draw_list();
        return;
    }
    load_dir(path);
}

static void go_up(void) {
    if (strcmp(cwd, "/") == 0) {
        return;
    }
    parent_of(cwd);
    load_dir(cwd);
}

/* ---- navigation ---- */

static void clamp_top(void) {
    if (top > nentries - VIS_ROWS) {
        top = nentries - VIS_ROWS;
    }
    if (top < 0) {
        top = 0;
    }
}

static void scroll_list(int delta) {
    if (nentries <= VIS_ROWS) {
        return; /* everything is visible already */
    }
    int old = top;
    top += delta;
    clamp_top();
    if (top != old) {
        draw_list();
    }
}

/* Move the selection to row i, scrolling it into view */
static void move_sel(int i) {
    if (nentries == 0) {
        return;
    }
    if (i < 0) {
        i = 0;
    }
    if (i > nentries - 1) {
        i = nentries - 1;
    }
    if (i == sel) {
        return;
    }
    int old = sel;
    sel = i;
    if (sel < top) {
        top = sel;
    }
    if (sel >= top + VIS_ROWS) {
        top = sel - VIS_ROWS + 1;
    }
    clamp_top();
    /* repaint the two affected rows; the old one may have scrolled out */
    if (old >= top && old < top + VIS_ROWS) {
        draw_row(old);
    }
    draw_row(sel);
}

static void open_sel(void) {
    if (sel < 0) {
        return;
    }
    if (entries[sel].type == FT_DIR) {
        enter_row(sel);
    } else {
        load_preview(sel);
    }
}

static void key_event(int32_t code, int32_t b) {
    if (!focused || b == 0) {
        return; /* the focused window gets keys; b == 0 is the release */
    }
    switch (code) {
    case KEY_UP:        move_sel(sel - 1);        break;
    case KEY_DOWN:      move_sel(sel + 1);        break;
    case KEY_PAGEUP:    move_sel(sel - VIS_ROWS); break;
    case KEY_PAGEDOWN:  move_sel(sel + VIS_ROWS); break;
    case KEY_HOME:      move_sel(0);              break;
    case KEY_END:       move_sel(nentries - 1);   break;
    case KEY_ENTER:     open_sel();               break;
    case KEY_BACKSPACE: go_up();                  break;
    default:            break;
    }
}

static void button_event(int32_t a, int32_t b) {
    if (a != 1 || b != 1) {
        return; /* left button press only */
    }
    if (mx >= BTN_X && mx < BTN_X + BTN_W && my >= BTN_Y && my < BTN_Y + BTN_H) {
        go_up();
        return;
    }
    if (my >= LIST_Y && mx < LIST_W) {
        int row = (my - LIST_Y) / ROW_H;
        int i   = top + row;
        if (row < VIS_ROWS && i < nentries) {
            move_sel(i);
            if (entries[i].type == FT_DIR) {
                enter_row(i);
            } else {
                load_preview(i);
            }
        }
    }
}

int main(int argc, char **argv) {
    const char *start = (argc > 1) ? argv[1] : "/";
    if (strlen(start) >= PATH_MAX) {
        dprintf(STDERR_FILENO, "gfile: path too long\n");
        return 1;
    }
    fd = gui_connect();
    if (fd < 0) {
        dprintf(STDERR_FILENO, "gfile: no desktop (%s)\n", GUI_SOCKET);
        return 1;
    }
    entries  = (struct fentry *)malloc(sizeof(struct fentry) * MAX_ENTRIES);
    prev_buf = (char *)malloc(PREV_MAX);
    if (entries == NULL || prev_buf == NULL) {
        dprintf(STDERR_FILENO, "gfile: out of memory\n");
        gui_close(fd);
        return 1;
    }
    char title[PATH_MAX + 8];
    strcpy(title, "Files: ");
    sappend(title, sizeof(title), start);
    if (gui_window(fd, WIN_W, WIN_H, title) < 0) {
        dprintf(STDERR_FILENO, "gfile: lost the desktop\n");
        gui_close(fd);
        return 1;
    }
    strcpy(cwd, start);
    load_dir(start); /* sets the title and paints the whole first frame */

    for (;;) {
        struct pollfd pfd;
        pfd.fd      = fd;
        pfd.events  = POLLIN;
        pfd.revents = 0;
        int n = poll(&pfd, 1, 2000); /* block; wake at most every 2 s */
        if (n < 0) {
            if (n == -EINTR) {
                continue;
            }
            dprintf(STDERR_FILENO, "gfile: poll failed\n");
            gui_close(fd);
            return 1;
        }
        if (n == 0) {
            /* A desktop that exited without closing the connection would
             * leave this socket silent forever: probe with a zero-sized
             * fill, whose send fails once the peer is gone */
            if (gui_fill(fd, 0, 0, 0, 0, 0) < 0) {
                break;
            }
            continue;
        }
        if (!(pfd.revents & POLLIN)) {
            break; /* POLLHUP/POLLERR: the desktop is gone */
        }
        struct gui_event ev[16];
        int ne = gui_events(fd, ev, 16);
        if (ne < 0) {
            break; /* end of file: the desktop is gone */
        }
        int quit = 0;
        for (int i = 0; i < ne && quit == 0; i++) {
            switch (ev[i].type) {
            case GUI_EV_KEY:    key_event(ev[i].a, ev[i].b); break;
            case GUI_EV_CHAR:   break; /* no text input here */
            case GUI_EV_MOUSE:  mx = ev[i].a; my = ev[i].b; break;
            case GUI_EV_BUTTON: button_event(ev[i].a, ev[i].b); break;
            case GUI_EV_WHEEL:  scroll_list(ev[i].a > 0 ? -3 : 3); break;
            case GUI_EV_FOCUS:  focused = (ev[i].a != 0); break;
            case GUI_EV_CLOSE:  quit = 1; break;
            case GUI_EV_ERR:
                dprintf(STDERR_FILENO, "gfile: window error %d\n", ev[i].a);
                gui_close(fd);
                return 1;
            default: break;
            }
        }
        if (quit) {
            gui_close(fd);
            return 0; /* the user closed the window */
        }
    }
    dprintf(STDERR_FILENO, "gfile: desktop gone\n");
    gui_close(fd);
    return 0;
}
