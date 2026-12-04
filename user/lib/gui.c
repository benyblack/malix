#include "ulibc.h"
#include "gui.h"

/* Client side of the desktop protocol (gui.h): requests go out as fixed
 * records over the socket, events come back as fixed records; one partial
 * event at most is held back until its rest arrives. */

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len);
        if (n < 0) {
            return (int)n;
        }
        if (n == 0) {
            return -EPIPE;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int gui_request(int fd, uint32_t op, int32_t a, int32_t b, int32_t c, int32_t d,
                       uint32_t color, const void *payload, uint32_t len) {
    struct gui_req r;
    memset(&r, 0, sizeof(r));
    r.op    = op;
    r.a     = a;
    r.b     = b;
    r.c     = c;
    r.d     = d;
    r.len   = len;
    r.color = color;
    int rc = send_all(fd, &r, sizeof(r));
    if (rc == 0 && len > 0) {
        rc = send_all(fd, payload, len);
    }
    return rc;
}

static void pack_title(uint8_t dst[GUI_TITLE_MAX], const char *title) {
    memset(dst, 0, GUI_TITLE_MAX);
    if (!title) {
        return;
    }
    for (uint32_t i = 0; i < GUI_TITLE_MAX - 1 && title[i]; i++) {
        dst[i] = (uint8_t)title[i];
    }
}

int gui_connect(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return fd;
    }
    int rc = connect_path(fd, GUI_SOCKET);
    if (rc < 0) {
        close(fd);
        return rc;
    }
    return fd;
}

void gui_close(int fd) {
    if (fd >= 0) {
        close(fd);
    }
}

int gui_window(int fd, int w, int h, const char *title) {
    uint8_t t[GUI_TITLE_MAX];
    pack_title(t, title);
    return gui_request(fd, GUI_WIN_NEW, w, h, 0, 0, 0, t, sizeof(t));
}

int gui_set_title(int fd, const char *title) {
    uint8_t t[GUI_TITLE_MAX];
    pack_title(t, title);
    return gui_request(fd, GUI_WIN_TITLE, 0, 0, 0, 0, 0, t, sizeof(t));
}

int gui_fill(int fd, int x, int y, int w, int h, uint32_t color) {
    return gui_request(fd, GUI_FILL, x, y, w, h, color, NULL, 0);
}

int gui_text(int fd, int x, int y, uint32_t color, const char *s) {
    return gui_textn(fd, x, y, color, s, s ? (int)strlen(s) : 0);
}

int gui_textn(int fd, int x, int y, uint32_t color, const char *s, int n) {
    if (n < 0) {
        n = 0;
    }
    if (n > GUI_TEXT_MAX) {
        n = GUI_TEXT_MAX;
    }
    return gui_request(fd, GUI_TEXT, x, y, n, 0, color, s, (uint32_t)n);
}

int gui_events(int fd, struct gui_event *ev, int max) {
    /* The head of an event cut in two by the socket's buffer */
    static uint8_t  head[sizeof(struct gui_event)];
    static uint32_t head_len;

    if (max <= 0) {
        return 0;
    }
    uint32_t want = (uint32_t)max * sizeof(struct gui_event);
    ssize_t n;
    if (head_len > 0 && head_len < sizeof(head)) {
        n = recv(fd, head + head_len, sizeof(head) - head_len);
    } else {
        n = recv(fd, ev, want);
    }
    if (n < 0) {
        return (int)n;
    }
    if (n == 0) {
        return -EPIPE; /* the desktop closed the connection */
    }
    if (head_len > 0) {
        head_len += (uint32_t)n;
        if (head_len < sizeof(head)) {
            return 0; /* still incomplete */
        }
        memcpy(ev, head, sizeof(head));
        head_len = 0;
        return 1;
    }
    uint32_t whole = (uint32_t)n / sizeof(struct gui_event);
    uint32_t rest  = (uint32_t)n - whole * sizeof(struct gui_event);
    if (rest > 0) {
        memcpy(head, (const uint8_t *)ev + whole * sizeof(struct gui_event), rest);
        head_len = rest;
    }
    return (int)whole;
}
