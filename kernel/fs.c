#include "fs.h"
#include "arch.h"
#include "filelock.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "net.h"
#include "pagecache.h"
#include "poll.h"
#include "tty.h"
#include "proc.h"
#include "sleeplock.h"
#include "spinlock.h"
#include "timer.h"
#include "uart.h"

/* The lock of the files sleeps.  It is held across each operation a file of
 * the disk asks of the disk, for as long as the disk takes to answer, and
 * every other thread that comes to a file waits for it meanwhile: a spinlock
 * would keep the interrupts off of all of them for that long, and did. */
static struct sleeplock fs_lock;
static struct spinlock  pipe_lock = SPINLOCK_INIT;
_Static_assert(PIPE_PAGES * PAGE_SIZE == PIPE_BUF_SIZE, "a pipe's pages are what it holds");

static struct file      files[MAX_FILES];
static struct pipe      pipes[MAX_PIPES];
static struct vfs_mount mounts[MAX_MOUNTS];
static struct inode    *root_inode;
static struct inode    *start_root; /* where a process starts: the root of the disk, where the root is on it */
static uint32_t         next_ino = 1;

static char *kstrdup(const char *s) {
    size_t len = strlen(s) + 1;
    char *dup = (char *)kmalloc(len);
    if (!dup) {
        return NULL;
    }
    memcpy(dup, s, len);
    return dup;
}

/* Ramfs file content lives in the unified page cache (pinned pages keyed by
 * mount==NULL + ino, since ramfs has no backing store).  Truncate/destroy
 * drops those pages; dirty accounting does not apply (nothing to write back). */
/* The pages of a file of the tree in RAM go with its inode: a plain file's,
 * and a link's, whose target is what it holds.  A link's did not go, and
 * every link made and let go of its name kept a page of the cache for good:
 * a thousand of them, 1032 pages, as the suite of leaks says. */
static void free_inode_pages(struct inode *in) {
    if (!in->mount && (in->type == FT_FILE || in->type == FT_LNK)) {
        struct pc_key key = { NULL, in->ino };
        pagecache_invalidate(key);
    }
    in->size = 0;
}

/* What a file of a kind is made with when nothing names its permission
 * bits: the kernel's own files, and the parts of a device tree */
static uint32_t default_mode(uint32_t type) {
    switch (type) {
    case FT_DIR:  return MODE_DIR;
    case FT_FILE: return MODE_FILE;
    case FT_LNK:  return 0777;
    default:      return 0666;
    }
}

static struct inode *alloc_inode(uint32_t type, const char *name, struct inode *parent) {
    struct inode *in = (struct inode *)kzalloc(sizeof(*in));
    if (!in) {
        return NULL;
    }
    in->ino = next_ino++;
    in->type = type;
    in->refcnt = 1;
    in->mode = default_mode(type);
    in->mtime_ns = timer_walltime_ns();
    /* the one who makes it owns it, as the files of a disk are made */
    struct proc *maker = proc_current();
    if (maker) {
        in->uid = maker->fsuid;
        in->gid = maker->fsgid;
    }
    strncpy(in->name, name, NAME_MAX - 1);
    in->name[NAME_MAX - 1] = '\0';
    in->parent = parent ? parent : in;
    if (parent && parent != in) {
        in->next_sibling = parent->first_child;
        parent->first_child = in;
    }
    return in;
}

/* One more, or one less, on a count that another CPU may change at the same
 * time: the count as it is after. */
static uint32_t ref_add(volatile uint32_t *p, int32_t d) {
    uint32_t cur, nxt, status;
    __asm__ volatile(
        "1:\n\t"
        "ldxr %w0, [%3]\n\t"
        "add %w1, %w0, %w4\n\t"
        "stxr %w2, %w1, [%3]\n\t"
        "cbnz %w2, 1b"
        : "=&r"(cur), "=&r"(nxt), "=&r"(status)
        : "r"(p), "r"(d)
        : "memory"
    );
    return nxt;
}

/* A pointer given in exchange for what a place held, with nothing between the
 * reading of it and the giving. */
static inline void *ptr_exchange(void *volatile *p, void *nw) {
    void *old;
    uint32_t status;
    __asm__ volatile(
        "1:\n\t"
        "ldxr %0, [%2]\n\t"
        "stxr %w1, %3, [%2]\n\t"
        "cbnz %w1, 1b"
        : "=&r"(old), "=&r"(status)
        : "r"(p), "r"(nw)
        : "memory"
    );
    return old;
}

/* The inodes whose last reference went where the lock of the files could not
 * be taken, for it sleeps now and is not taken under a spinlock: under the
 * lock of a space, which the end of a mapping holds.  Each is put on one list
 * with a single step, and the next call of a system lets go of them all under
 * the lock (fs_release_retired). */
static void *volatile        fs_retired; /* the list, of retire_next */
static volatile uint32_t    fs_retired_some;

static void inode_retire(struct inode *in) {
    in->retire_next = ptr_exchange(&fs_retired, in);
    fs_retired_some = 1;
}

/* The count of references of an inode and of a file is changed in that way
 * wherever it is, under the lock of the files or without it (fs_inode_hold,
 * fs_file_hold): a change made the plain way under the lock could lose one
 * made without it at the same time. */
static struct inode *inode_get_locked(struct inode *in) {
    if (in) {
        (void)ref_add(&in->refcnt, 1);
    }
    return in;
}

/* The inodes held of mounted filesystems, the last made first */
static struct inode *mnt_inodes;

static void inode_release_locked(struct inode *in);

static void inode_put_locked(struct inode *in) {
    if (!in || in->refcnt == 0) {
        return;
    }
    if (ref_add(&in->refcnt, -1) > 0) {
        return;
    }
    inode_release_locked(in);
}

/* fs_lock held: an inode whose last reference is gone, now or where the lock
 * could not be taken.  A filesystem's release may let go of the inode itself. */
static void inode_release_locked(struct inode *in) {
    if (in->mnt_prev || mnt_inodes == in) {
        if (in->mnt_prev) {
            in->mnt_prev->mnt_next = in->mnt_next;
        } else {
            mnt_inodes = in->mnt_next;
        }
        if (in->mnt_next) {
            in->mnt_next->mnt_prev = in->mnt_prev;
        }
        in->mnt_prev = NULL;
        in->mnt_next = NULL;
    }
    if (in->relpath) {
        kfree(in->relpath);
        in->relpath = NULL;
    }
    if (in->mount && in->mount->ops && in->mount->ops->release) {
        in->mount->ops->release(in);
        return;
    }
    if (in->dev) {
        kfree(in->dev);
        in->dev = NULL;
    }
    free_inode_pages(in);
    kfree(in);
}

struct inode *fs_inode_get(struct inode *in) {
    acquire_sleep(&fs_lock);
    struct inode *res = inode_get_locked(in);
    release_sleep(&fs_lock);
    return res;
}

/* One more reference on an inode the caller has a reference of, or whose
 * reference is held by a table whose lock the caller holds: with no lock,
 * for a copy made under the lock of a space or of a table of descriptors,
 * which the lock of the files may not be taken under now that it sleeps.
 * The inode is not let go of meanwhile, for that reference is. */
struct inode *fs_inode_hold(struct inode *in) {
    if (in) {
        (void)ref_add(&in->refcnt, 1);
    }
    return in;
}

void fs_inode_put(struct inode *in) {
    /* At the last reference the inode is not let go of here: that is done
     * under the lock of the files, which may not be taken with a spinlock
     * held, as the lock of a space is where a mapping ends. */
    if (in && in->refcnt != 0 && ref_add(&in->refcnt, -1) == 0) {
        inode_retire(in);
    }
}

void fs_release_retired(void) {
    if (!fs_retired_some) {
        return;
    }
    fs_retired_some = 0;
    acquire_sleep(&fs_lock);
    struct inode *in = ptr_exchange(&fs_retired, NULL);
    while (in) {
        struct inode *next = in->retire_next;
        in->retire_next = NULL;
        inode_release_locked(in);
        in = next;
    }
    release_sleep(&fs_lock);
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

/* --- Named pipes --- */

/* A named pipe is an inode of a kind of its own, FT_FIFO, that opens as a pipe
 * does: every descriptor open on it is an end of one pipe.  The pipe is made
 * when the first end is opened and goes, with its pages, when the last is
 * closed, as a pipe made by pipe() goes: what was written into it and never
 * read is lost with it, and the next end to open it gets a pipe of its own.
 * While an end is open the inode stands for its pipe in a table, by the mount
 * it is on (none for the kernel's tree of files in RAM) and its number.
 * pipe_lock guards the table. */
struct fifo {
    bool              used;
    struct vfs_mount *mnt;
    uint32_t          ino;
    struct pipe      *pipe; /* made when the first end opened, gone with the last */
};

static struct fifo fifos[MAX_FIFOS];

/* The kinds a mode says, as POSIX and Linux say them: what mknod is asked for.
 * Malix keeps the kind of a file in its inode's type, not in its mode */
#define FS_S_IFMT   0170000U
#define FS_S_IFIFO  0010000U
#define FS_S_IFREG  0100000U

static struct fifo *fifo_by_pipe_locked(struct pipe *p) {
    for (int i = 0; i < MAX_FIFOS; i++) {
        if (fifos[i].used && fifos[i].pipe == p) {
            return &fifos[i];
        }
    }
    return NULL;
}

/* The pipe no end holds any more is gone, and its pages with it: taken out
 * under the lock, before the slot is another pipe's, and given back by the
 * caller outside it.  A named pipe's place in the table goes with it.
 * pipe_lock held. */
static void pipe_gone_locked(struct pipe *p, uint8_t *pages[PIPE_PAGES]) {
    struct fifo *q = fifo_by_pipe_locked(p);
    if (q) {
        q->used  = false;
        q->pipe = NULL;
    }
    memcpy(pages, p->pages, sizeof(p->pages));
    memset(p->pages, 0, sizeof(p->pages));
    p->used = false;
}

static void pipe_pages_free(uint8_t *pages[PIPE_PAGES]) {
    for (int i = 0; i < PIPE_PAGES; i++) {
        pfree(pages[i]);
    }
}

/* The pipe the named pipe IN stands for, made now with its pages had before
 * either end of it is anyone's, if no end of it was open.  NULL when the
 * pipes are all had, the table is full, or a page was not to be had, and why
 * in ERR.  pipe_lock held. */
static struct pipe *fifo_pipe_locked(struct inode *in, int *err) {
    struct fifo *slot = NULL;
    for (int i = 0; i < MAX_FIFOS; i++) {
        struct fifo *q = &fifos[i];
        if (q->used) {
            if (q->mnt == in->mount && q->ino == in->ino) {
                return q->pipe;
            }
        } else if (!slot) {
            slot = q;
        }
    }
    struct pipe *p = NULL;
    for (int i = 0; i < MAX_PIPES; i++) {
        if (!pipes[i].used) {
            p = &pipes[i];
            break;
        }
    }
    if (!slot || !p) {
        *err = -ENOSPC;
        return NULL;
    }
    memset(p, 0, sizeof(*p));
    for (int i = 0; i < PIPE_PAGES; i++) {
        p->pages[i] = palloc();
        if (!p->pages[i]) {
            while (i-- > 0) {
                pfree(p->pages[i]);
            }
            memset(p, 0, sizeof(*p));
            *err = -ENOMEM;
            return NULL;
        }
    }
    p->used      = true;
    slot->used   = true;
    slot->mnt    = in->mount;
    slot->ino    = in->ino;
    slot->pipe   = p;
    return p;
}

/* A named pipe opened: fs_lock held, with the reference on IN that the file
 * takes.  The descriptor is an end of the pipe the inode stands for, and the
 * opening waits for the other end of it as POSIX says: a reader for a writer,
 * a writer for a reader.  A descriptor not to block is not waited for: a
 * reader has its end at once, and a writer with no one to read is told so
 * with -ENXIO.  A signal ends the waiting. */
static struct file *fifo_open(struct inode *in, uint32_t flags, int *err_out) {
    struct file *f = alloc_file();
    if (!f) {
        inode_put_locked(in);
        release_sleep(&fs_lock);
        if (err_out) *err_out = -EMFILE;
        return NULL;
    }
    uint32_t acc = flags & O_ACCMODE;
    bool reader = (acc != O_WRONLY);
    bool writer = (acc != O_RDONLY);
    f->type       = FT_PIPE;
    f->flags      = flags;
    f->inode      = in;
    f->pipe_write = writer;
    release_sleep(&fs_lock);

    int err = 0;
    bool gone = false;
    uint8_t *pages[PIPE_PAGES];
    uint64_t daif = spin_lock_irqsave(&pipe_lock);
    struct pipe *p = fifo_pipe_locked(in, &err);
    if (p) {
        if (reader) {
            p->readers++;
        }
        if (writer) {
            p->writers++;
        }
        proc_wakeup(p); /* an end waiting for one of this kind has it now */
        while ((reader && p->writers == 0) || (writer && p->readers == 0)) {
            if (flags & O_NONBLOCK) {
                if (writer && p->readers == 0) {
                    err = -ENXIO;
                }
                break;
            }
            if (proc_current() && sig_actionable_mask(proc_current()) != 0) {
                err = -EINTR;
                break;
            }
            proc_sleep_unlock(p, &pipe_lock);
        }
        if (err) {
            /* this end is no one's, and with no end left the pipe is gone */
            if (reader) {
                p->readers--;
            }
            if (writer) {
                p->writers--;
            }
            if (p->readers == 0 && p->writers == 0) {
                pipe_gone_locked(p, pages);
                gone = true;
            }
            proc_wakeup(p);
        }
        f->pipe = p;
    }
    spin_unlock_irqrestore(&pipe_lock, daif);
    if (gone) {
        pipe_pages_free(pages);
        poll_wake();
    }
    if (!p || err) {
        acquire_sleep(&fs_lock);
        inode_put_locked(in);
        memset(f, 0, sizeof(*f));
        release_sleep(&fs_lock);
        if (err_out) *err_out = err;
        return NULL;
    }
    return f;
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

struct vfs_mount *vfs_get_mount(const char *mountpoint) {
    acquire_sleep(&fs_lock);
    struct vfs_mount *res = NULL;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].active && strcmp(mounts[i].mountpoint, mountpoint) == 0) {
            res = &mounts[i];
            break;
        }
    }
    release_sleep(&fs_lock);
    return res;
}

static int get_path_locked(struct inode *dir, char *buf, size_t size) {
    if (!dir || !buf || size < 2) {
        return -EINVAL;
    }
    if (dir->mount) {
        const char *mp = dir->mount->mountpoint;
        const char *rel = dir->relpath ? dir->relpath : "";
        size_t mplen = strlen(mp);
        size_t rellen = strlen(rel);

        if (rellen == 0) {
            if (mplen + 1 > size) {
                return -EINVAL;
            }
            memcpy(buf, mp, mplen + 1);
            return 0;
        }
        if (strcmp(mp, "/") == 0) {
            if (1 + rellen + 1 > size) {
                return -EINVAL;
            }
            buf[0] = '/';
            memcpy(buf + 1, rel, rellen + 1);
            return 0;
        }
        if (mplen + 1 + rellen + 1 > size) {
            return -EINVAL;
        }
        memcpy(buf, mp, mplen);
        buf[mplen] = '/';
        memcpy(buf + mplen + 1, rel, rellen + 1);
        return 0;
    }

    if (dir == root_inode) {
        buf[0] = '/';
        buf[1] = '\0';
        return 0;
    }

    const char *parts[64];
    int depth = 0;
    struct inode *cur = dir;
    while (cur && cur != root_inode && depth < 64) {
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

int fs_get_path(struct inode *dir, char *buf, size_t size) {
    acquire_sleep(&fs_lock);
    int rc = get_path_locked(dir, buf, size);
    release_sleep(&fs_lock);
    return rc;
}

/* Normalize (cwd, path) into canonical absolute path without trailing slash (except "/") */
static int vfs_normalize_path_locked(struct inode *cwd, const char *path, char *out, size_t out_sz) {
    if (!path || !*path || !out || out_sz < 2) {
        return -EINVAL;
    }

    char parts[32][NAME_MAX];
    int depth = 0;

    if (path[0] != '/') {
        char cwdbuf[PATH_MAX];
        int rc = get_path_locked(cwd ? cwd : root_inode, cwdbuf, sizeof(cwdbuf));
        if (rc < 0) {
            return rc;
        }
        const char *q = cwdbuf;
        char comp[NAME_MAX];
        while (*q) {
            q = next_component(q, comp);
            if (comp[0] == '\0' || strcmp(comp, ".") == 0) {
                continue;
            }
            if (strcmp(comp, "..") == 0) {
                if (depth > 0) depth--;
                continue;
            }
            if (depth >= 32) {
                return -EINVAL;
            }
            strcpy(parts[depth++], comp);
        }
    }

    const char *p = path;
    char comp[NAME_MAX];
    while (*p) {
        p = next_component(p, comp);
        if (comp[0] == '\0' || strcmp(comp, ".") == 0) {
            continue;
        }
        if (strcmp(comp, "..") == 0) {
            if (depth > 0) depth--;
            continue;
        }
        if (depth >= 32) {
            return -EINVAL;
        }
        strcpy(parts[depth++], comp);
    }

    if (depth == 0) {
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }

    size_t pos = 0;
    for (int i = 0; i < depth; i++) {
        size_t len = strlen(parts[i]);
        if (pos + 1 + len >= out_sz) {
            return -EINVAL;
        }
        out[pos++] = '/';
        memcpy(out + pos, parts[i], len);
        pos += len;
    }
    out[pos] = '\0';
    return 0;
}

static struct vfs_mount *vfs_find_mount(const char *canon, const char **rel_out) {
    struct vfs_mount *best = NULL;
    size_t best_len = 0;
    const char *best_rel = "";

    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!mounts[i].active) {
            continue;
        }
        const char *mp = mounts[i].mountpoint;
        size_t mplen = strlen(mp);

        if (mplen == 1 && mp[0] == '/') {
            if (!best || mplen > best_len) {
                best = &mounts[i];
                best_len = mplen;
                best_rel = (canon[0] == '/') ? canon + 1 : canon;
            }
        } else if (strncmp(canon, mp, mplen) == 0 &&
                   (canon[mplen] == '\0' || canon[mplen] == '/')) {
            if (!best || mplen > best_len) {
                best = &mounts[i];
                best_len = mplen;
                best_rel = (canon[mplen] == '/') ? (canon + mplen + 1) : "";
            }
        }
    }

    if (best && rel_out) {
        *rel_out = best_rel;
    }
    return best;
}

/* The filesystem a path is on, where one answers: the mount found above, where
 * it has one.  A place of the tree in RAM is a mount with none, and is NULL
 * here: what is under it is the tree's own directory of that name, over a root
 * on the disk, and goes as every path of the tree in RAM does. */
static struct vfs_mount *fs_mount_of(const char *canon, const char **rel_out) {
    struct vfs_mount *mnt = vfs_find_mount(canon, rel_out);
    return (mnt && mnt->ops) ? mnt : NULL;
}

static struct inode *attach_mount_inode_locked(struct vfs_mount *mnt, const char *rel, struct inode *in) {
    if (!in) {
        return NULL;
    }
    in->mount = mnt;
    if (in->refcnt == 0) {
        in->refcnt = 1;
    }
    if (!in->relpath) {
        in->relpath = kstrdup(rel);
        if (!in->relpath) {
            inode_put_locked(in);
            return NULL;
        }
    }
    if (!in->mnt_prev && mnt_inodes != in) {
        in->mnt_next = mnt_inodes;
        if (mnt_inodes) {
            mnt_inodes->mnt_prev = in;
        }
        mnt_inodes = in;
    }
    return in;
}

/* The inodes held of the file INO of MNT are let go of their name, as an
 * unlink lets a file go and a rename does of what was under the new name.
 * Each is marked: a filesystem's release lets go of what it holds when the
 * last of them does.  How many are held.  (fs_lock held.) */
int fs_mount_inodes_detached(struct vfs_mount *mnt, uint32_t ino) {
    int held = 0;
    for (struct inode *in = mnt_inodes; in; in = in->mnt_next) {
        if (in->mount == mnt && in->ino == ino) {
            in->unlinked = true;
            held++;
        }
    }
    return held;
}

/* What the files let go of their names still hold goes now.  A descriptor, a
 * mapping or a working directory may hold a file deleted before when the
 * machine stops, and none will let go of it: the disk is left as when every
 * one of them was closed first.  (Called before the machine stops.) */
void fs_let_go_of_detached(void) {
    acquire_sleep(&fs_lock);
    for (struct inode *in = mnt_inodes; in; in = in->mnt_next) {
        if (in->unlinked && in->mount && in->mount->ops && in->mount->ops->discard) {
            in->unlinked = false; /* let go now: release finds nothing to do */
            in->mount->ops->discard(in);
        }
    }
    release_sleep(&fs_lock);
}

/* After OLDREL was renamed to NEWREL in MNT: an inode is made for each
 * lookup and keeps the path of then, and a working directory is one that
 * stays.  Those of the old name and of what lies under it are given the new
 * one.  (fs_lock held.) */
static void rename_follow(struct vfs_mount *mnt, const char *oldrel, const char *newrel) {
    size_t olen = strlen(oldrel);
    size_t nlen = strlen(newrel);
    for (struct inode *in = mnt_inodes; in; in = in->mnt_next) {
        if (in->mount != mnt || !in->relpath) {
            continue;
        }
        size_t rlen = strlen(in->relpath);
        const char *tail = NULL; /* what follows the old name in the path */
        if (rlen == olen && memcmp(in->relpath, oldrel, olen) == 0) {
            tail = "";
        } else if (rlen > olen && in->relpath[olen] == '/' &&
                   memcmp(in->relpath, oldrel, olen) == 0) {
            tail = in->relpath + olen;
        }
        if (!tail || nlen + strlen(tail) >= PATH_MAX) {
            continue;
        }
        char nbuf[PATH_MAX];
        memcpy(nbuf, newrel, nlen);
        memcpy(nbuf + nlen, tail, strlen(tail) + 1);
        char *np = kstrdup(nbuf);
        if (!np) {
            continue; /* no room: the inode keeps the path of then */
        }
        kfree(in->relpath);
        in->relpath = np;
    }
}

static struct inode *ramfs_resolve_canon(const char *canon) {
    struct inode *cur = root_inode;
    if (!cur) {
        return NULL;
    }
    const char *p = canon;
    char comp[NAME_MAX];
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

static struct inode *ramfs_resolve_parent_canon(const char *canon, char *leaf_out) {
    if (!canon || strcmp(canon, "/") == 0) {
        return NULL;
    }
    const char *last_slash = NULL;
    for (const char *q = canon; *q; q++) {
        if (*q == '/') {
            last_slash = q;
        }
    }
    if (!last_slash || last_slash[1] == '\0') {
        return NULL;
    }
    strncpy(leaf_out, last_slash + 1, NAME_MAX - 1);
    leaf_out[NAME_MAX - 1] = '\0';

    if (last_slash == canon) {
        return root_inode;
    }
    char pbuf[PATH_MAX];
    size_t plen = (size_t)(last_slash - canon);
    if (plen >= sizeof(pbuf)) {
        return NULL;
    }
    memcpy(pbuf, canon, plen);
    pbuf[plen] = '\0';
    struct inode *parent = ramfs_resolve_canon(pbuf);
    if (!parent || parent->type != FT_DIR) {
        return NULL;
    }
    return parent;
}

#define SYMLINK_MAX_DEPTH 8

static int search_ok_locked(struct inode *in);
static struct inode *resolve_locked(struct inode *cwd, const char *path, int depth);

/* The path of what the link REL, of the mount MNT, names through TARGET: from
 * the root of the filesystem where the target is absolute, as every absolute
 * target on a disk is, and from the link's directory where it is not.  A link
 * met before the last name of a path is gone through by the walk of its
 * filesystem by the same rule.  (fs_lock held.) */
static int link_through_locked(struct vfs_mount *mnt, const char *rel, const char *target,
                               char *out, size_t size) {
    const char *mp = mnt->mountpoint;
    size_t mlen = strlen(mp);
    const char *dir = "";   /* the link's directory, in the mount */
    size_t dlen = 0;
    if (target[0] != '/') {
        const char *last = NULL;
        for (const char *q = rel; *q; q++) {
            if (*q == '/') {
                last = q;
            }
        }
        dir = rel;
        dlen = last ? (size_t)(last - rel) : 0;
    }
    size_t tlen = strlen(target);
    /* the root's mountpoint is the slash alone, and is not put before a slash */
    size_t need = (mlen == 1 ? 0 : mlen) + 1U + dlen + 1U + tlen;
    if (need >= size) {
        return -ENAMETOOLONG;
    }
    size_t pos = 0;
    if (mlen != 1) {
        memcpy(out, mp, mlen);
        pos = mlen;
    }
    out[pos++] = '/';
    if (dlen != 0) {
        memcpy(out + pos, dir, dlen);
        pos += dlen;
    }
    if (tlen != 0 && target[0] != '/') {
        out[pos++] = '/';
    }
    memcpy(out + pos, target, tlen + 1U);
    return 0;
}

/* Read the target string of a ramfs symlink (content lives in the page cache) */
static ssize_t symlink_target_locked(struct inode *in, char *buf, size_t bufsz) {
    if (!in || in->type != FT_LNK || in->mount) {
        return -EINVAL;
    }
    if (in->size == 0) {
        return -EINVAL;
    }
    size_t len = in->size < bufsz - 1 ? in->size : bufsz - 1;
    struct pc_key key = { NULL, in->ino };
    uint8_t *d = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        uint32_t pos = (uint32_t)done;
        uint32_t pIdx = pos / PAGE_SIZE;
        uint32_t pOff = pos % PAGE_SIZE;
        size_t chunk = PAGE_SIZE - pOff;
        if (chunk > len - done) {
            chunk = len - done;
        }
        void *pg = pagecache_get_page(key, pIdx, false, NULL);
        if (pg) {
            memcpy(d + done, (uint8_t *)pg + pOff, chunk);
            pagecache_put_page(pg);
        } else {
            memset(d + done, 0, chunk);
        }
        done += chunk;
    }
    buf[len] = '\0';
    return (ssize_t)len;
}

/* What the thread that asks was refused in its last walk of a path: the
 * search of a directory of the way, or nothing */
static void note_resolve_err_locked(int err) {
    struct proc *p = proc_current();
    if (p) {
        p->resolve_err = err;
    }
}

int fs_resolve_err(struct proc *p) {
    return p->resolve_err;
}

static struct inode *resolve_locked(struct inode *cwd, const char *path, int depth) {
    char canon[PATH_MAX];
    if (vfs_normalize_path_locked(cwd, path, canon, sizeof(canon)) < 0) {
        return NULL;
    }

    const char *rel = "";
    struct vfs_mount *mnt = fs_mount_of(canon, &rel);
    if (mnt) {
        if (!mnt->ops || !mnt->ops->lookup) {
            return NULL;
        }
        struct inode *in = NULL;
        int lrc = mnt->ops->lookup(mnt, rel, &in);
        if (lrc < 0 || !in) {
            note_resolve_err_locked(lrc == -EACCES ? -EACCES : 0);
            return NULL;
        }
        in = attach_mount_inode_locked(mnt, rel, in);
        if (!in) {
            return NULL;
        }
        /* a link which is the last name is gone through, to what it names;
         * one met before the last name was gone through in the walk of the
         * filesystem, by the same rule */
        if (in->type == FT_LNK) {
            char target[PATH_MAX];
            char through[PATH_MAX];
            ssize_t n = (depth > 0 && mnt->ops->readlink) ? mnt->ops->readlink(mnt, in, target, sizeof(target)) : -1;
            int built = (n > 0) ? link_through_locked(mnt, rel, target, through, sizeof(through)) : -1;
            inode_put_locked(in);
            if (built < 0) {
                return NULL;
            }
            return resolve_locked(root_inode, through, depth - 1);
        }
        return in;
    }

    struct inode *in = ramfs_resolve_canon(canon);
    in = inode_get_locked(in);
    if (in) {
        int src_ = search_ok_locked(in);
        if (src_) {
            note_resolve_err_locked(src_);
            inode_put_locked(in);
            return NULL;
        }
    }
    if (in && in->type == FT_LNK) {
        if (depth <= 0) {
            inode_put_locked(in);
            return NULL; /* ELOOP equivalent */
        }
        char target[PATH_MAX];
        if (symlink_target_locked(in, target, sizeof(target)) < 0) {
            inode_put_locked(in);
            return NULL;
        }
        struct inode *base = (target[0] == '/') ? root_inode : in->parent;
        inode_put_locked(in);
        if (!base) {
            return NULL;
        }
        return resolve_locked(base, target, depth - 1);
    }
    return in;
}

static struct file *fs_open_depth(struct inode *cwd, const char *path, uint32_t flags,
                                  uint32_t mode, int *err_out, int depth);

struct file *fs_open(struct inode *cwd, const char *path, uint32_t flags, uint32_t mode,
                     int *err_out) {
    return fs_open_depth(cwd, path, flags, mode, err_out, SYMLINK_MAX_DEPTH);
}

struct inode *fs_resolve(struct inode *cwd, const char *path) {
    acquire_sleep(&fs_lock);
    struct inode *in = resolve_locked(cwd, path, SYMLINK_MAX_DEPTH);
    release_sleep(&fs_lock);
    return in;
}

/* The path to the last name is taken as any path is, links followed; the
 * last name is taken for what it is, a link included, and is what lstat,
 * readlink and stat with AT_SYMLINK_NOFOLLOW ask for.  (fs_lock held.) */
static struct inode *resolve_nofollow_locked(struct inode *cwd, const char *path) {
    struct inode *in = NULL;
    char canon[PATH_MAX];
    if (vfs_normalize_path_locked(cwd, path, canon, sizeof(canon)) < 0) {
        return NULL;
    }
    const char *rel = "";
    struct vfs_mount *mnt = fs_mount_of(canon, &rel);
    if (mnt) {
        /* a mounted file system's lookup follows the links met before the
         * last name in its own walk, and gives that name for what it is */
        int lrc = (mnt->ops && mnt->ops->lookup) ? mnt->ops->lookup(mnt, rel, &in) : -ENOENT;
        if (lrc == 0) {
            in = attach_mount_inode_locked(mnt, rel, in);
        } else {
            note_resolve_err_locked(lrc == -EACCES ? -EACCES : 0);
        }
    } else if (strcmp(canon, "/") == 0) {
        in = inode_get_locked(root_inode);
    } else {
        char leaf[NAME_MAX];
        struct inode *parent = ramfs_resolve_parent_canon(canon, leaf);
        if (parent && parent->type == FT_DIR) {
            struct inode *child = find_child(parent, leaf);
            if (child) {
                in = inode_get_locked(child);
                int src_ = search_ok_locked(in);
                if (src_) {
                    note_resolve_err_locked(src_);
                    inode_put_locked(in);
                    in = NULL;
                }
            }
        }
    }
    return in;
}

struct inode *fs_resolve_nofollow(struct inode *cwd, const char *path) {
    acquire_sleep(&fs_lock);
    struct inode *in = resolve_nofollow_locked(cwd, path);
    release_sleep(&fs_lock);
    return in;
}

/* --- Who may --- */

/* May the one whose files are FSUID's and whose group is FSGID do MASK of a
 * file of MODE, owned by UID and in group GID: ROOT, an effective user of 0,
 * reads and writes anything and runs what some bit lets run; another is
 * answered by the bits of its class alone, the owner's where its user is the
 * owner, else the group's where its group is the file's, else the others'. */
int fs_may_access_bits(uint32_t mode, uint32_t uid, uint32_t gid, uint32_t mask, uint32_t fsuid,
                       uint32_t fsgid, bool root) {
    if (mask == 0U) {
        return 0;
    }
    uint32_t bits;
    if (root) {
        if ((mask & MAY_EXEC) && (mode & 0111U) == 0U) {
            return -EACCES;
        }
        return 0;
    }
    if (uid == fsuid) {
        bits = (mode >> 6) & 7U;
    } else if (gid == fsgid) {
        bits = (mode >> 3) & 7U;
    } else {
        bits = mode & 7U;
    }
    uint32_t want = ((mask & MAY_READ) ? 4U : 0U) | ((mask & MAY_WRITE) ? 2U : 0U) |
                    ((mask & MAY_EXEC) ? 1U : 0U);
    return (bits & want) == want ? 0 : -EACCES;
}

/* The identity the thread that asks has for files, and whether it is root;
 * where there is no thread, the kernel's own, which is root's */
void fs_caller_identity(uint32_t *fsuid, uint32_t *fsgid, bool *root) {
    struct proc *p = proc_current();
    if (p) {
        *fsuid = p->fsuid;
        *fsgid = p->fsgid;
        *root = proc_is_root(p);
    } else {
        *fsuid = 0;
        *fsgid = 0;
        *root = true;
    }
}

int fs_may_access(struct inode *in, uint32_t mask) {
    uint32_t fsuid, fsgid;
    bool root;
    fs_caller_identity(&fsuid, &fsgid, &root);
    return fs_may_access_bits(in->mode, in->uid, in->gid, mask, fsuid, fsgid, root);
}

/* May the thread that asks search a directory of MODE, owned by UID and in
 * group GID, that the walk of a filesystem goes through */
int fs_may_search(uint32_t mode, uint32_t uid, uint32_t gid) {
    uint32_t fsuid, fsgid;
    bool root;
    fs_caller_identity(&fsuid, &fsgid, &root);
    return fs_may_access_bits(mode, uid, gid, MAY_EXEC, fsuid, fsgid, root);
}

/* May the thread that asks have walked the tree in RAM to IN: every directory
 * above it lets itself be searched.  A mounted filesystem asks the same of
 * every directory its own walk goes through.  (fs_lock held.) */
static int search_ok_locked(struct inode *in) {
    if (in->mount) {
        return 0;
    }
    for (struct inode *d = in->parent; d && d != in; d = d->parent) {
        int rc = fs_may_access(d, MAY_EXEC);
        if (rc) {
            return rc;
        }
        if (d == d->parent) {
            break;
        }
    }
    return 0;
}

/* The directory CANON's last name is in, with that name copied to LEAF: the
 * path up to its last slash, resolved; the root for a name of the root.  A
 * reference, which the caller puts back; NULL where there is no such
 * directory or the leaf does not fit.  (fs_lock held.) */
static struct inode *parent_of_canon_locked(const char *canon, char *leaf, size_t leafsz) {
    const char *last = NULL;
    for (const char *q = canon; *q; q++) {
        if (*q == '/') {
            last = q;
        }
    }
    if (!last) {
        return NULL;
    }
    size_t len = strlen(last + 1);
    if (len == 0 || len >= leafsz) {
        return NULL;
    }
    memcpy(leaf, last + 1, len + 1U);
    char up[PATH_MAX];
    size_t plen = (size_t)(last - canon);
    if (plen == 0) {
        plen = 1;   /* a name of the root: its directory is the root */
    }
    if (plen >= sizeof(up)) {
        return NULL;
    }
    memcpy(up, canon, plen);
    up[plen] = '\0';
    struct inode *parent = resolve_locked(root_inode, up, SYMLINK_MAX_DEPTH);
    if (parent && parent->type != FT_DIR) {
        inode_put_locked(parent);
        return NULL;
    }
    return parent;
}

/* May the thread that ask write in the directory CANON's last name is in,
 * which it has searched: what making a name there asks.  (fs_lock held.) */
static int may_make_in_locked(const char *canon) {
    char leaf[NAME_MAX];
    struct inode *parent = parent_of_canon_locked(canon, leaf, sizeof(leaf));
    if (!parent) {
        return -ENOENT;
    }
    int rc = fs_may_access(parent, MAY_WRITE);
    inode_put_locked(parent);
    return rc;
}

/* May the thread that asks take the name of FILE away from DIR: where DIR
 * has the sticky bit, only the owner of the file, the owner of the directory
 * and root may, as in /tmp.  (fs_lock held.) */
static int may_take_name_locked(struct inode *dir, struct inode *file) {
    if (!(dir->mode & S_ISVTX)) {
        return 0;
    }
    struct proc *p = proc_current();
    if (!p) {
        return 0;
    }
    if (proc_is_root(p) || p->fsuid == file->uid || p->fsuid == dir->uid) {
        return 0;
    }
    return -EPERM;
}

/* May the thread that asks have IN open as FLAGS say: a read for O_RDONLY, a
 * write for O_WRONLY, both for O_RDWR; a directory is read, and a link is
 * gone through, not opened.  (fs_lock held.) */
static int open_may_locked(struct inode *in, uint32_t flags) {
    if (in->type == FT_LNK) {
        return 0;
    }
    uint32_t acc = flags & O_ACCMODE;
    uint32_t mask = (acc == O_WRONLY) ? MAY_WRITE : (acc == O_RDWR) ? (MAY_READ | MAY_WRITE) : MAY_READ;
    return fs_may_access(in, mask);
}

/* May the thread that asks change the bits, the owner or the time of IN: its
 * owner, or root.  (fs_lock held.) */
static int may_own_locked(struct inode *in) {
    struct proc *p = proc_current();
    if (!p) {
        return 0;
    }
    return (proc_is_root(p) || p->fsuid == in->uid) ? 0 : -EPERM;
}

/* What a symlink holds, its target: what readlink tells of it.  Returns the
 * length of it, or a negative errno */
ssize_t fs_readlink(struct inode *in, char *buf, size_t bufsz) {
    if (!in || in->type != FT_LNK || !buf || bufsz == 0) {
        return -EINVAL;
    }
    acquire_sleep(&fs_lock);
    ssize_t n;
    if (in->mount) {
        n = (in->mount->ops && in->mount->ops->readlink)
                ? in->mount->ops->readlink(in->mount, in, buf, bufsz) : -EINVAL;
    } else {
        n = symlink_target_locked(in, buf, bufsz);
    }
    release_sleep(&fs_lock);
    return n;
}

/* Ramfs writes go through the unified page cache: each 4 KiB page is created
 * on demand (zero-filled) and pinned for the inode's lifetime. */
static ssize_t inode_write_bytes(struct inode *in, uint32_t off, const void *src, size_t len) {
    const uint8_t *s = (const uint8_t *)src;
    size_t written = 0;

    struct pc_key key = { NULL, in->ino };
    while (written < len) {
        uint32_t pos = off + (uint32_t)written;
        uint32_t pIdx = pos / PAGE_SIZE;
        uint32_t pOff = pos % PAGE_SIZE;

        void *pg = pagecache_get_page(key, pIdx, true, NULL);
        if (!pg) {
            return written > 0 ? (ssize_t)written : -ENOMEM;
        }
        size_t chunk = PAGE_SIZE - pOff;
        if (chunk > len - written) {
            chunk = len - written;
        }
        memcpy((uint8_t *)pg + pOff, s + written, chunk);
        pagecache_put_page(pg);
        written += chunk;
    }

    if (off + (uint32_t)written > in->size) {
        in->size = off + (uint32_t)written;
    }
    in->mtime_ns = timer_walltime_ns();
    return (ssize_t)written;
}

static ssize_t read_inode_locked(struct inode *in, uint32_t off, void *dst, size_t len) {
    if (!in || in->type != FT_FILE) {
        return -EINVAL;
    }
    if (in->mount) {
        if (!in->mount->ops || !in->mount->ops->read) {
            return -EIO;
        }
        return in->mount->ops->read(in, off, dst, len);
    }
    if (off >= in->size) {
        return 0;
    }
    if (len > in->size - off) {
        len = in->size - off;
    }

    struct pc_key key = { NULL, in->ino };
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
        void *pg = pagecache_get_page(key, pIdx, false, NULL);
        if (pg) {
            memcpy(d + done, (uint8_t *)pg + pOff, chunk);
            pagecache_put_page(pg);
        } else {
            /* Never-written hole: reads as zeros (no page allocated) */
            memset(d + done, 0, chunk);
        }
        done += chunk;
    }
    return (ssize_t)done;
}

ssize_t fs_read_inode(struct inode *in, uint32_t off, void *dst, size_t len) {
    acquire_sleep(&fs_lock);
    ssize_t n = read_inode_locked(in, off, dst, len);
    release_sleep(&fs_lock);
    return n;
}

/* Ensure directory path exists (like mkdir -p) in ramfs */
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
                kpanic("fs: out of memory creating dir %s", comp);
            }
        }
        cur = next;
    }
    return cur;
}

/* One entry of the table for NORM, which is made to exist in the tree in RAM
 * where it is not the root, so that ls / of the tree shows it.  OPS is the
 * filesystem that answers there, or NULL for a place of the tree in RAM.
 * (fs_lock held.) */
static int mount_add_locked(const char *norm, const struct vfs_ops *ops, void *fs_data) {
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].active && strcmp(mounts[i].mountpoint, norm) == 0) {
            return -EEXIST;
        }
    }

    int slot = -1;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (!mounts[i].active) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return -ENOSPC;
    }

    if (strcmp(norm, "/") != 0) {
        mkdir_p(norm + 1);
    }

    strncpy(mounts[slot].mountpoint, norm, PATH_MAX - 1);
    mounts[slot].mountpoint[PATH_MAX - 1] = '\0';
    mounts[slot].ops = ops;
    mounts[slot].fs_data = fs_data;
    mounts[slot].active = true;
    return 0;
}

int vfs_register_mount(const char *mountpoint, const struct vfs_ops *ops, void *fs_data) {
    if (!mountpoint || !ops || mountpoint[0] != '/') {
        return -EINVAL;
    }
    acquire_sleep(&fs_lock);
    char norm[PATH_MAX];
    if (vfs_normalize_path_locked(root_inode, mountpoint, norm, sizeof(norm)) < 0) {
        release_sleep(&fs_lock);
        return -EINVAL;
    }

    int rc = mount_add_locked(norm, ops, fs_data);
    release_sleep(&fs_lock);
    if (rc < 0) {
        return rc;
    }

    kprintf("[vfs]  mounted %s at %s\n", ops->name ? ops->name : "fs", norm);
    return 0;
}

/* A place of the tree in RAM over a root on the disk: MOUNTPOINT is what the
 * tree in the image has under that name, and the disk has no say there.  Its
 * mountpoint is the longer, so it is found before the root's, and it answers
 * as no filesystem: every path under it goes as a path of the tree in RAM. */
int vfs_register_ram(const char *mountpoint) {
    if (!mountpoint || mountpoint[0] != '/' || strcmp(mountpoint, "/") == 0) {
        return -EINVAL;
    }
    acquire_sleep(&fs_lock);
    char norm[PATH_MAX];
    if (vfs_normalize_path_locked(root_inode, mountpoint, norm, sizeof(norm)) < 0) {
        release_sleep(&fs_lock);
        return -EINVAL;
    }
    int rc = mount_add_locked(norm, NULL, NULL);
    release_sleep(&fs_lock);
    return rc;
}

/* The mount at MOUNTPOINT is gone: no path goes to it from here on.  What it
 * holds is let go of by what held it.  Called at the boot, where a root on the
 * disk turns out to be none to boot from. */
int vfs_unregister_mount(const char *mountpoint) {
    if (!mountpoint || mountpoint[0] != '/') {
        return -EINVAL;
    }
    acquire_sleep(&fs_lock);
    char norm[PATH_MAX];
    if (vfs_normalize_path_locked(root_inode, mountpoint, norm, sizeof(norm)) < 0) {
        release_sleep(&fs_lock);
        return -EINVAL;
    }
    int rc = -ENOENT;
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (mounts[i].active && strcmp(mounts[i].mountpoint, norm) == 0) {
            mounts[i].active = false;
            mounts[i].ops = NULL;
            mounts[i].fs_data = NULL;
            rc = 0;
            break;
        }
    }
    release_sleep(&fs_lock);
    return rc;
}

/* Said once the mounts are made, and before the first process: whether the
 * root is where it was wanted.  With no filesystem at /, the tree in the
 * image is the root, as it always was.  With one, the disk must have
 * /bin/init, or it is no root to boot from: the mount is taken away, and the
 * caller boots the tree in the image, with the disk at /disk.  Where the root
 * stays on the disk, /dev and /tmp are the tree in RAM's over it, and a
 * process starts in the root of the disk. */
bool fs_boot_root(void) {
    struct vfs_mount *mnt = vfs_get_mount("/");
    if (!mnt || !mnt->ops) {
        return true;
    }
    struct inode *init = fs_resolve(NULL, "/bin/init");
    bool to_boot = init && init->type == FT_FILE && init->size > 0;
    if (init) {
        fs_inode_put(init);
    }
    if (!to_boot) {
        vfs_unregister_mount("/");
        kprintf("[vfs]  the root on the disk has no /bin/init: the tree in the image is booted\n");
        return false;
    }
    vfs_register_ram("/dev");
    vfs_register_ram("/tmp");
    start_root = fs_resolve(NULL, "/");
    kprintf("[vfs]  the root is on the disk, and /dev and /tmp are the tree in RAM\n");
    return true;
}

struct inode *fs_start_root(void) {
    return start_root ? start_root : root_inode;
}

int vfs_register_dev_rdev(const char *path, uint16_t major, uint16_t minor) {
    if (!path || !*path) {
        return -EINVAL;
    }
    acquire_sleep(&fs_lock);
    struct inode *dev_dir = mkdir_p("dev");
    /* split "pts/0" -> dir "pts", leaf "0" */
    char dirpart[NAME_MAX];
    const char *leaf = path;
    const char *slash = strchr(path, '/');
    struct inode *parent = dev_dir;
    if (slash) {
        size_t dl = (size_t)(slash - path);
        if (dl >= sizeof(dirpart)) {
            release_sleep(&fs_lock);
            return -EINVAL;
        }
        memcpy(dirpart, path, dl);
        dirpart[dl] = '\0';
        struct inode *sub = find_child(dev_dir, dirpart);
        if (!sub) {
            sub = alloc_inode(FT_DIR, dirpart, dev_dir);
            if (!sub) {
                release_sleep(&fs_lock);
                return -ENOMEM;
            }
        }
        parent = sub;
        leaf = slash + 1;
    }
    struct inode *in = find_child(parent, leaf);
    if (in && in->type == FT_DEV) {
        in->rdev_major = major;
        in->rdev_minor = minor;
        release_sleep(&fs_lock);
        return 0;
    }
    if (!in) {
        in = alloc_inode(FT_DEV, leaf, parent);
        if (!in) {
            release_sleep(&fs_lock);
            return -ENOMEM;
        }
    }
    if (!in->dev) {
        in->dev = (struct vfs_dev *)kzalloc(sizeof(*in->dev));
        if (!in->dev) {
            release_sleep(&fs_lock);
            return -ENOMEM;
        }
    }
    in->rdev_major = major;
    in->rdev_minor = minor;
    release_sleep(&fs_lock);
    return 0;
}

int vfs_register_dev(const char *name, dev_read_fn read_fn, dev_write_fn write_fn,
                     dev_ioctl_fn ioctl_fn, void *priv) {
    if (!name || !*name || strchr(name, '/') != NULL) {
        return -EINVAL;
    }
    acquire_sleep(&fs_lock);
    struct inode *dev_dir = mkdir_p("dev");
    struct inode *in = find_child(dev_dir, name);
    if (in) {
        if (in->type != FT_DEV) {
            release_sleep(&fs_lock);
            return -EEXIST;
        }
    } else {
        in = alloc_inode(FT_DEV, name, dev_dir);
        if (!in) {
            release_sleep(&fs_lock);
            return -ENOMEM;
        }
    }

    struct vfs_dev *dev = in->dev;
    if (!dev) {
        dev = (struct vfs_dev *)kzalloc(sizeof(*dev));
        if (!dev) {
            release_sleep(&fs_lock);
            return -ENOMEM;
        }
        in->dev = dev;
    }
    dev->read  = read_fn;
    dev->write = write_fn;
    dev->ioctl = ioctl_fn;
    dev->priv  = priv;
    release_sleep(&fs_lock);
    return 0;
}

/* Plug a poll readiness callback into a registered device, found by its
 * /dev name (drivers register the node before their poll handler exists). */
void vfs_dev_set_poll(const char *name, dev_poll_fn poll_fn) {
    if (!name || !*name) {
        return;
    }
    acquire_sleep(&fs_lock);
    struct inode *dev_dir = find_child(fs_root(), "dev");
    struct inode *in = dev_dir ? find_child(dev_dir, name) : NULL;
    if (in && in->type == FT_DEV && in->dev) {
        in->dev->poll = poll_fn;
    }
    release_sleep(&fs_lock);
}

void vfs_dev_set_read_nb(const char *name, dev_read_fn read_fn) {
    if (!name || !*name) {
        return;
    }
    acquire_sleep(&fs_lock);
    struct inode *dev_dir = find_child(fs_root(), "dev");
    struct inode *in = dev_dir ? find_child(dev_dir, name) : NULL;
    if (in && in->type == FT_DEV && in->dev) {
        in->dev->read_nb = read_fn;
    }
    release_sleep(&fs_lock);
}

/* Built-in character devices: /dev/console, /dev/null, /dev/zero */

static ssize_t console_dev_read(void *priv, uint32_t off, void *dst, size_t len) {
    /* Unused for open() (the tty layer intercepts /dev/console), kept for
     * any direct dev-table access */
    (void)priv;
    (void)off;
    if (len == 0) {
        return 0;
    }
    return tty_read_slave(tty_console(), dst, len, false);
}

static ssize_t console_dev_write(void *priv, uint32_t off, const void *src, size_t len) {
    (void)priv;
    (void)off;
    uart_write_buf((const char *)src, len);
    return (ssize_t)len;
}

static ssize_t null_dev_read(void *priv, uint32_t off, void *dst, size_t len) {
    (void)priv;
    (void)off;
    (void)dst;
    (void)len;
    return 0;
}

static ssize_t null_dev_write(void *priv, uint32_t off, const void *src, size_t len) {
    (void)priv;
    (void)off;
    (void)src;
    return (ssize_t)len;
}

static ssize_t zero_dev_read(void *priv, uint32_t off, void *dst, size_t len) {
    (void)priv;
    (void)off;
    memset(dst, 0, len);
    return (ssize_t)len;
}

static ssize_t zero_dev_write(void *priv, uint32_t off, const void *src, size_t len) {
    (void)priv;
    (void)off;
    (void)src;
    return (ssize_t)len;
}

static ssize_t urandom_dev_read(void *priv, uint32_t off, void *dst, size_t len) {
    (void)priv;
    (void)off;
    rand_bytes(dst, len);
    return (ssize_t)len;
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
        /* What the archive says the file was given: its permission bits, and
         * the second of its last change.  The files of a system that builds
         * itself keep both, as the files they were made from once had */
        uint32_t fmode = (uint32_t)parse_octal((const char *)(hdr + 100), 8) & 07777;
        uint64_t fmtime_ns = parse_octal((const char *)(hdr + 136), 12) * 1000000000UL;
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
                struct inode *dir = mkdir_p(rel);
                if (dir) {
                    dir->mode = fmode;
                    dir->mtime_ns = fmtime_ns;
                }
            } else if (typeflag == '0' || typeflag == '\0' || typeflag == 'p' || typeflag == '2') {
                /* a file, a named pipe or a link: made as one, with nothing
                 * in it yet */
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
                        in = alloc_inode(typeflag == 'p' ? FT_FIFO : typeflag == '2' ? FT_LNK : FT_FILE,
                                         fname, parent);
                    }
                    if (!in) {
                        kpanic("fs: out of memory allocating inode");
                    }
                    if (typeflag == '2') {
                        /* a link: what it names is its content, as a link of
                         * the tree in RAM keeps it */
                        size_t tlen = strnlen((const char *)(hdr + 157), 100);
                        ssize_t w = inode_write_bytes(in, 0, hdr + 157, tlen);
                        if (w != (ssize_t)tlen) {
                            kpanic("fs: failed to unpack the link %s", rel);
                        }
                    } else if (fsize > 0) {
                        ssize_t w = inode_write_bytes(in, 0, data + off, (size_t)fsize);
                        if (w != (ssize_t)fsize) {
                            kpanic("fs: failed to unpack %s (%lu bytes)", rel, fsize);
                        }
                    }
                    in->mode = fmode;
                    in->mtime_ns = fmtime_ns;
                    unpacked++;
                }
            }
        }

        off += ALIGN_UP(fsize, 512);
    }

    kprintf("[fs]   unpacked %d files from initrd (%lu bytes)\n", unpacked, (uint64_t)size);
}

void fs_init(const void *initrd_start, size_t initrd_size) {
    sleeplock_init(&fs_lock, "fs_lock");
    spin_init(&pipe_lock);

    memset(files, 0, sizeof(files));
    memset(pipes, 0, sizeof(pipes));
    memset(mounts, 0, sizeof(mounts));
    next_ino = 1;

    root_inode = alloc_inode(FT_DIR, "/", NULL);
    if (!root_inode) {
        kpanic("fs: failed to allocate root inode");
    }
    alloc_inode(FT_DIR, "dev", root_inode);
    alloc_inode(FT_DIR, "tmp", root_inode);

    if (vfs_register_dev("console", console_dev_read, console_dev_write, NULL, NULL) < 0 ||
        vfs_register_dev("tty", console_dev_read, console_dev_write, NULL, NULL) < 0 ||
        vfs_register_dev("null", null_dev_read, null_dev_write, NULL, NULL) < 0 ||
        vfs_register_dev("zero", zero_dev_read, zero_dev_write, NULL, NULL) < 0 ||
        vfs_register_dev("urandom", urandom_dev_read, null_dev_write, NULL, NULL) < 0 ||
        vfs_register_dev("random", urandom_dev_read, null_dev_write, NULL, NULL) < 0) {
        kpanic("fs: failed to register core devices");
    }

    if (initrd_start && initrd_size >= 512) {
        unpack_initrd((const uint8_t *)initrd_start, initrd_size);
    /* /tmp is everyone's to write in, and keeps each name for its owner: the
     * archive gives the directory its own bits, as it does every directory */
    struct inode *tmp_dir = find_child(root_inode, "tmp");
    if (tmp_dir) {
        tmp_dir->mode = 01777;
    }
    }
}

struct file *fs_open_console(uint32_t flags) {
    /* The console is tty 0 (raw Malix behaviour preserved) */
    struct tty *t = tty_console();
    acquire_sleep(&fs_lock);
    struct inode *in = resolve_locked(root_inode, "/dev/console", SYMLINK_MAX_DEPTH);
    struct file *f = NULL;
    if (!in) {
        release_sleep(&fs_lock);
        return NULL;
    }
    f = alloc_file();
    if (!f) {
        inode_put_locked(in);
        release_sleep(&fs_lock);
        return NULL;
    }
    f->type = FT_TTY;
    f->flags = flags;
    f->inode = in;
    f->tty = t;
    f->tty_master = false;
    release_sleep(&fs_lock);
    return f;
}


/* Follow a resolved symlink inode to its final target for open().
 * Consumes the passed reference; returns a ref'd final inode or NULL
 * (*err_out set to -ELOOP/-ENOENT). */
static struct inode *open_follow_locked(struct inode *in, const char *canon,
                                        uint32_t flags, int *err_out) {
    int depth = SYMLINK_MAX_DEPTH;
    while (in && in->type == FT_LNK) {
        if ((flags & O_NOFOLLOW) || depth <= 0) {
            inode_put_locked(in);
            if (err_out) *err_out = -ELOOP;
            return NULL;
        }
        depth--;
        char target[PATH_MAX];
        if (symlink_target_locked(in, target, sizeof(target)) < 0) {
            inode_put_locked(in);
            if (err_out) *err_out = -ELOOP;
            return NULL;
        }
        inode_put_locked(in);
        in = NULL;
        if (target[0] == '/') {
            in = resolve_locked(root_inode, target, depth);
        } else {
            /* Relative target: re-resolve the link's directory, then the
             * target beneath it */
            char dirc[PATH_MAX];
            const char *last = NULL;
            for (const char *q = canon; *q; q++) {
                if (*q == '/') last = q;
            }
            if (!last || last == canon) {
                in = resolve_locked(root_inode, target, depth);
            } else {
                size_t dl = (size_t)(last - canon);
                if (dl >= sizeof(dirc)) {
                    if (err_out) *err_out = -ENAMETOOLONG;
                    return NULL;
                }
                memcpy(dirc, canon, dl);
                dirc[dl] = '\0';
                struct inode *dir = resolve_locked(root_inode, dirc, depth);
                if (dir) {
                    in = resolve_locked(dir, target, depth);
                    inode_put_locked(dir);
                }
            }
        }
        if (!in) {
            if (err_out) *err_out = -ENOENT;
            return NULL;
        }
    }
    return in;
}

/* Intercept terminal device opens: console/tty -> tty0 slave; ptmx ->
 * pty master; pts/N -> pty slave; tty -> the session's controlling tty
 * (falling back to the console).  fs_lock held. */
static struct file *tty_open_locked(const char *canon, uint32_t flags, int *err_out) {
    struct file *f = NULL;
    struct inode *in = NULL;
    struct tty *t = NULL;
    bool master = false;

    if (strcmp(canon, "/dev/ptmx") == 0 || strcmp(canon, "/dev/ptc") == 0) {
        t = tty_pty_alloc();
        if (!t) {
            if (err_out) *err_out = -ENXIO;
            return NULL;
        }
        if (tty_master_open(t) < 0) {
            if (err_out) *err_out = -ENXIO;
            return NULL;
        }
        master = true;
        in = resolve_locked(root_inode, "/dev/ptmx", SYMLINK_MAX_DEPTH);
    } else if (strncmp(canon, "/dev/pts/", 9) == 0) {
        int n = -1;
        const char *q = canon + 9;
        bool ok = *q != '\0';
        while (*q) {
            if (*q < '0' || *q > '9') {
                ok = false;
                break;
            }
            n = (n < 0 ? 0 : n) * 10 + (*q - '0');
            q++;
        }
        if (!ok || n < 0 || n >= TTY_PTY_COUNT) {
            if (err_out) *err_out = -ENXIO;
            return NULL;
        }
        t = tty_get(n + 1);
        if (tty_slave_open(t) < 0) {
            if (err_out) *err_out = -ENXIO;
            return NULL;
        }
        char pbuf[24];
        strcpy(pbuf, "/dev/pts/");
        char num[4];
        int v = n;
        int k = 0;
        if (v == 0) {
            num[k++] = '0';
        } else {
            char tmp[4];
            int m = 0;
            while (v > 0) {
                tmp[m++] = (char)('0' + v % 10);
                v /= 10;
            }
            while (m > 0) {
                num[k++] = tmp[--m];
            }
        }
        num[k] = '\0';
        {
            char *pp = pbuf;
            while (*pp) {
                pp++;
            }
            char *qq = num;
            while (*qq) {
                *pp++ = *qq++;
            }
            *pp = '\0';
        }
        in = resolve_locked(root_inode, pbuf, SYMLINK_MAX_DEPTH);
    } else if (strcmp(canon, "/dev/console") == 0) {
        t = tty_console();
        in = resolve_locked(root_inode, "/dev/console", SYMLINK_MAX_DEPTH);
    } else if (strcmp(canon, "/dev/tty") == 0) {
        /* the session's controlling tty; fall back to the console */
        struct proc *cur = proc_current();
        t = NULL;
        if (cur && cur->sid > 0) {
            /* /dev/tty: the session's controlling tty */
            for (int i = 0; i < TTY_COUNT; i++) {
                struct tty *cand = tty_get(i);
                if (cand && cand->used && cand->session == cur->sid) {
                    t = cand;
                    break;
                }
            }
        }
        if (!t) {
            t = tty_console();
        }
        if (t != tty_console() && tty_slave_open(t) < 0) {
            /* a controlling pty counts its /dev/tty files on the slave side:
             * closing one must not hang the master up while the session
             * still holds the terminal */
            if (err_out) *err_out = -ENXIO;
            return NULL;
        }
        in = resolve_locked(root_inode, "/dev/tty", SYMLINK_MAX_DEPTH);
        (void)0;
    } else {
        return NULL; /* not a tty path */
    }

    f = alloc_file();
    if (!f) {
        if (in) {
            inode_put_locked(in);
        }
        if (err_out) *err_out = -EMFILE;
        return NULL;
    }
    f->type = FT_TTY;
    f->flags = flags;
    f->inode = in;
    f->tty = t;
    f->tty_master = master;
    return f;
}

/* Error for a mutating call on a mount that does not implement it: a
 * read-only filesystem says so, the pseudo-filesystems say EPERM as before. */
static int vfs_readonly_err(const struct vfs_mount *mnt) {
    return (mnt->ops && mnt->ops->readonly) ? -EROFS : -EPERM;
}

/* An open, where a link which is the last name of the path is opened as what
 * it names, DEPTH links one inside another at the most; O_NOFOLLOW takes the
 * link for what it is, which is no file to open. */
static struct file *fs_open_depth(struct inode *cwd, const char *path, uint32_t flags, uint32_t mode,
                                  int *err_out, int depth) {
    acquire_sleep(&fs_lock);
    char canon[PATH_MAX];
    if (vfs_normalize_path_locked(cwd, path, canon, sizeof(canon)) < 0) {
        release_sleep(&fs_lock);
        if (err_out) *err_out = -EINVAL;
        return NULL;
    }

    struct file *tty_f = tty_open_locked(canon, flags, err_out);
    if (tty_f) {
        release_sleep(&fs_lock);
        return tty_f;
    }

    uint32_t acc = flags & O_ACCMODE;
    const char *rel = "";
    struct vfs_mount *mnt = fs_mount_of(canon, &rel);
    struct inode *in = NULL;

    if (mnt) {
        int rc = -ENOENT;
        if (mnt->ops && mnt->ops->lookup) {
            rc = mnt->ops->lookup(mnt, rel, &in);
        }
        if (rc == -EACCES) {
            /* a directory of the way does not let itself be searched */
            release_sleep(&fs_lock);
            if (err_out) *err_out = rc;
            return NULL;
        }
        if (rc < 0 || !in) {
            if (!(flags & O_CREAT)) {
                release_sleep(&fs_lock);
                if (err_out) *err_out = -ENOENT;
                return NULL;
            }
            if (!mnt->ops || !mnt->ops->create) {
                release_sleep(&fs_lock);
                if (err_out) *err_out = vfs_readonly_err(mnt);
                return NULL;
            }
            rc = may_make_in_locked(canon);
            if (rc) {
                release_sleep(&fs_lock);
                if (err_out) *err_out = rc;
                return NULL;
            }
            rc = mnt->ops->create(mnt, rel, FT_FILE, mode, &in);
            if (rc < 0 || !in) {
                release_sleep(&fs_lock);
                if (err_out) *err_out = rc < 0 ? rc : -EIO;
                return NULL;
            }
        }
        in = attach_mount_inode_locked(mnt, rel, in);
        if (!in) {
            release_sleep(&fs_lock);
            if (err_out) *err_out = -ENOMEM;
            return NULL;
        }
        if (in->type == FT_LNK) {
            char target[PATH_MAX];
            char through[PATH_MAX];
            ssize_t n = (depth > 0 && !(flags & O_NOFOLLOW) && mnt->ops->readlink)
                            ? mnt->ops->readlink(mnt, in, target, sizeof(target)) : -1;
            int built = (n > 0) ? link_through_locked(mnt, rel, target, through, sizeof(through)) : -1;
            inode_put_locked(in);
            release_sleep(&fs_lock);
            if (built < 0) {
                if (err_out) *err_out = (flags & O_NOFOLLOW) ? -ELOOP : -ENOENT;
                return NULL;
            }
            /* what the link names is opened as any path is: it may be on this
             * disk, on another, or in the tree in RAM; and it is not made */
            return fs_open_depth(root_inode, through, flags & ~(O_CREAT | O_EXCL), mode, err_out,
                                 depth - 1);
        }
        int amay = open_may_locked(in, flags);
        if (amay) {
            inode_put_locked(in);
            release_sleep(&fs_lock);
            if (err_out) *err_out = amay;
            return NULL;
        }
        if (in->type == FT_DIR && acc != O_RDONLY) {
            inode_put_locked(in);
            release_sleep(&fs_lock);
            if (err_out) *err_out = -EISDIR;
            return NULL;
        }
        if (in->type == FT_FILE && (flags & O_TRUNC) && (acc == O_WRONLY || acc == O_RDWR)) {
            if (!mnt->ops || !mnt->ops->truncate) {
                inode_put_locked(in);
                release_sleep(&fs_lock);
                if (err_out) *err_out = vfs_readonly_err(mnt);
                return NULL;
            }
            int trc = mnt->ops->truncate(in, 0);
            if (trc < 0) {
                inode_put_locked(in);
                release_sleep(&fs_lock);
                if (err_out) *err_out = trc;
                return NULL;
            }
        }
    } else {
        in = ramfs_resolve_canon(canon);
        if (!in) {
            if (!(flags & O_CREAT)) {
                release_sleep(&fs_lock);
                if (err_out) *err_out = -ENOENT;
                return NULL;
            }
            char leaf[NAME_MAX];
            struct inode *parent = ramfs_resolve_parent_canon(canon, leaf);
            if (!parent || parent->type != FT_DIR) {
                release_sleep(&fs_lock);
                if (err_out) *err_out = -ENOENT;
                return NULL;
            }
            int pmay = search_ok_locked(parent);
            if (pmay == 0) {
                pmay = fs_may_access(parent, MAY_WRITE);
            }
            if (pmay) {
                release_sleep(&fs_lock);
                if (err_out) *err_out = pmay;
                return NULL;
            }
            if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
                release_sleep(&fs_lock);
                if (err_out) *err_out = -EINVAL;
                return NULL;
            }
            struct inode *made = alloc_inode(FT_FILE, leaf, parent);
            if (!made) {
                release_sleep(&fs_lock);
                if (err_out) *err_out = -ENOMEM;
                return NULL;
            }
            made->mode = mode & 07777;
            in = made;
        }
        inode_get_locked(in);
        int smay = search_ok_locked(in);
        if (smay == 0) {
            smay = open_may_locked(in, flags);
        }
        if (smay) {
            inode_put_locked(in);
            release_sleep(&fs_lock);
            if (err_out) *err_out = smay;
            return NULL;
        }

        if (in->type == FT_LNK) {
            in = open_follow_locked(in, canon, flags, err_out);
            if (!in) {
                release_sleep(&fs_lock);
                return NULL;
            }
        }
        if (in->type == FT_DIR && acc != O_RDONLY) {
            inode_put_locked(in);
            release_sleep(&fs_lock);
            if (err_out) *err_out = -EISDIR;
            return NULL;
        }
        if (in->type == FT_FILE && (flags & O_TRUNC) && (acc == O_WRONLY || acc == O_RDWR)) {
            free_inode_pages(in);
        }
    }

    if (in->type == FT_FIFO) {
        return fifo_open(in, flags, err_out);
    }

    struct file *f = alloc_file();
    if (!f) {
        inode_put_locked(in);
        release_sleep(&fs_lock);
        if (err_out) *err_out = -EMFILE;
        return NULL;
    }
    f->type = in->type;
    f->flags = flags;
    f->inode = in;
    f->offset = (in->type == FT_FILE && (flags & O_APPEND)) ? in->size : 0;
    release_sleep(&fs_lock);
    return f;
}

struct file *fs_file_dup(struct file *f) {
    if (!f) {
        return NULL;
    }
    acquire_sleep(&fs_lock);
    (void)ref_add(&f->refcnt, 1);
    release_sleep(&fs_lock);
    return f;
}

/* The same on a file whose reference is held by a table of descriptors whose
 * lock the caller holds: the table's reference is not let go of under that
 * lock, and so the file is not either. */
struct file *fs_file_hold(struct file *f) {
    if (f) {
        (void)ref_add(&f->refcnt, 1);
    }
    return f;
}

void fs_close(struct file *f) {
    if (!f) {
        return;
    }
    acquire_sleep(&fs_lock);
    if (f->refcnt == 0) {
        release_sleep(&fs_lock);
        return;
    }
    if (ref_add(&f->refcnt, -1) > 0) {
        release_sleep(&fs_lock);
        return;
    }

    uint32_t       type       = f->type;
    struct pipe   *pipe       = f->pipe;
    bool           pipe_write = f->pipe_write;
    struct socket *sock       = f->sock;
    void          *epoll_obj  = f->epoll;
    struct tty    *tty        = f->tty;
    bool           tty_master = f->tty_master;
    struct inode  *inode      = f->inode;
    uint32_t       acc        = f->flags & O_ACCMODE;
    /* The description is going, and its flock lock with it: before the place
     * it has in the table of files is given to another.  Who waits for a
     * lock is woken outside the lock of the files. */
    bool           lock_wake  = filelock_file_gone(f);
    memset(f, 0, sizeof(*f));
    release_sleep(&fs_lock);
    if (lock_wake) {
        filelock_wake();
    }

    if (type == FT_EPOLL && epoll_obj) {
        kfree(epoll_obj);
    }
    if (type == FT_TTY && tty) {
        if (tty_master) {
            tty_master_close(tty);
        } else if (tty != tty_console()) {
            tty_slave_close(tty);
        }
    }

    if (type == FT_FILE && inode && inode->mount) {
        /* Close of a persistent file: write back dirty page-cache pages
         * (writable handles), then drop clean cache-only pages so MemFree
         * returns to its pre-operation value (also done at process exit for
         * exec'ed inodes). */
        struct pc_key key = { inode->mount, inode->ino };
        /* a file let go of its name is not written back: what it holds goes
         * with the last that holds it */
        if (acc != O_RDONLY && !inode->unlinked) {
            pagecache_sync_key(key);
        }
        pagecache_evict_clean(key);
    }

    if (type == FT_PIPE && pipe) {
        uint8_t *pages[PIPE_PAGES];
        spin_lock(&pipe_lock);
        if (pipe_write) {
            if (pipe->writers > 0) pipe->writers--;
        }
        /* a named pipe's descriptor opened for reading and writing is both
         * of its ends */
        if (!pipe_write || acc == O_RDWR) {
            if (pipe->readers > 0) pipe->readers--;
        }
        proc_wakeup(pipe);
        if (pipe->readers == 0 && pipe->writers == 0) {
            pipe_gone_locked(pipe, pages);
        } else {
            memset(pages, 0, sizeof(pages));
        }
        spin_unlock(&pipe_lock);
        pipe_pages_free(pages);
        /* EOF for readers (last writer gone) / EPIPE+POLLOUT for writers is
         * a poll event: a select() on the pipe must rescan */
        poll_wake();
    }
    if (type == FT_SOCK && sock) {
        sock_close(sock);
    }
    if (inode) {
        fs_inode_put(inode);
    }
}

struct file *fs_file_alloc_epoll(void *epoll_obj) {
    acquire_sleep(&fs_lock);
    struct file *f = alloc_file();
    if (!f) {
        release_sleep(&fs_lock);
        return NULL;
    }
    f->type  = FT_EPOLL;
    f->flags = O_RDWR;
    f->epoll = epoll_obj;
    release_sleep(&fs_lock);
    return f;
}

struct file *fs_file_from_socket(struct socket *sock) {
    if (!sock) {
        return NULL;
    }
    acquire_sleep(&fs_lock);
    struct file *f = alloc_file();
    if (!f) {
        release_sleep(&fs_lock);
        return NULL;
    }
    f->type  = FT_SOCK;
    f->flags = O_RDWR;
    f->sock  = sock;
    release_sleep(&fs_lock);
    return f;
}

/* where a byte at POS of what a pipe holds is: a page of the sixteen, and
 * where in it */
static inline uint8_t *pipe_at(struct pipe *p, uint32_t pos) {
    return p->pages[(pos / PAGE_SIZE) % PIPE_PAGES] + (pos % PAGE_SIZE);
}

static ssize_t pipe_read(struct pipe *p, void *buf, size_t count, bool nonblock) {
    uint8_t *d = (uint8_t *)buf;
    if (count == 0) {
        return 0;
    }
    uint64_t daif = spin_lock_irqsave(&pipe_lock);
    while (p->rpos == p->wpos) {
        if (p->writers == 0) {
            spin_unlock_irqrestore(&pipe_lock, daif);
            return 0; /* EOF */
        }
        if (nonblock) {
            spin_unlock_irqrestore(&pipe_lock, daif);
            return -EAGAIN;
        }
        if (proc_current() && sig_actionable_mask(proc_current()) != 0) {
            spin_unlock_irqrestore(&pipe_lock, daif);
            return -EINTR;
        }
        proc_sleep_unlock(p, &pipe_lock);
    }
    size_t n = 0;
    while (n < count && p->rpos < p->wpos) {
        d[n++] = *pipe_at(p, p->rpos);
        p->rpos++;
    }
    proc_wakeup(p);
    poll_wake(); /* write space freed */
    spin_unlock_irqrestore(&pipe_lock, daif);
    return (ssize_t)n;
}

static ssize_t pipe_write(struct pipe *p, const void *buf, size_t count, bool nonblock) {
    const uint8_t *s = (const uint8_t *)buf;
    size_t n = 0;
    uint64_t daif = spin_lock_irqsave(&pipe_lock);
    while (n < count) {
        if (p->readers == 0) {
            spin_unlock_irqrestore(&pipe_lock, daif);
            return n > 0 ? (ssize_t)n : -EPIPE;
        }
        if (p->wpos - p->rpos == PIPE_BUF_SIZE) {
            if (nonblock) {
                spin_unlock_irqrestore(&pipe_lock, daif);
                return n > 0 ? (ssize_t)n : -EAGAIN;
            }
            if (proc_current() && sig_actionable_mask(proc_current()) != 0) {
                spin_unlock_irqrestore(&pipe_lock, daif);
                return n > 0 ? (ssize_t)n : -EINTR;
            }
            proc_wakeup(p);
            proc_sleep_unlock(p, &pipe_lock);
            continue;
        }
        *pipe_at(p, p->wpos) = s[n++];
        p->wpos++;
    }
    proc_wakeup(p);
    poll_wake(); /* data arrived for readers */
    spin_unlock_irqrestore(&pipe_lock, daif);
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
    if (f->type == FT_TTY) {
        ssize_t n = f->tty_master
            ? tty_read_master(f->tty, buf, count, (f->flags & O_NONBLOCK) != 0)
            : tty_read_slave(f->tty, buf, count, (f->flags & O_NONBLOCK) != 0);
        return n;
    }
    if (f->type == FT_DEV) {
        if (!f->inode || !f->inode->dev || !f->inode->dev->read) {
            return -EIO;
        }
        struct vfs_dev *dev = f->inode->dev;
        ssize_t n = ((f->flags & O_NONBLOCK) && dev->read_nb)
                        ? dev->read_nb(dev->priv, f->offset, buf, count)
                        : dev->read(dev->priv, f->offset, buf, count);
        if (n > 0) {
            f->offset += (uint32_t)n;
        }
        return n;
    }
    if (f->type == FT_PIPE) {
        return pipe_read(f->pipe, buf, count, (f->flags & O_NONBLOCK) != 0);
    }
    if (f->type == FT_SOCK) {
        if (f->flags & O_NONBLOCK) {
            return sock_recv_nb(f->sock, buf, count);
        }
        return sock_recv(f->sock, buf, count);
    }
    if (f->type == FT_FILE) {
        acquire_sleep(&fs_lock);
        ssize_t n = read_inode_locked(f->inode, f->offset, buf, count);
        if (n > 0) {
            f->offset += (uint32_t)n;
        }
        release_sleep(&fs_lock);
        return n;
    }
    return -EISDIR;
}

/* A datagram with its address: what sendto and recvfrom come to.  On a
 * stream socket both are what read and write are. */
ssize_t fs_recvfrom(struct file *f, void *buf, size_t count, uint32_t *ip, uint16_t *port) {
    if (!f) {
        return -EBADF;
    }
    if (f->type != FT_SOCK) {
        return -ENOTSOCK;
    }
    if ((f->flags & O_ACCMODE) == O_WRONLY) {
        return -EBADF;
    }
    return sock_recvfrom(f->sock, buf, count, ip, port, (f->flags & O_NONBLOCK) != 0);
}

ssize_t fs_sendto(struct file *f, const void *buf, size_t count, uint32_t ip, uint16_t port) {
    if (!f) {
        return -EBADF;
    }
    if (f->type != FT_SOCK) {
        return -ENOTSOCK;
    }
    if ((f->flags & O_ACCMODE) == O_RDONLY) {
        return -EBADF;
    }
    return sock_sendto(f->sock, buf, count, ip, port, (f->flags & O_NONBLOCK) != 0);
}

ssize_t fs_write(struct file *f, const void *buf, size_t count) {
    if (!f) {
        return -EBADF;
    }
    uint32_t acc = f->flags & O_ACCMODE;
    if (acc == O_RDONLY) {
        return -EBADF;
    }
    if (f->type == FT_TTY) {
        return f->tty_master
            ? tty_write_master(f->tty, buf, count, (f->flags & O_NONBLOCK) != 0)
            : tty_write_slave(f->tty, buf, count, (f->flags & O_NONBLOCK) != 0);
    }
    if (f->type == FT_DEV) {
        if (!f->inode || !f->inode->dev || !f->inode->dev->write) {
            return -EIO;
        }
        ssize_t n = f->inode->dev->write(f->inode->dev->priv, f->offset, buf, count);
        if (n > 0) {
            f->offset += (uint32_t)n;
        }
        return n;
    }
    if (f->type == FT_PIPE) {
        return pipe_write(f->pipe, buf, count, (f->flags & O_NONBLOCK) != 0);
    }
    if (f->type == FT_SOCK) {
        if (f->flags & O_NONBLOCK) {
            return sock_send_nb(f->sock, buf, count);
        }
        return sock_send(f->sock, buf, count);
    }
    if (f->type == FT_FILE) {
        acquire_sleep(&fs_lock);
        if (!f->inode) {
            release_sleep(&fs_lock);
            return -EBADF;
        }
        if (f->inode->mount) {
            if (!f->inode->mount->ops || !f->inode->mount->ops->write) {
                int rc = vfs_readonly_err(f->inode->mount);
                release_sleep(&fs_lock);
                return rc;
            }
            if (f->flags & O_APPEND) {
                /* The end of the file as it is now, asked of the filesystem:
                 * the inode of a file on a disk is made for each lookup and
                 * keeps the size of then.  An append went on from where its
                 * own descriptor's records ended, and two that appended at
                 * once wrote over each other's.  fs_lock is held across the
                 * write, so no two take the same place. */
                struct malix_stat st;
                if (!f->inode->mount->ops->stat ||
                    f->inode->mount->ops->stat(f->inode, &st) < 0) {
                    st.size = f->inode->size;
                }
                f->offset = st.size;
            }
            ssize_t n = f->inode->mount->ops->write(f->inode, f->offset, buf, count);
            if (n > 0) {
                f->offset += (uint32_t)n;
            }
            release_sleep(&fs_lock);
            return n;
        }
        if (f->flags & O_APPEND) {
            f->offset = f->inode->size;
        }
        ssize_t n = inode_write_bytes(f->inode, f->offset, buf, count);
        if (n > 0) {
            f->offset += (uint32_t)n;
        }
        release_sleep(&fs_lock);
        return n;
    }
    return -EISDIR;
}

int fs_ioctl(struct file *f, uint32_t req, uint64_t arg) {
    if (!f) {
        return -EBADF;
    }
    if (f->type == FT_DEV && f->inode && f->inode->dev && f->inode->dev->ioctl) {
        return f->inode->dev->ioctl(f->inode->dev->priv, req, arg);
    }
    if (f->type == FT_TTY) {
        /* Same dispatch the Linux ABI uses: termios/winsize/pty ioctls on
         * the console, /dev/ptmx and /dev/pts/N; arg is a user VA */
        return tty_ioctl(f->tty, f->tty_master, req, arg, proc_current());
    }
    return -EINVAL;
}

/* (fs_lock held.) */
static int stat_of_locked(struct inode *in, struct malix_stat *st) {
    int rc = 0;
    memset(st, 0, sizeof(*st));
    if (in->mount && in->mount->ops && in->mount->ops->stat) {
        rc = in->mount->ops->stat(in, st);
    } else {
        st->type = in->type;
        st->size = in->size;
        st->ino  = in->ino;
    }
    if (rc == 0) {
        /* What the file was given is the inode's, whatever a filesystem's
         * stat says of its kind and size: every inode is made with a mode,
         * and 0 is one */
        st->mode = in->mode;
        st->mtime_ns = in->mtime_ns;
    }
    return rc;
}

int fs_stat_path(struct inode *cwd, const char *path, struct malix_stat *st) {
    acquire_sleep(&fs_lock);
    struct inode *in = resolve_locked(cwd, path, SYMLINK_MAX_DEPTH);
    int rc = in ? stat_of_locked(in, st) : -ENOENT;
    if (in) {
        inode_put_locked(in);
    }
    release_sleep(&fs_lock);
    return rc;
}

/* lstat: the last name is taken for what it is, a link included */
int fs_stat_path_nofollow(struct inode *cwd, const char *path, struct malix_stat *st) {
    struct inode *in = fs_resolve_nofollow(cwd, path);
    if (!in) {
        return -ENOENT;
    }
    acquire_sleep(&fs_lock);
    int rc = stat_of_locked(in, st);
    inode_put_locked(in);
    release_sleep(&fs_lock);
    return rc;
}

int fs_readdir_idx(struct file *f, uint32_t index, struct malix_dirent *de) {
    if (!f || f->type != FT_DIR || !f->inode) {
        return -ENOTDIR;
    }
    acquire_sleep(&fs_lock);
    if (f->inode->mount) {
        if (!f->inode->mount->ops || !f->inode->mount->ops->readdir) {
            release_sleep(&fs_lock);
            return -ENOSYS;
        }
        int rc = f->inode->mount->ops->readdir(f->inode, index, de);
        release_sleep(&fs_lock);
        return rc;
    }
    uint32_t cur = 0;
    for (struct inode *c = f->inode->first_child; c; c = c->next_sibling) {
        if (cur == index) {
            de->ino  = c->ino;
            de->type = c->type;
            de->size = c->size;
            strncpy(de->name, c->name, NAME_MAX - 1);
            de->name[NAME_MAX - 1] = '\0';
            release_sleep(&fs_lock);
            return 1;
        }
        cur++;
    }
    release_sleep(&fs_lock);
    return 0; /* End of directory */
}

/* A file of the kind TYPE where the path says, in the kernel's tree of files
 * in RAM or on a mounted filesystem, with the permission bits MODE; where the
 * path already has one is -EEXIST.  What mkdir and mknod come to. */
static int make_node(struct inode *cwd, const char *path, uint32_t type, uint32_t mode) {
    acquire_sleep(&fs_lock);
    char canon[PATH_MAX];
    if (vfs_normalize_path_locked(cwd, path, canon, sizeof(canon)) < 0) {
        release_sleep(&fs_lock);
        return -EINVAL;
    }
    /* the root is there, and is a directory: making it again is what making
     * one that is is.  busybox's mkdir -p makes the root on its way down an
     * absolute path, and goes on from EEXIST as Linux gives it */
    if (strcmp(canon, "/") == 0) {
        release_sleep(&fs_lock);
        return -EEXIST;
    }

    const char *rel = "";
    struct vfs_mount *mnt = fs_mount_of(canon, &rel);
    if (mnt) {
        if (rel[0] == '\0') {
            release_sleep(&fs_lock);
            return -EEXIST;
        }
        int amay = may_make_in_locked(canon);
        if (amay) {
            release_sleep(&fs_lock);
            return amay;
        }
        if (!mnt->ops || !mnt->ops->create) {
            release_sleep(&fs_lock);
            return vfs_readonly_err(mnt);
        }
        struct inode *in = NULL;
        int rc = mnt->ops->create(mnt, rel, type, mode, &in);
        if (rc == 0 && in) {
            in->mount = mnt;
            if (in->refcnt == 0) in->refcnt = 1;
            inode_put_locked(in);
        }
        release_sleep(&fs_lock);
        return rc;
    }

    char leaf[NAME_MAX];
    struct inode *parent = ramfs_resolve_parent_canon(canon, leaf);
    if (!parent || parent->type != FT_DIR) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }
    int ramay = search_ok_locked(parent);
    if (ramay == 0) {
        ramay = fs_may_access(parent, MAY_WRITE);
    }
    if (ramay) {
        release_sleep(&fs_lock);
        return ramay;
    }
    if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        release_sleep(&fs_lock);
        return -EEXIST;
    }
    if (find_child(parent, leaf) != NULL) {
        release_sleep(&fs_lock);
        return -EEXIST;
    }
    struct inode *in = alloc_inode(type, leaf, parent);
    if (!in) {
        release_sleep(&fs_lock);
        return -ENOMEM;
    }
    in->mode = mode & 07777;
    release_sleep(&fs_lock);
    return 0;
}

int fs_mkdir(struct inode *cwd, const char *path, uint32_t mode) {
    return make_node(cwd, path, FT_DIR, mode);
}

int fs_mknod(struct inode *cwd, const char *path, uint32_t mode, uint64_t dev) {
    (void)dev; /* what a device would be: no device is made here */
    uint32_t kind = mode & FS_S_IFMT;
    if (kind == FS_S_IFIFO) {
        return make_node(cwd, path, FT_FIFO, mode);
    }
    /* a file where a file is asked for, as where no kind is: Linux makes one
     * of a mode with no kind in it */
    if (kind == FS_S_IFREG || kind == 0U) {
        return make_node(cwd, path, FT_FILE, mode);
    }
    /* a device, a directory or a socket: a device is the kernel's own to
     * have, and the others are not made by mknod on Linux either */
    return -EPERM;
}

/* chmod(2) and utime(2): the file's permission bits, and the time of its
 * last modification, set by the owner of the file or by root.  A symlink is
 * followed to the file it names, as chmod does */
static int inode_chmod_locked(struct inode *in, uint32_t mode) {
    int rc = may_own_locked(in);
    if (rc) {
        return rc;
    }
    in->mode = mode & 07777;
    if (in->mount && in->mount->ops && in->mount->ops->chmod) {
        return in->mount->ops->chmod(in, in->mode);
    }
    return 0;
}

static int inode_utime_locked(struct inode *in, uint64_t mtime_ns) {
    int rc = may_own_locked(in);
    if (rc) {
        return rc;
    }
    in->mtime_ns = mtime_ns;
    if (in->mount && in->mount->ops && in->mount->ops->utime) {
        return in->mount->ops->utime(in, mtime_ns);
    }
    return 0;
}

int fs_chmod(struct inode *cwd, const char *path, uint32_t mode) {
    acquire_sleep(&fs_lock);
    struct inode *in = resolve_locked(cwd, path, SYMLINK_MAX_DEPTH);
    if (!in) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }
    int rc = inode_chmod_locked(in, mode);
    inode_put_locked(in);
    release_sleep(&fs_lock);
    return rc;
}

/* chown: the owner and the group, either of -1 kept as it was.  Root may
 * name anyone; the owner may keep the owner and name for the group its own;
 * a filesystem that keeps no owner says so, -EPERM, as chmod does nowhere */
static int inode_chown_locked(struct inode *in, uint32_t uid, uint32_t gid) {
    struct proc *p = proc_current();
    if (p && !proc_is_root(p)) {
        bool owner = (p->fsuid == in->uid);
        bool ok = owner && (uid == (uint32_t)-1 || uid == in->uid) &&
                  (gid == (uint32_t)-1 || gid == p->fsgid || gid == p->egid);
        if (!ok) {
            return -EPERM;
        }
    }
    if (in->mount) {
        if (!in->mount->ops || !in->mount->ops->chown) {
            return -EPERM;
        }
        return in->mount->ops->chown(in, uid, gid);
    }
    /* The tree in RAM keeps the owner in the kernel's inode, and does with
     * the bits what the disk does: a change of the owner takes the
     * set-user-id bit away and one of the group the set-group-id bit */
    if (uid != (uint32_t)-1) {
        if (in->uid != uid) {
            in->mode &= ~S_ISUID;
        }
        in->uid = uid;
    }
    if (gid != (uint32_t)-1) {
        if (in->gid != gid) {
            in->mode &= ~S_ISGID;
        }
        in->gid = gid;
    }
    return 0;
}

/* lchown, and fchownat with AT_SYMLINK_NOFOLLOW: the path to the last name
 * is taken as any path is, and the last name for what it is, a link
 * included.  GNU tar asks so of every file it unpacks as root, a directory
 * and a plain file among them, and a build that unpacks a tarball stopped
 * at the first of them while this answered EOPNOTSUPP. */
int fs_lchown(struct inode *cwd, const char *path, uint32_t uid, uint32_t gid) {
    acquire_sleep(&fs_lock);
    struct inode *in = resolve_nofollow_locked(cwd, path);
    if (!in) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }
    int rc = inode_chown_locked(in, uid, gid);
    inode_put_locked(in);
    release_sleep(&fs_lock);
    return rc;
}

int fs_chown(struct inode *cwd, const char *path, uint32_t uid, uint32_t gid) {
    acquire_sleep(&fs_lock);
    struct inode *in = resolve_locked(cwd, path, SYMLINK_MAX_DEPTH);
    if (!in) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }
    int rc = inode_chown_locked(in, uid, gid);
    inode_put_locked(in);
    release_sleep(&fs_lock);
    return rc;
}

int fs_fchown(struct file *f, uint32_t uid, uint32_t gid) {
    if (!f || !f->inode) {
        return -EINVAL;
    }
    acquire_sleep(&fs_lock);
    int rc = inode_chown_locked(f->inode, uid, gid);
    release_sleep(&fs_lock);
    return rc;
}

int fs_utime(struct inode *cwd, const char *path, uint64_t mtime_ns) {
    acquire_sleep(&fs_lock);
    struct inode *in = resolve_locked(cwd, path, SYMLINK_MAX_DEPTH);
    if (!in) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }
    int rc = inode_utime_locked(in, mtime_ns);
    inode_put_locked(in);
    release_sleep(&fs_lock);
    return rc;
}

/* The same two through what a descriptor has open: fchmod and futimens.  A
 * pipe, a socket or a terminal has no file to change */
int fs_fchmod(struct file *f, uint32_t mode) {
    if (!f || !f->inode) {
        return -EINVAL;
    }
    acquire_sleep(&fs_lock);
    int rc = inode_chmod_locked(f->inode, mode);
    release_sleep(&fs_lock);
    return rc;
}

int fs_futime(struct file *f, uint64_t mtime_ns) {
    if (!f || !f->inode) {
        return -EINVAL;
    }
    acquire_sleep(&fs_lock);
    int rc = inode_utime_locked(f->inode, mtime_ns);
    release_sleep(&fs_lock);
    return rc;
}

int fs_unlink(struct inode *cwd, const char *path) {
    acquire_sleep(&fs_lock);
    char canon[PATH_MAX];
    if (vfs_normalize_path_locked(cwd, path, canon, sizeof(canon)) < 0) {
        release_sleep(&fs_lock);
        return -EINVAL;
    }

    char uleaf[NAME_MAX];
    struct inode *uparent = parent_of_canon_locked(canon, uleaf, sizeof(uleaf));
    if (uparent) {
        struct inode *file = resolve_nofollow_locked(cwd, path);
        int amay = fs_may_access(uparent, MAY_WRITE);
        if (amay == 0 && file) {
            amay = may_take_name_locked(uparent, file);
        }
        if (file) {
            inode_put_locked(file);
        }
        inode_put_locked(uparent);
        if (amay) {
            release_sleep(&fs_lock);
            return amay;
        }
    }
    const char *rel = "";
    struct vfs_mount *mnt = fs_mount_of(canon, &rel);
    if (mnt) {
        if (rel[0] == '\0') {
            release_sleep(&fs_lock);
            return -EPERM;
        }
        if (!mnt->ops || !mnt->ops->unlink) {
            release_sleep(&fs_lock);
            return vfs_readonly_err(mnt);
        }
        int rc = mnt->ops->unlink(mnt, rel);
        release_sleep(&fs_lock);
        return rc;
    }

    char leaf[NAME_MAX];
    struct inode *parent = ramfs_resolve_parent_canon(canon, leaf);
    if (!parent || parent->type != FT_DIR) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }
    if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        release_sleep(&fs_lock);
        return -EINVAL;
    }

    struct inode **pp = &parent->first_child;
    while (*pp) {
        struct inode *in = *pp;
        if (strcmp(in->name, leaf) == 0) {
            if (in->type == FT_DEV) {
                release_sleep(&fs_lock);
                return -EPERM;
            }
            if (in->type == FT_DIR && in->first_child != NULL) {
                release_sleep(&fs_lock);
                return -ENOTEMPTY;
            }
            *pp = in->next_sibling;
            in->unlinked = true;
            in->parent = NULL;
            in->next_sibling = NULL;
            inode_put_locked(in);
            release_sleep(&fs_lock);
            return 0;
        }
        pp = &in->next_sibling;
    }
    release_sleep(&fs_lock);
    return -ENOENT;
}

int fs_pipe_create(struct file **rf_out, struct file **wf_out) {
    acquire_sleep(&fs_lock);
    struct file *rf = alloc_file();
    if (!rf) {
        release_sleep(&fs_lock);
        return -EMFILE;
    }
    struct file *wf = alloc_file();
    if (!wf) {
        rf->refcnt = 0;
        release_sleep(&fs_lock);
        return -EMFILE;
    }
    release_sleep(&fs_lock);

    spin_lock(&pipe_lock);
    struct pipe *p = NULL;
    for (int i = 0; i < MAX_PIPES; i++) {
        if (!pipes[i].used) {
            p = &pipes[i];
            memset(p, 0, sizeof(*p));
            p->used = true;
            p->readers = 1;
            p->writers = 1;
            break;
        }
    }
    spin_unlock(&pipe_lock);

    if (!p) {
        acquire_sleep(&fs_lock);
        rf->refcnt = 0;
        wf->refcnt = 0;
        release_sleep(&fs_lock);
        return -ENOSPC;
    }

    /* its pages, before either end of it is anyone's */
    for (int i = 0; i < PIPE_PAGES; i++) {
        p->pages[i] = palloc();
        if (!p->pages[i]) {
            while (i-- > 0) {
                pfree(p->pages[i]);
            }
            spin_lock(&pipe_lock);
            p->used = false;
            spin_unlock(&pipe_lock);
            acquire_sleep(&fs_lock);
            rf->refcnt = 0;
            wf->refcnt = 0;
            release_sleep(&fs_lock);
            return -ENOMEM;
        }
    }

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

/* Create a ramfs symlink storing `target` as its content.  ext2 symlinks are
 * not provided (optional per the track scope). */
int fs_symlink(struct inode *cwd, const char *target, const char *linkpath) {
    acquire_sleep(&fs_lock);
    char canon[PATH_MAX];
    if (vfs_normalize_path_locked(cwd, linkpath, canon, sizeof(canon)) < 0) {
        release_sleep(&fs_lock);
        return -EINVAL;
    }
    size_t tlen = strlen(target);
    if (tlen == 0 || tlen >= PATH_MAX) {
        release_sleep(&fs_lock);
        return -EINVAL;
    }
    int amay = may_make_in_locked(canon);
    if (amay) {
        release_sleep(&fs_lock);
        return amay;
    }
    const char *rel = "";
    struct vfs_mount *mnt = fs_mount_of(canon, &rel);
    if (mnt) {
        if (rel[0] == '\0') {
            release_sleep(&fs_lock);
            return -EPERM; /* the root of a mount is not a link */
        }
        if (!mnt->ops->symlink) {
            int rc = vfs_readonly_err(mnt);
            release_sleep(&fs_lock);
            return rc;
        }
        struct inode *in = NULL;
        int rc = mnt->ops->symlink(mnt, rel, target, &in);
        if (rc == 0 && in) {
            struct inode *attached = attach_mount_inode_locked(mnt, rel, in);
            if (attached) {
                inode_put_locked(attached);
            }
        }
        release_sleep(&fs_lock);
        return rc;
    }

    int ramay = may_make_in_locked(canon);
    if (ramay) {
        release_sleep(&fs_lock);
        return ramay;
    }
    char leaf[NAME_MAX];
    struct inode *parent = ramfs_resolve_parent_canon(canon, leaf);
    if (!parent || parent->type != FT_DIR) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }
    if (find_child(parent, leaf) != NULL) {
        release_sleep(&fs_lock);
        return -EEXIST;
    }
    struct inode *in = alloc_inode(FT_LNK, leaf, parent);
    if (!in) {
        release_sleep(&fs_lock);
        return -ENOMEM;
    }
    ssize_t w = inode_write_bytes(in, 0, target, tlen);
    if (w != (ssize_t)tlen) {
        /* Remove the half-made link from the tree and free it */
        struct inode **pp = &parent->first_child;
        while (*pp && *pp != in) {
            pp = &(*pp)->next_sibling;
        }
        if (*pp) {
            *pp = in->next_sibling;
        }
        in->unlinked = true;
        in->parent = NULL;
        in->next_sibling = NULL;
        inode_put_locked(in);
        release_sleep(&fs_lock);
        return -ENOMEM;
    }
    /* alloc ref is the tree reference (same convention as fs_mkdir) */
    release_sleep(&fs_lock);
    return 0;
}

int fs_truncate_inode(struct inode *in, uint32_t size) {
    if (!in || in->type != FT_FILE) {
        return -EINVAL;
    }
    acquire_sleep(&fs_lock);
    int amay = fs_may_access(in, MAY_WRITE);
    if (amay) {
        release_sleep(&fs_lock);
        return amay;
    }
    if (in->mount) {
        if (!in->mount->ops || !in->mount->ops->truncate) {
            int rc = vfs_readonly_err(in->mount);
            release_sleep(&fs_lock);
            return rc;
        }
        int rc = in->mount->ops->truncate(in, size);
        if (rc == 0) {
            in->mtime_ns = timer_walltime_ns();
        }
        release_sleep(&fs_lock);
        return rc;
    }
    if (size < in->size) {
        free_inode_pages(in);
    }
    in->size = size;
    in->mtime_ns = timer_walltime_ns();
    release_sleep(&fs_lock);
    return 0;
}

uint64_t inode_mtime_ns(struct inode *in) {
    return in ? in->mtime_ns : 0;
}

/* link(2): a second name, NEWPATH, for the file OLDPATH names, in one mounted
 * filesystem that keeps hard links; the work is the filesystem's own.  The
 * old name is taken as any path is, and the last of it gone through where it
 * is a symlink when FOLLOW says so: without it the link itself gets a second
 * name, as linkat(2) does by default.  The tree of files in RAM keeps no hard
 * link, and answers -EPERM, which is what Linux answers for a filesystem
 * without one; a name in each of two filesystems is -EXDEV, as for a rename. */
int fs_link(struct inode *cwd_old, const char *oldpath, struct inode *cwd_new,
            const char *newpath, bool follow) {
    acquire_sleep(&fs_lock);
    struct inode *src = follow ? resolve_locked(cwd_old, oldpath, SYMLINK_MAX_DEPTH)
                               : resolve_nofollow_locked(cwd_old, oldpath);
    if (!src) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }

    char canon_new[PATH_MAX];
    if (vfs_normalize_path_locked(cwd_new, newpath, canon_new, sizeof(canon_new)) < 0) {
        inode_put_locked(src);
        release_sleep(&fs_lock);
        return -EINVAL;
    }
    const char *rel_new = "";
    struct vfs_mount *mnt_new = fs_mount_of(canon_new, &rel_new);
    if (src->mount != mnt_new) {
        inode_put_locked(src);
        release_sleep(&fs_lock);
        return -EXDEV; /* a name in each of two filesystems: the tree in RAM is one */
    }
    if (rel_new[0] == '\0') {
        inode_put_locked(src);
        release_sleep(&fs_lock);
        return -EPERM; /* the root of a mount is not linked */
    }
    int amay = may_make_in_locked(canon_new);
    if (amay) {
        inode_put_locked(src);
        release_sleep(&fs_lock);
        return amay;
    }
    if (!mnt_new || !mnt_new->ops || !mnt_new->ops->link) {
        int rc = mnt_new ? vfs_readonly_err(mnt_new) : -EPERM;
        inode_put_locked(src);
        release_sleep(&fs_lock);
        return rc;
    }
    int rc = mnt_new->ops->link(mnt_new, src, rel_new);
    inode_put_locked(src);
    release_sleep(&fs_lock);
    return rc;
}

/* rename(2)/rename(3): an inode under a new name, in place of the one there,
 * in the kernel's tree of files in RAM; or, for two names in one mounted
 * filesystem that renames, the filesystem's own. */
int fs_rename(struct inode *cwd_old, const char *oldpath, struct inode *cwd_new,
              const char *newpath) {
    acquire_sleep(&fs_lock);
    char canon_old[PATH_MAX];
    char canon_new[PATH_MAX];
    if (vfs_normalize_path_locked(cwd_old, oldpath, canon_old, sizeof(canon_old)) < 0 ||
        vfs_normalize_path_locked(cwd_new, newpath, canon_new, sizeof(canon_new)) < 0) {
        release_sleep(&fs_lock);
        return -EINVAL;
    }

    char leaf_old[NAME_MAX];
    char leaf_new[NAME_MAX];
    struct inode *dir_old = parent_of_canon_locked(canon_old, leaf_old, sizeof(leaf_old));
    struct inode *dir_new = parent_of_canon_locked(canon_new, leaf_new, sizeof(leaf_new));
    int amay = 0;
    if (dir_old && dir_new) {
        struct inode *moved = resolve_nofollow_locked(cwd_old, oldpath);
        struct inode *there = resolve_nofollow_locked(cwd_new, newpath);
        amay = fs_may_access(dir_old, MAY_WRITE);
        if (amay == 0) {
            amay = fs_may_access(dir_new, MAY_WRITE);
        }
        if (!amay && moved) {
            amay = may_take_name_locked(dir_old, moved);
        }
        if (!amay && there) {
            amay = may_take_name_locked(dir_new, there);
        }
        if (moved) {
            inode_put_locked(moved);
        }
        if (there) {
            inode_put_locked(there);
        }
    }
    if (dir_old) {
        inode_put_locked(dir_old);
    }
    if (dir_new) {
        inode_put_locked(dir_new);
    }
    if (amay) {
        release_sleep(&fs_lock);
        return amay;
    }

    const char *rel_old = "";
    const char *rel_new = "";
    struct vfs_mount *mnt_old = fs_mount_of(canon_old, &rel_old);
    struct vfs_mount *mnt_new = fs_mount_of(canon_new, &rel_new);
    if (mnt_old != NULL || mnt_new != NULL) {
        if (mnt_old != mnt_new) {
            release_sleep(&fs_lock);
            return -EXDEV; /* a name in each of two filesystems */
        }
        if (rel_old[0] == '\0' || rel_new[0] == '\0') {
            release_sleep(&fs_lock);
            return -EPERM; /* a mount point is not renamed */
        }
        if (!mnt_old->ops || !mnt_old->ops->rename) {
            release_sleep(&fs_lock);
            return vfs_readonly_err(mnt_old);
        }
        int rc = mnt_old->ops->rename(mnt_old, rel_old, rel_new);
        if (rc == 0) {
            rename_follow(mnt_old, rel_old, rel_new);
        }
        release_sleep(&fs_lock);
        return rc;
    }

    struct inode *parent_old = ramfs_resolve_parent_canon(canon_old, leaf_old);
    struct inode *parent_new = ramfs_resolve_parent_canon(canon_new, leaf_new);
    if (!parent_old || !parent_new || parent_old->type != FT_DIR ||
        parent_new->type != FT_DIR) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }
    if (strcmp(leaf_old, ".") == 0 || strcmp(leaf_old, "..") == 0 ||
        strcmp(leaf_new, ".") == 0 || strcmp(leaf_new, "..") == 0) {
        release_sleep(&fs_lock);
        return -EINVAL;
    }

    struct inode *in = find_child(parent_old, leaf_old);
    if (!in) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }
    if (in->type == FT_DEV) {
        release_sleep(&fs_lock);
        return -EPERM;
    }
    struct inode *existing = find_child(parent_new, leaf_new);
    if (existing) {
        if (existing->type == FT_DIR && in->type != FT_DIR) {
            release_sleep(&fs_lock);
            return -EISDIR;
        }
        if (existing->type != FT_DIR && in->type == FT_DIR) {
            release_sleep(&fs_lock);
            return -ENOTDIR;
        }
        if (existing->type == FT_DIR && existing->first_child != NULL) {
            release_sleep(&fs_lock);
            return -ENOTEMPTY;
        }
        /* unlink the target (dev nodes cannot be renamed over) */
        struct inode **pp = &parent_new->first_child;
        while (*pp && *pp != existing) {
            pp = &(*pp)->next_sibling;
        }
        if (*pp) {
            *pp = existing->next_sibling;
            existing->unlinked = true;
            existing->parent = NULL;
            existing->next_sibling = NULL;
            inode_put_locked(existing);
        }
    }
    /* unlink from the old parent and relink under the new one */
    struct inode **pp = &parent_old->first_child;
    while (*pp && *pp != in) {
        pp = &(*pp)->next_sibling;
    }
    if (!*pp) {
        release_sleep(&fs_lock);
        return -ENOENT;
    }
    *pp = in->next_sibling;
    strncpy(in->name, leaf_new, NAME_MAX - 1);
    in->name[NAME_MAX - 1] = '\0';
    in->parent = parent_new;
    in->next_sibling = parent_new->first_child;
    parent_new->first_child = in;
    release_sleep(&fs_lock);
    return 0;
}

/* tty readiness for the poll engine */
uint32_t fs_tty_poll_events(struct file *f) {
    return tty_file_events(f->tty, f->tty_master);
}
