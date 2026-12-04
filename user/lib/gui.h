#ifndef MALIX_GUI_H
#define MALIX_GUI_H

#include <stdint.h>

/* Client side of the Malix desktop (/bin/desktop).  A window belongs to one
 * program; the desktop draws on its behalf and sends it the keyboard and
 * pointer events of that window.
 *
 * A client connects to the running desktop, creates its window and sends
 * drawing requests (FILL, TEXT) in 32x32-bit request records; coordinates
 * are pixels from the top-left corner of the window's client area. */

#define GUI_SOCKET "/tmp/.malix-gui"

/* Text is the desktop's bitmap font: ASCII 0x20..0x7E, GUI_FONT_W x
 * GUI_FONT_H pixels per character.  Colours are 0x00RRGGBB. */
#define GUI_FONT_W 8
#define GUI_FONT_H 16
#define GUI_RGB(r, g, b) \
    ((((uint32_t)(r) & 0xFFu) << 16) | (((uint32_t)(g) & 0xFFu) << 8) | ((uint32_t)(b) & 0xFFu))

#define GUI_TITLE_MAX 64
#define GUI_TEXT_MAX  4096

/* Requests, client to desktop: a gui_req record; GUI_WIN_NEW, GUI_WIN_TITLE
 * and GUI_TEXT are followed by `len` more bytes. */
#define GUI_WIN_NEW   1u /* a=w, b=h; then GUI_TITLE_MAX bytes of title */
#define GUI_WIN_TITLE 2u /* then GUI_TITLE_MAX bytes of title */
#define GUI_WIN_CLOSE 3u
#define GUI_FILL      4u /* a=x, b=y, c=w, d=h, color */
#define GUI_TEXT      5u /* a=x, b=y, len=n, color; then n bytes */

struct gui_req {
    uint32_t op;
    int32_t  a;
    int32_t  b;
    int32_t  c;
    int32_t  d;
    uint32_t len;
    uint32_t color;
    uint32_t reserved;
};

/* Events, desktop to client: a gui_event record each */
#define GUI_EV_KEY    1u /* a = Linux key code, b = 1 down / 0 up / 2 repeat */
#define GUI_EV_CHAR   2u /* a = character; a control character for a Ctrl combo */
#define GUI_EV_MOUSE  3u /* a = x, b = y, pixels from the window's corner */
#define GUI_EV_BUTTON 4u /* a = 1 left / 2 middle / 3 right, b = 1 down / 0 up */
#define GUI_EV_WHEEL  5u /* a = +1 up / -1 down */
#define GUI_EV_FOCUS  6u /* a = 1 the window has the keyboard / 0 it lost it */
#define GUI_EV_CLOSE  7u /* the user closed the window: exit */
#define GUI_EV_ERR    8u /* a = errno: the window could not be created; exit */

struct gui_event {
    uint32_t type;
    int32_t  a;
    int32_t  b;
    int32_t  c;
};

/* Connection to the desktop: the socket, or a negative errno (-ECONNREFUSED
 * when no desktop runs). */
int  gui_connect(void);
void gui_close(int fd);

/* Window: drawn at a place of the desktop's choosing.  Requests are
 * asynchronous; a desktop that cannot create the window answers with
 * GUI_EV_ERR and closes the connection. */
int  gui_window(int fd, int w, int h, const char *title);
int  gui_set_title(int fd, const char *title);

/* Drawing: a rectangle in one colour, a run of text with its top-left
 * corner at (x, y).  Both are clipped to the window. */
int  gui_fill(int fd, int x, int y, int w, int h, uint32_t color);
int  gui_text(int fd, int x, int y, uint32_t color, const char *s);
int  gui_textn(int fd, int x, int y, uint32_t color, const char *s, int n);

/* The events waiting, at most max of them, in ev; 0 when none, a negative
 * errno when the desktop is gone.  Use poll(fd, POLLIN) to wait. */
int  gui_events(int fd, struct gui_event *ev, int max);

#endif /* MALIX_GUI_H */
