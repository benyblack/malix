#include "ulibc.h"

#define MODE_NORMAL 0
#define MODE_INSERT 1
#define MODE_CMD    2

#define SCREEN_ROWS 22

struct line {
    char  *data;
    size_t len;
    size_t cap;
};

struct editor {
    struct line *lines;
    size_t       nlines;
    size_t       cap_lines;
    size_t       cx;
    size_t       cy;
    size_t       row_off;
    int          mode;
    bool         dirty;
    bool         quit;
    bool         headless;
    bool         prev_cr;
    char         pending_op;
    char         cmdbuf[128];
    size_t       cmdlen;
    char         statusmsg[128];
    char         filename[PATH_MAX];
};

static bool line_ensure(struct line *ln, size_t need) {
    if (need <= ln->cap) {
        return true;
    }
    size_t ncap = ln->cap ? ln->cap : 32;
    while (ncap < need) {
        ncap *= 2;
    }
    char *nd = (char *)realloc(ln->data, ncap);
    if (!nd) {
        return false;
    }
    ln->data = nd;
    ln->cap = ncap;
    return true;
}

static bool line_init(struct line *ln, const char *text, size_t len) {
    ln->data = NULL;
    ln->len = 0;
    ln->cap = 0;
    if (!line_ensure(ln, len + 1)) {
        return false;
    }
    if (len > 0 && text) {
        memcpy(ln->data, text, len);
    }
    ln->data[len] = '\0';
    ln->len = len;
    return true;
}

static void line_free(struct line *ln) {
    if (ln->data) {
        free(ln->data);
        ln->data = NULL;
    }
    ln->len = 0;
    ln->cap = 0;
}

static bool ed_ensure_lines(struct editor *ed, size_t need) {
    if (need <= ed->cap_lines) {
        return true;
    }
    size_t ncap = ed->cap_lines ? ed->cap_lines : 16;
    while (ncap < need) {
        ncap *= 2;
    }
    struct line *nl = (struct line *)realloc(ed->lines, ncap * sizeof(struct line));
    if (!nl) {
        return false;
    }
    ed->lines = nl;
    ed->cap_lines = ncap;
    return true;
}

static bool ed_insert_line(struct editor *ed, size_t idx, const char *text, size_t len) {
    if (idx > ed->nlines) {
        idx = ed->nlines;
    }
    if (!ed_ensure_lines(ed, ed->nlines + 1)) {
        return false;
    }
    if (idx < ed->nlines) {
        memmove(&ed->lines[idx + 1], &ed->lines[idx],
                (ed->nlines - idx) * sizeof(struct line));
    }
    if (!line_init(&ed->lines[idx], text, len)) {
        if (idx < ed->nlines) {
            memmove(&ed->lines[idx], &ed->lines[idx + 1],
                    (ed->nlines - idx) * sizeof(struct line));
        }
        return false;
    }
    ed->nlines++;
    return true;
}

static void ed_delete_line(struct editor *ed, size_t idx) {
    if (idx >= ed->nlines) {
        return;
    }
    if (ed->nlines == 1) {
        ed->lines[0].len = 0;
        if (ed->lines[0].data) {
            ed->lines[0].data[0] = '\0';
        }
        ed->cx = 0;
        ed->cy = 0;
        ed->dirty = true;
        return;
    }
    line_free(&ed->lines[idx]);
    if (idx + 1 < ed->nlines) {
        memmove(&ed->lines[idx], &ed->lines[idx + 1],
                (ed->nlines - idx - 1) * sizeof(struct line));
    }
    ed->nlines--;
    if (ed->cy >= ed->nlines) {
        ed->cy = ed->nlines - 1;
    }
    if (ed->cx > ed->lines[ed->cy].len) {
        ed->cx = ed->lines[ed->cy].len;
    }
    ed->dirty = true;
}

static void ed_clamp_cursor(struct editor *ed) {
    if (ed->nlines == 0) {
        ed->cy = 0;
        ed->cx = 0;
        return;
    }
    if (ed->cy >= ed->nlines) {
        ed->cy = ed->nlines - 1;
    }
    size_t len = ed->lines[ed->cy].len;
    if (ed->mode == MODE_INSERT) {
        if (ed->cx > len) {
            ed->cx = len;
        }
    } else {
        if (len == 0) {
            ed->cx = 0;
        } else if (ed->cx >= len) {
            ed->cx = len - 1;
        }
    }
}

static void ed_insert_char(struct editor *ed, char c) {
    struct line *ln = &ed->lines[ed->cy];
    if (!line_ensure(ln, ln->len + 2)) {
        return;
    }
    if (ed->cx > ln->len) {
        ed->cx = ln->len;
    }
    memmove(ln->data + ed->cx + 1, ln->data + ed->cx, ln->len - ed->cx + 1);
    ln->data[ed->cx] = c;
    ln->len++;
    ed->cx++;
    ed->dirty = true;
}

static void ed_insert_newline(struct editor *ed) {
    struct line *ln = &ed->lines[ed->cy];
    if (ed->cx > ln->len) {
        ed->cx = ln->len;
    }
    size_t tail_len = ln->len - ed->cx;
    if (!ed_insert_line(ed, ed->cy + 1, ln->data + ed->cx, tail_len)) {
        return;
    }
    /* Re-fetch ln since ed->lines may have been reallocated */
    ln = &ed->lines[ed->cy];
    ln->len = ed->cx;
    ln->data[ln->len] = '\0';
    ed->cy++;
    ed->cx = 0;
    ed->dirty = true;
}

static void ed_backspace(struct editor *ed) {
    if (ed->cx > 0) {
        struct line *ln = &ed->lines[ed->cy];
        memmove(ln->data + ed->cx - 1, ln->data + ed->cx, ln->len - ed->cx + 1);
        ln->len--;
        ed->cx--;
        ed->dirty = true;
    } else if (ed->cy > 0) {
        struct line *prev = &ed->lines[ed->cy - 1];
        struct line *cur  = &ed->lines[ed->cy];
        size_t old_prev_len = prev->len;
        if (!line_ensure(prev, prev->len + cur->len + 1)) {
            return;
        }
        memcpy(prev->data + prev->len, cur->data, cur->len + 1);
        prev->len += cur->len;
        ed_delete_line(ed, ed->cy);
        ed->cy--;
        ed->cx = old_prev_len;
        ed->dirty = true;
    }
}

static void ed_delete_char_under(struct editor *ed) {
    struct line *ln = &ed->lines[ed->cy];
    if (ed->cx >= ln->len) {
        return;
    }
    memmove(ln->data + ed->cx, ln->data + ed->cx + 1, ln->len - ed->cx);
    ln->len--;
    if (ed->cx > 0 && ed->cx >= ln->len) {
        ed->cx = ln->len > 0 ? ln->len - 1 : 0;
    }
    ed->dirty = true;
}

static void ed_load(struct editor *ed, const char *path) {
    strncpy(ed->filename, path, sizeof(ed->filename) - 1);
    ed->filename[sizeof(ed->filename) - 1] = '\0';

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        ed_insert_line(ed, 0, "", 0);
        strcpy(ed->statusmsg, "[New File]");
        return;
    }

    size_t cap = 512;
    size_t total = 0;
    char *raw = (char *)malloc(cap);
    if (!raw) {
        close(fd);
        ed_insert_line(ed, 0, "", 0);
        return;
    }

    for (;;) {
        if (total + 256 > cap) {
            cap *= 2;
            char *nr = (char *)realloc(raw, cap);
            if (!nr) {
                break;
            }
            raw = nr;
        }
        ssize_t n = read(fd, raw + total, 256);
        if (n <= 0) {
            break;
        }
        total += (size_t)n;
    }
    close(fd);

    if (total == 0) {
        ed_insert_line(ed, 0, "", 0);
    } else {
        size_t start = 0;
        for (size_t i = 0; i < total; i++) {
            if (raw[i] == '\n') {
                size_t len = i - start;
                if (len > 0 && raw[start + len - 1] == '\r') {
                    len--;
                }
                ed_insert_line(ed, ed->nlines, raw + start, len);
                start = i + 1;
            }
        }
        if (start < total) {
            size_t len = total - start;
            if (len > 0 && raw[start + len - 1] == '\r') {
                len--;
            }
            ed_insert_line(ed, ed->nlines, raw + start, len);
        }
        if (ed->nlines == 0) {
            ed_insert_line(ed, 0, "", 0);
        }
    }

    free(raw);
    strcpy(ed->statusmsg, "Loaded");
}

static bool ed_save(struct editor *ed, const char *override_path) {
    const char *target = (override_path && *override_path) ? override_path : ed->filename;
    if (!target || !*target) {
        strcpy(ed->statusmsg, "No file name");
        return false;
    }
    if (override_path && *override_path) {
        strncpy(ed->filename, override_path, sizeof(ed->filename) - 1);
        ed->filename[sizeof(ed->filename) - 1] = '\0';
    }

    int fd = open(target, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        strcpy(ed->statusmsg, "Cannot open file for writing");
        return false;
    }

    for (size_t i = 0; i < ed->nlines; i++) {
        if (ed->lines[i].len > 0) {
            if (write(fd, ed->lines[i].data, ed->lines[i].len) < 0) {
                close(fd);
                strcpy(ed->statusmsg, "Write failed");
                return false;
            }
        }
        char nl = '\n';
        if (write(fd, &nl, 1) < 0) {
            close(fd);
            strcpy(ed->statusmsg, "Write failed");
            return false;
        }
    }
    close(fd);
    ed->dirty = false;
    strcpy(ed->statusmsg, "Written");
    return true;
}

static void ed_exec_cmd(struct editor *ed) {
    char *cmd = ed->cmdbuf;
    while (*cmd == ' ' || *cmd == '\t') {
        cmd++;
    }
    if (strcmp(cmd, "q") == 0) {
        if (ed->dirty) {
            strcpy(ed->statusmsg, "Unsaved changes (use :q! or :wq)");
        } else {
            ed->quit = true;
        }
    } else if (strcmp(cmd, "q!") == 0) {
        ed->quit = true;
    } else if (strcmp(cmd, "w") == 0) {
        ed_save(ed, NULL);
    } else if (strncmp(cmd, "w ", 2) == 0) {
        char *arg = cmd + 2;
        while (*arg == ' ' || *arg == '\t') arg++;
        ed_save(ed, arg);
    } else if (strcmp(cmd, "wq") == 0 || strcmp(cmd, "x") == 0) {
        if (ed_save(ed, NULL)) {
            ed->quit = true;
        }
    } else if (strcmp(cmd, "wq!") == 0) {
        ed_save(ed, NULL);
        ed->quit = true;
    } else if (*cmd != '\0') {
        strcpy(ed->statusmsg, "Unknown command");
    }
}

static void ed_process_key(struct editor *ed, char c) {
    if (c == '\n' && ed->prev_cr) {
        ed->prev_cr = false;
        return;
    }
    ed->prev_cr = (c == '\r');

    if (ed->mode == MODE_INSERT) {
        if (c == 0x1b) {
            ed->mode = MODE_NORMAL;
            if (ed->cx > 0) {
                ed->cx--;
            }
            ed_clamp_cursor(ed);
            ed->statusmsg[0] = '\0';
            return;
        }
        if (c == '\r' || c == '\n') {
            ed_insert_newline(ed);
            return;
        }
        if (c == 0x7f || c == '\b') {
            ed_backspace(ed);
            return;
        }
        if ((c >= 0x20 && c < 0x7f) || c == '\t') {
            ed_insert_char(ed, c);
        }
        return;
    }

    if (ed->mode == MODE_CMD) {
        if (c == 0x1b) {
            ed->mode = MODE_NORMAL;
            ed->cmdlen = 0;
            ed->cmdbuf[0] = '\0';
            return;
        }
        if (c == '\r' || c == '\n') {
            ed->cmdbuf[ed->cmdlen] = '\0';
            ed->mode = MODE_NORMAL;
            ed_exec_cmd(ed);
            ed->cmdlen = 0;
            ed->cmdbuf[0] = '\0';
            return;
        }
        if (c == 0x7f || c == '\b') {
            if (ed->cmdlen > 0) {
                ed->cmdlen--;
                ed->cmdbuf[ed->cmdlen] = '\0';
            } else {
                ed->mode = MODE_NORMAL;
            }
            return;
        }
        if (c >= 0x20 && c < 0x7f && ed->cmdlen + 1 < sizeof(ed->cmdbuf)) {
            ed->cmdbuf[ed->cmdlen++] = c;
            ed->cmdbuf[ed->cmdlen] = '\0';
        }
        return;
    }

    /* MODE_NORMAL */
    if (c == 0x1b) {
        ed->pending_op = 0;
        return;
    }

    if (ed->pending_op == 'd') {
        ed->pending_op = 0;
        if (c == 'd') {
            ed_delete_line(ed, ed->cy);
            ed_clamp_cursor(ed);
            return;
        }
    }

    switch (c) {
    case 'h':
        if (ed->cx > 0) ed->cx--;
        break;
    case 'l':
        if (ed->lines[ed->cy].len > 0 && ed->cx + 1 < ed->lines[ed->cy].len) {
            ed->cx++;
        }
        break;
    case 'j':
        if (ed->cy + 1 < ed->nlines) {
            ed->cy++;
            ed_clamp_cursor(ed);
        }
        break;
    case 'k':
        if (ed->cy > 0) {
            ed->cy--;
            ed_clamp_cursor(ed);
        }
        break;
    case '0':
        ed->cx = 0;
        break;
    case '$':
        ed->cx = ed->lines[ed->cy].len > 0 ? ed->lines[ed->cy].len - 1 : 0;
        break;
    case 'i':
        ed->mode = MODE_INSERT;
        strcpy(ed->statusmsg, "-- INSERT --");
        break;
    case 'I':
        ed->cx = 0;
        ed->mode = MODE_INSERT;
        strcpy(ed->statusmsg, "-- INSERT --");
        break;
    case 'a':
        if (ed->cx < ed->lines[ed->cy].len) {
            ed->cx++;
        }
        ed->mode = MODE_INSERT;
        strcpy(ed->statusmsg, "-- INSERT --");
        break;
    case 'A':
        ed->cx = ed->lines[ed->cy].len;
        ed->mode = MODE_INSERT;
        strcpy(ed->statusmsg, "-- INSERT --");
        break;
    case 'o':
        if (ed_insert_line(ed, ed->cy + 1, "", 0)) {
            ed->cy++;
            ed->cx = 0;
            ed->dirty = true;
            ed->mode = MODE_INSERT;
            strcpy(ed->statusmsg, "-- INSERT --");
        }
        break;
    case 'O':
        if (ed_insert_line(ed, ed->cy, "", 0)) {
            ed->cx = 0;
            ed->dirty = true;
            ed->mode = MODE_INSERT;
            strcpy(ed->statusmsg, "-- INSERT --");
        }
        break;
    case 'x':
        ed_delete_char_under(ed);
        break;
    case 'd':
        ed->pending_op = 'd';
        break;
    case ':':
        ed->mode = MODE_CMD;
        ed->cmdlen = 0;
        ed->cmdbuf[0] = '\0';
        break;
    default:
        break;
    }
}

static void ed_draw(struct editor *ed) {
    if (ed->headless) {
        return;
    }
    if (ed->cy < ed->row_off) {
        ed->row_off = ed->cy;
    } else if (ed->cy >= ed->row_off + SCREEN_ROWS) {
        ed->row_off = ed->cy - SCREEN_ROWS + 1;
    }

    printf("\x1b[2J\x1b[H");
    for (size_t row = 0; row < SCREEN_ROWS; row++) {
        size_t idx = ed->row_off + row;
        if (idx < ed->nlines) {
            if (ed->lines[idx].len > 0) {
                write(STDOUT_FILENO, ed->lines[idx].data, ed->lines[idx].len);
            }
        } else {
            putchar('~');
        }
        printf("\x1b[K\n");
    }

    const char *mstr = (ed->mode == MODE_INSERT) ? "INSERT" :
                       (ed->mode == MODE_CMD)    ? "COMMAND" : "NORMAL";
    printf("-- %s -- %s%s [L%lu/%lu C%lu]\x1b[K\n",
           mstr,
           ed->filename[0] ? ed->filename : "[No Name]",
           ed->dirty ? " [+]" : "",
           (unsigned long)(ed->cy + 1),
           (unsigned long)ed->nlines,
           (unsigned long)(ed->cx + 1));

    if (ed->mode == MODE_CMD) {
        printf(":%s\x1b[K", ed->cmdbuf);
    } else {
        printf("%s\x1b[K", ed->statusmsg);
        size_t srow = (ed->cy - ed->row_off) + 1;
        size_t scol = ed->cx + 1;
        printf("\x1b[%lu;%luH", (unsigned long)srow, (unsigned long)scol);
    }
}

static void ed_run_script(struct editor *ed, const char *script) {
    for (const char *p = script; *p && !ed->quit; p++) {
        char c = *p;
        if (c == '\\' && p[1] != '\0') {
            p++;
            if (*p == 'e') {
                c = 0x1b;
            } else if (*p == 'n') {
                c = '\n';
            } else if (*p == 'r') {
                c = '\r';
            } else if (*p == 't') {
                c = '\t';
            } else if (*p == '\\') {
                c = '\\';
            } else {
                c = *p;
            }
        }
        ed_process_key(ed, c);
    }
}

static void ed_cleanup(struct editor *ed) {
    for (size_t i = 0; i < ed->nlines; i++) {
        line_free(&ed->lines[i]);
    }
    if (ed->lines) {
        free(ed->lines);
        ed->lines = NULL;
    }
    ed->nlines = 0;
    ed->cap_lines = 0;
}

int main(int argc, char **argv) {
    const char *script = NULL;
    const char *file = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            script = argv[++i];
        } else if (!file) {
            file = argv[i];
        } else {
            dprintf(STDERR_FILENO, "usage: vi [-c <cmds>] <file>\n");
            return 1;
        }
    }

    if (!file) {
        dprintf(STDERR_FILENO, "usage: vi [-c <cmds>] <file>\n");
        return 1;
    }

    struct editor ed;
    memset(&ed, 0, sizeof(ed));
    ed.mode = MODE_NORMAL;
    ed.headless = (script != NULL);

    ed_load(&ed, file);

    if (script) {
        ed_run_script(&ed, script);
        ed_cleanup(&ed);
        return 0;
    }

    ed_draw(&ed);
    while (!ed.quit) {
        char ch = 0;
        ssize_t n = read(STDIN_FILENO, &ch, 1);
        if (n <= 0) {
            break;
        }
        ed_process_key(&ed, ch);
        if (!ed.quit) {
            ed_draw(&ed);
        }
    }

    printf("\x1b[%d;1H\n", SCREEN_ROWS + 2);
    ed_cleanup(&ed);
    return 0;
}
