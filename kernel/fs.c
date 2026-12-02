#include "fs.h"
#include "arch.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "proc.h"
#include "uart.h"

static struct inode inodes[MAX_INODES];
static struct file  files[MAX_FILES];
static struct pipe  pipes[MAX_PIPES];
static struct inode *root_inode;
static uint32_t next_ino = 1;

static struct inode *alloc_inode(uint32_t type, const char *name, struct inode *parent) {
    for (int i = 0; i < MAX_INODES; i++) {
        if (inodes[i].type == FT_NONE) {
            struct inode *in = &inodes[i];
            memset(in, 0, sizeof(*in));
            in->ino = next_ino++;
            in->type = type;
            strncpy(in->name, name, NAME_MAX - 1);
            in->parent = parent ? parent : in;
            if (parent && parent != in) {
                in->next_sibling = parent->first_child;
                parent->first_child = in;
            }
            return in;
        }
    }
    return NULL;
}

static struct inode *find_child(struct inode *dir, const char *name) {
    if (!dir || dir->type != FT_DIR) {
        return NULL;
    }
    if (strcmp(name, ".") == 0) {
        return dir;
    }
    if (strcmp(name, "..") == 0) {
        return dir->parent ? dir->parent : dir;
    }
    for (struct inode *c = dir->first_child; c; c = c->next_sibling) {
        if (strcmp(c->name, name) == 0) {
            return c;
        }
    }
    return NULL;
}

static void free_inode_pages(struct inode *in) {
    for (uint32_t i = 0; i < in->num_pages; i++) {
        if (in->pages[i]) {
            pfree(in->pages[i]);
            in->pages[i] = NULL;
        }
    }
    in->num_pages = 0;
    in->size = 0;
}

static struct file *alloc_file(void) {
    for (int i = 0; i < MAX_FILES; i++) {
        if (files[i].refcnt == 0) {
            memset(&files[i], 0, sizeof(files[i]));
            files[i].refcnt = 1;
            return &files[i];
        }
    }
    return NULL;
}

/* Split next path component; returns updated cursor and copies token into name */
static const char *next_component(const char *p, char *name) {
    while (*p == '/') {
        p++;
    }
    if (*p == '\0') {
        name[0] = '\0';
        return p;
    }
    size_t i = 0;
    while (*p && *p != '/') {
        if (i < NAME_MAX - 1) {
            name[i++] = *p;
        }
        p++;
    }
    name[i] = '\0';
    while (*p == '/') {
        p++;
    }
    return p;
}

struct inode *fs_root(void) {
    return root_inode;
}

struct inode *fs_resolve(struct inode *cwd, const char *path) {
    if (!path || !*path) {
        return NULL;
    }
    struct inode *cur = (path[0] == '/') ? root_inode : (cwd ? cwd : root_inode);
    char comp[NAME_MAX];
    const char *p = path;

    while (*p) {
        p = next_component(p, comp);
        if (comp[0] == '\0') {
            break;
        }
        cur = find_child(cur, comp);
        if (!cur) {
            return NULL;
        }
    }
    return cur;
}

static struct inode *resolve_parent(struct inode *cwd, const char *path, char *leaf_out) {
    if (!path || !*path) {
        return NULL;
    }
    struct inode *cur = (path[0] == '/') ? root_inode : (cwd ? cwd : root_inode);
    char comp[NAME_MAX];
    const char *p = path;

    while (*p) {
        p = next_component(p, comp);
        if (comp[0] == '\0') {
            return NULL;
        }
        if (*p == '\0') {
            strcpy(leaf_out, comp);
            return cur;
        }
        cur = find_child(cur, comp);
        if (!cur || cur->type != FT_DIR) {
            return NULL;
        }
    }
    return NULL;
}

int fs_get_path(struct inode *dir, char *buf, size_t size) {
    if (!dir || !buf || size < 2) {
        return -EINVAL;
    }
    if (dir == root_inode) {
        buf[0] = '/';
        buf[1] = '\0';
        return 0;
    }

    const char *parts[32];
    int depth = 0;
    struct inode *cur = dir;
    while (cur != root_inode && depth < 32) {
        parts[depth++] = cur->name;
        cur = cur->parent;
    }

    size_t pos = 0;
    for (int i = depth - 1; i >= 0; i--) {
        size_t len = strlen(parts[i]);
        if (pos + 1 + len >= size) {
            return -EINVAL;
        }
        buf[pos++] = '/';
        memcpy(buf + pos, parts[i], len);
        pos += len;
    }
    buf[pos] = '\0';
    return 0;
}

static ssize_t inode_write_bytes(struct inode *in, uint32_t off, const void *src, size_t len) {
    const uint8_t *s = (const uint8_t *)src;
    size_t written = 0;

    while (written < len) {
        uint32_t pos = off + (uint32_t)written;
        uint32_t pIdx = pos / PAGE_SIZE;
        uint32_t pOff = pos % PAGE_SIZE;

        if (pIdx >= MAX_FILE_PAGES) {
            return written > 0 ? (ssize_t)written : -ENOSPC;
        }
        if (!in->pages[pIdx]) {
            void *pg = palloc_zero();
            if (!pg) {
                return written > 0 ? (ssize_t)written : -ENOMEM;
            }
            in->pages[pIdx] = pg;
            if (pIdx + 1 > in->num_pages) {
                in->num_pages = pIdx + 1;
            }
        }
        size_t chunk = PAGE_SIZE - pOff;
        if (chunk > len - written) {
            chunk = len - written;
        }
        memcpy((uint8_t *)in->pages[pIdx] + pOff, s + written, chunk);
        written += chunk;
    }

    if (off + (uint32_t)written > in->size) {
        in->size = off + (uint32_t)written;
    }
    return (ssize_t)written;
}

ssize_t fs_read_inode(struct inode *in, uint32_t off, void *dst, size_t len) {
    if (!in || in->type != FT_FILE) {
        return -EINVAL;
    }
    if (off >= in->size) {
        return 0;
    }
    if (len > in->size - off) {
        len = in->size - off;
    }

    uint8_t *d = (uint8_t *)dst;
    size_t done = 0;
    while (done < len) {
        uint32_t pos = off + (uint32_t)done;
        uint32_t pIdx = pos / PAGE_SIZE;
        uint32_t pOff = pos % PAGE_SIZE;
        size_t chunk = PAGE_SIZE - pOff;
        if (chunk > len - done) {
            chunk = len - done;
        }
        if (pIdx < in->num_pages && in->pages[pIdx]) {
            memcpy(d + done, (uint8_t *)in->pages[pIdx] + pOff, chunk);
        } else {
            memset(d + done, 0, chunk);
        }
        done += chunk;
    }
    return (ssize_t)done;
}

/* Ensure directory path exists (like mkdir -p) for initrd unpacking */
static struct inode *mkdir_p(const char *path) {
    struct inode *cur = root_inode;
    char comp[NAME_MAX];
    const char *p = path;

    while (*p) {
        p = next_component(p, comp);
        if (comp[0] == '\0' || strcmp(comp, ".") == 0) {
            continue;
        }
        struct inode *next = find_child(cur, comp);
        if (!next) {
            next = alloc_inode(FT_DIR, comp, cur);
            if (!next) {
                kpanic("fs: out of inodes unpacking initrd");
            }
        }
        cur = next;
    }
    return cur;
}

static uint64_t parse_octal(const char *s, size_t n) {
    uint64_t val = 0;
    for (size_t i = 0; i < n && s[i]; i++) {
        if (s[i] >= '0' && s[i] <= '7') {
            val = (val << 3) | (uint64_t)(s[i] - '0');
        }
    }
    return val;
}

static void unpack_initrd(const uint8_t *data, size_t size) {
    size_t off = 0;
    int unpacked = 0;

    while (off + 512 <= size) {
        const uint8_t *hdr = data + off;
        bool all_zero = true;
        for (int i = 0; i < 512; i++) {
            if (hdr[i] != 0) {
                all_zero = false;
                break;
            }
        }
        if (all_zero) {
            break;
        }

        char fullpath[PATH_MAX];
        fullpath[0] = '\0';
        if (hdr[345] != '\0') {
            size_t plen = strnlen((const char *)(hdr + 345), 155);
            if (plen + 2 < PATH_MAX) {
                memcpy(fullpath, hdr + 345, plen);
                fullpath[plen] = '/';
                fullpath[plen + 1] = '\0';
            }
        }
        size_t curlen = strlen(fullpath);
        size_t nlen = strnlen((const char *)hdr, 100);
        if (curlen + nlen >= PATH_MAX) {
            nlen = PATH_MAX - 1 - curlen;
        }
        memcpy(fullpath + curlen, hdr, nlen);
        fullpath[curlen + nlen] = '\0';

        uint64_t fsize = parse_octal((const char *)(hdr + 124), 12);
        char typeflag = (char)hdr[156];
        off += 512;

        if (off + fsize > size) {
            break;
        }

        const char *rel = fullpath;
        while (*rel == '.' && rel[1] == '/') {
            rel += 2;
        }
        while (*rel == '/') {
            rel++;
        }

        if (*rel != '\0' && strcmp(rel, ".") != 0) {
            if (typeflag == '5') {
                mkdir_p(rel);
            } else if (typeflag == '0' || typeflag == '\0') {
                /* Split directory and filename */
                char dirbuf[PATH_MAX];
                const char *last_slash = NULL;
                for (const char *q = rel; *q; q++) {
                    if (*q == '/') {
                        last_slash = q;
                    }
                }
                struct inode *parent = root_inode;
                const char *fname = rel;
                if (last_slash) {
                    size_t dlen = (size_t)(last_slash - rel);
                    if (dlen >= PATH_MAX) {
                        dlen = PATH_MAX - 1;
                    }
                    memcpy(dirbuf, rel, dlen);
                    dirbuf[dlen] = '\0';
                    parent = mkdir_p(dirbuf);
                    fname = last_slash + 1;
                }
                if (*fname) {
                    struct inode *in = find_child(parent, fname);
                    if (!in) {
                        in = alloc_inode(FT_FILE, fname, parent);
                    }
                    if (!in) {
                        kpanic("fs: out of inodes");
                    }
                    if (fsize > 0) {
                        ssize_t w = inode_write_bytes(in, 0, data + off, (size_t)fsize);
                        if (w != (ssize_t)fsize) {
                            kpanic("fs: failed to unpack %s (%lu bytes)", rel, fsize);
                        }
                    }
                    unpacked++;
                }
            }
        }

        off += ALIGN_UP(fsize, 512);
    }

    kprintf("[fs]   unpacked %d files from initrd (%lu bytes)\n", unpacked, (uint64_t)size);
}

void fs_init(const void *initrd_start, size_t initrd_size) {
    memset(inodes, 0, sizeof(inodes));
    memset(files, 0, sizeof(files));
    memset(pipes, 0, sizeof(pipes));
    next_ino = 1;

    root_inode = alloc_inode(FT_DIR, "/", NULL);
    struct inode *dev = alloc_inode(FT_DIR, "dev", root_inode);
    alloc_inode(FT_DEV, "console", dev);
    alloc_inode(FT_DIR, "tmp", root_inode);

    if (initrd_start && initrd_size >= 512) {
        unpack_initrd((const uint8_t *)initrd_start, initrd_size);
    }
}

struct file *fs_open_console(uint32_t flags) {
    struct inode *in = fs_resolve(root_inode, "/dev/console");
    if (!in) {
        return NULL;
    }
    struct file *f = alloc_file();
    if (!f) {
        return NULL;
    }
    f->type = FT_DEV;
    f->flags = flags;
    f->inode = in;
    return f;
}

struct file *fs_open(struct inode *cwd, const char *path, uint32_t flags, int *err_out) {
    struct inode *in = fs_resolve(cwd, path);
    if (!in) {
        if (!(flags & O_CREAT)) {
            if (err_out) *err_out = -ENOENT;
            return NULL;
        }
        char leaf[NAME_MAX];
        struct inode *parent = resolve_parent(cwd, path, leaf);
        if (!parent || parent->type != FT_DIR) {
            if (err_out) *err_out = -ENOENT;
            return NULL;
        }
        if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
            if (err_out) *err_out = -EINVAL;
            return NULL;
        }
        in = alloc_inode(FT_FILE, leaf, parent);
        if (!in) {
            if (err_out) *err_out = -ENOSPC;
            return NULL;
        }
    }

    uint32_t acc = flags & O_ACCMODE;
    if (in->type == FT_DIR && acc != O_RDONLY) {
        if (err_out) *err_out = -EISDIR;
        return NULL;
    }

    if (in->type == FT_FILE && (flags & O_TRUNC) && (acc == O_WRONLY || acc == O_RDWR)) {
        free_inode_pages(in);
    }

    struct file *f = alloc_file();
    if (!f) {
        if (err_out) *err_out = -EMFILE;
        return NULL;
    }
    f->type = in->type;
    f->flags = flags;
    f->inode = in;
    f->offset = (in->type == FT_FILE && (flags & O_APPEND)) ? in->size : 0;
    return f;
}

struct file *fs_file_dup(struct file *f) {
    if (!f) {
        return NULL;
    }
    f->refcnt++;
    return f;
}

void fs_close(struct file *f) {
    if (!f || f->refcnt == 0) {
        return;
    }
    f->refcnt--;
    if (f->refcnt > 0) {
        return;
    }
    if (f->type == FT_PIPE && f->pipe) {
        struct pipe *p = f->pipe;
        if (f->pipe_write) {
            if (p->writers > 0) p->writers--;
        } else {
            if (p->readers > 0) p->readers--;
        }
        proc_wakeup(p);
        if (p->readers == 0 && p->writers == 0) {
            p->used = false;
        }
    }
    memset(f, 0, sizeof(*f));
}

static ssize_t pipe_read(struct pipe *p, void *buf, size_t count) {
    uint8_t *d = (uint8_t *)buf;
    if (count == 0) {
        return 0;
    }
    while (p->rpos == p->wpos) {
        if (p->writers == 0) {
            return 0; /* EOF */
        }
        if (proc_current() && proc_current()->sig_pending != 0) {
            return -EINTR;
        }
        proc_sleep(p);
    }
    size_t n = 0;
    while (n < count && p->rpos < p->wpos) {
        d[n++] = p->buf[p->rpos % PIPE_BUF_SIZE];
        p->rpos++;
    }
    proc_wakeup(p);
    return (ssize_t)n;
}

static ssize_t pipe_write(struct pipe *p, const void *buf, size_t count) {
    const uint8_t *s = (const uint8_t *)buf;
    size_t n = 0;
    while (n < count) {
        if (p->readers == 0) {
            return n > 0 ? (ssize_t)n : -EPIPE;
        }
        if (p->wpos - p->rpos == PIPE_BUF_SIZE) {
            if (proc_current() && proc_current()->sig_pending != 0) {
                return n > 0 ? (ssize_t)n : -EINTR;
            }
            proc_wakeup(p);
            proc_sleep(p);
            continue;
        }
        p->buf[p->wpos % PIPE_BUF_SIZE] = s[n++];
        p->wpos++;
    }
    proc_wakeup(p);
    return (ssize_t)n;
}

ssize_t fs_read(struct file *f, void *buf, size_t count) {
    if (!f) {
        return -EBADF;
    }
    uint32_t acc = f->flags & O_ACCMODE;
    if (acc == O_WRONLY) {
        return -EBADF;
    }
    if (f->type == FT_DEV) {
        if (count == 0) {
            return 0;
        }
        char *d = (char *)buf;
        int first = uart_getc();
        if (first < 0) {
            return first;
        }
        d[0] = (char)first;
        size_t n = 1;
        while (n < count) {
            int c = uart_getc_nonblock();
            if (c < 0) {
                break;
            }
            d[n++] = (char)c;
        }
        return (ssize_t)n;
    }
    if (f->type == FT_PIPE) {
        return pipe_read(f->pipe, buf, count);
    }
    if (f->type == FT_FILE) {
        ssize_t n = fs_read_inode(f->inode, f->offset, buf, count);
        if (n > 0) {
            f->offset += (uint32_t)n;
        }
        return n;
    }
    return -EISDIR;
}

ssize_t fs_write(struct file *f, const void *buf, size_t count) {
    if (!f) {
        return -EBADF;
    }
    uint32_t acc = f->flags & O_ACCMODE;
    if (acc == O_RDONLY) {
        return -EBADF;
    }
    if (f->type == FT_DEV) {
        const char *s = (const char *)buf;
        for (size_t i = 0; i < count; i++) {
            uart_putc(s[i]);
        }
        return (ssize_t)count;
    }
    if (f->type == FT_PIPE) {
        return pipe_write(f->pipe, buf, count);
    }
    if (f->type == FT_FILE) {
        if (f->flags & O_APPEND) {
            f->offset = f->inode->size;
        }
        ssize_t n = inode_write_bytes(f->inode, f->offset, buf, count);
        if (n > 0) {
            f->offset += (uint32_t)n;
        }
        return n;
    }
    return -EISDIR;
}

int fs_stat_path(struct inode *cwd, const char *path, struct malix_stat *st) {
    struct inode *in = fs_resolve(cwd, path);
    if (!in) {
        return -ENOENT;
    }
    st->type = in->type;
    st->size = in->size;
    st->ino  = in->ino;
    return 0;
}

int fs_readdir_idx(struct file *f, uint32_t index, struct malix_dirent *de) {
    if (!f || f->type != FT_DIR || !f->inode) {
        return -ENOTDIR;
    }
    uint32_t cur = 0;
    for (struct inode *c = f->inode->first_child; c; c = c->next_sibling) {
        if (cur == index) {
            de->ino  = c->ino;
            de->type = c->type;
            de->size = c->size;
            strncpy(de->name, c->name, NAME_MAX - 1);
            de->name[NAME_MAX - 1] = '\0';
            return 1;
        }
        cur++;
    }
    return 0; /* End of directory */
}

int fs_mkdir(struct inode *cwd, const char *path) {
    char leaf[NAME_MAX];
    struct inode *parent = resolve_parent(cwd, path, leaf);
    if (!parent || parent->type != FT_DIR) {
        return -ENOENT;
    }
    if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        return -EEXIST;
    }
    if (find_child(parent, leaf) != NULL) {
        return -EEXIST;
    }
    if (!alloc_inode(FT_DIR, leaf, parent)) {
        return -ENOSPC;
    }
    return 0;
}

int fs_unlink(struct inode *cwd, const char *path) {
    char leaf[NAME_MAX];
    struct inode *parent = resolve_parent(cwd, path, leaf);
    if (!parent || parent->type != FT_DIR) {
        return -ENOENT;
    }
    if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        return -EINVAL;
    }

    struct inode **pp = &parent->first_child;
    while (*pp) {
        struct inode *in = *pp;
        if (strcmp(in->name, leaf) == 0) {
            if (in->type == FT_DEV) {
                return -EPERM;
            }
            if (in->type == FT_DIR && in->first_child != NULL) {
                return -ENOTEMPTY;
            }
            *pp = in->next_sibling;
            free_inode_pages(in);
            memset(in, 0, sizeof(*in));
            return 0;
        }
        pp = &in->next_sibling;
    }
    return -ENOENT;
}

int fs_pipe_create(struct file **rf_out, struct file **wf_out) {
    struct pipe *p = NULL;
    for (int i = 0; i < MAX_PIPES; i++) {
        if (!pipes[i].used) {
            p = &pipes[i];
            break;
        }
    }
    if (!p) {
        return -ENOSPC;
    }

    struct file *rf = alloc_file();
    if (!rf) {
        return -EMFILE;
    }
    struct file *wf = alloc_file();
    if (!wf) {
        rf->refcnt = 0;
        return -EMFILE;
    }

    memset(p, 0, sizeof(*p));
    p->used = true;
    p->readers = 1;
    p->writers = 1;

    rf->type = FT_PIPE;
    rf->flags = O_RDONLY;
    rf->pipe = p;
    rf->pipe_write = false;

    wf->type = FT_PIPE;
    wf->flags = O_WRONLY;
    wf->pipe = p;
    wf->pipe_write = true;

    *rf_out = rf;
    *wf_out = wf;
    return 0;
}
