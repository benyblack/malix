#ifndef MALIX_FS_H
#define MALIX_FS_H

#include <malix/syscall.h>
#include <malix/types.h>

#define MAX_FILES        128
#define MAX_PIPES        16
/* A named pipe with an end of it open stands in a table of its own, by the
 * inode that names it: there are never more of them than pipes */
#define MAX_FIFOS        MAX_PIPES
#define MAX_MOUNTS       16
/* What a pipe holds, as a pipe does on Linux: sixteen pages, taken when the
 * pipe is made and given back when its last end is closed.  Debian's dash
 * writes a here document of up to 4096 bytes into a pipe without forking a
 * writer for it, and waits for ever on a pipe that takes less */
#define PIPE_BUF_SIZE    65536U
#define PIPE_PAGES       16

struct inode;
struct vfs_mount;
struct socket;

typedef ssize_t (*dev_read_fn)(void *priv, uint32_t off, void *dst, size_t len);
typedef ssize_t (*dev_write_fn)(void *priv, uint32_t off, const void *src, size_t len);
typedef int     (*dev_ioctl_fn)(void *priv, uint32_t req, uint64_t arg);
/* Readiness for the poll engine (POLL* bits, 0 = nothing ready) */
typedef uint32_t (*dev_poll_fn)(void *priv);

struct vfs_dev {
    dev_read_fn  read;
    dev_write_fn write;
    dev_ioctl_fn ioctl;
    dev_poll_fn  poll; /* optional: without it the device reports always-ready */
    dev_read_fn  read_nb; /* optional: read() on a descriptor with O_NONBLOCK */
    void        *priv;
};

struct vfs_ops {
    const char *name;
    int     (*lookup)(struct vfs_mount *mnt, const char *relpath, struct inode **out);
    int     (*create)(struct vfs_mount *mnt, const char *relpath, uint32_t type,
                      uint32_t mode, struct inode **out);
    int     (*unlink)(struct vfs_mount *mnt, const char *relpath);
    /* A link made at RELPATH, naming TARGET; and what the link IN names, read
     * into BUF as far as BUFSZ holds it, and how many characters that is.
     * Without them a filesystem's link is not followed, and none is made. */
    int     (*symlink)(struct vfs_mount *mnt, const char *relpath, const char *target,
                       struct inode **out);
    ssize_t (*readlink)(struct vfs_mount *mnt, struct inode *in, char *buf, size_t bufsz);
    /* rename(2) inside one mount: OLDREL is let go and NEWREL names its
     * inode, in place of what NEWREL named.  Without it, or across two
     * mounts, a rename is not done. */
    int     (*rename)(struct vfs_mount *mnt, const char *oldrel, const char *newrel);
    /* A hard link: the file of this mount, whose kernel inode is SRC, is named
     * NEWREL from now on as well, one inode under two names.  The old name
     * was resolved before, gone through where it was a symlink when asked.
     * Without the operation no link is made, and -EPERM is the answer, as it
     * is in Linux for a filesystem that keeps none. */
    int     (*link)(struct vfs_mount *mnt, struct inode *src, const char *newrel);
    ssize_t (*read)(struct inode *in, uint32_t off, void *dst, size_t len);
    ssize_t (*write)(struct inode *in, uint32_t off, const void *src, size_t len);
    int     (*truncate)(struct inode *in, uint32_t size);
    int     (*readdir)(struct inode *dir, uint32_t index, struct malix_dirent *de);
    int     (*stat)(struct inode *in, struct malix_stat *st);
    /* Keep a file's permission bits, and its time of modification, where the
     * filesystem keeps such a thing; without them the kernel's inode is the
     * record, and the file has what it was given for as long as it is mounted */
    int     (*chmod)(struct inode *in, uint32_t mode);
    int     (*utime)(struct inode *in, uint64_t mtime_ns);
    int     (*chown)(struct inode *in, uint32_t uid, uint32_t gid); /* -1 of either keeps it */
    void    (*release)(struct inode *in); /* optional cleanup for transient/ephemeral inodes */
    /* What an inode let go of its name still holds goes now, though it is
     * held: for when the machine stops with a descriptor, a mapping or a
     * working directory still on a file deleted before. */
    void    (*discard)(struct inode *in);
    bool    readonly; /* mutating ops are NULL and fail with -EROFS (not -EPERM) */
};

/* What a file or a directory the kernel itself makes gets: a program's
 * open and mkdir give their own, less the umask */
#define MODE_FILE 0644
#define MODE_DIR  0755

/* The bits of a mode that are not of who may read, write and run: a file
 * run with its set-user-id bit makes the one who runs it the owner, for the
 * time of the run, and the same with its group; a directory with the sticky
 * bit keeps every name in it for its owner to take away, as /tmp does */
#define S_ISUID 04000U
#define S_ISGID 02000U
#define S_ISVTX 01000U

struct proc;

/* What a thread asks of a file: whether it may read it, write it or run it */
#define MAY_READ  1U
#define MAY_WRITE 2U
#define MAY_EXEC  4U

struct vfs_mount {
    char                  mountpoint[PATH_MAX]; /* e.g. "/proc", "/disk" */
    const struct vfs_ops *ops;
    void                 *fs_data;
    bool                  active;
};

struct inode {
    uint32_t          ino;
    uint32_t          type;       /* FT_NONE, FT_FILE, FT_DIR, FT_DEV, FT_LNK */
    uint32_t          size;
    uint32_t          refcnt;
    bool              unlinked;
    bool              ephemeral;
    uint32_t          nlink;       /* the names the file has, where its filesystem
                                    * tells of them; 0 where it does not */
    char              name[NAME_MAX];
    struct inode     *parent;
    struct inode     *first_child;
    struct inode     *next_sibling;
    struct vfs_mount *mount;      /* Non-NULL for mounted filesystem inodes */
    char             *relpath;    /* Relative path within mount */
    struct inode     *mnt_prev;   /* the mounted filesystems' inodes in one
                                   * list: a rename gives those under its old
                                   * name the new one */
    struct inode     *mnt_next;
    void             *fs_priv;    /* Filesystem-private state */
    struct vfs_dev   *dev;        /* Non-NULL for FT_DEV nodes */
    uint32_t          mode;       /* permission bits, 07777: who may read, write and run it */
    uint32_t          uid;        /* who owns it, and which group, as the files are made and
                                   * chowned; the tree in RAM keeps them here */
    uint32_t          gid;
    uint64_t          mtime_ns;   /* last modification, nanoseconds since the epoch */
    uint16_t          rdev_major; /* char devices: st_rdev */
    uint16_t          rdev_minor;
    struct inode     *retire_next; /* of the inodes whose last reference went
                                    * where the lock of the files could not be
                                    * taken, waiting for a call of a system */
};

struct pipe {
    bool     used;
    uint8_t *pages[PIPE_PAGES]; /* what it holds, a page at a time */
    uint32_t rpos;
    uint32_t wpos;
    uint32_t readers;
    uint32_t writers;
};

struct file {
    uint32_t       refcnt;
    uint32_t       type;       /* FT_* (see types.h) */
    uint32_t       flags;
    uint32_t       offset;
    struct inode  *inode;
    struct pipe   *pipe;
    bool           pipe_write;
    struct socket *sock;
    void          *epoll;      /* FT_EPOLL: kernel epoll interest list */
    struct tty    *tty;        /* FT_TTY: console or pty */
    bool           tty_master; /* FT_TTY: master (ptmx) side of the pair */
};

void          fs_init(const void *initrd_start, size_t initrd_size);
int           vfs_register_mount(const char *mountpoint, const struct vfs_ops *ops, void *fs_data);
int           vfs_register_dev(const char *name, dev_read_fn read_fn, dev_write_fn write_fn,
                               dev_ioctl_fn ioctl_fn, void *priv);
/* Attach a poll readiness callback to a registered /dev/<name> device */
void          vfs_dev_set_poll(const char *name, dev_poll_fn poll_fn);
/* Attach the read a /dev/<name> device gets on an O_NONBLOCK descriptor
 * (without it the device is read the blocking way regardless) */
void          vfs_dev_set_read_nb(const char *name, dev_read_fn read_fn);
/* Register a character device under dev/<path> (one level) with an st_rdev */
int           vfs_register_dev_rdev(const char *path, uint16_t major, uint16_t minor);

struct inode *fs_root(void);
struct inode *fs_inode_get(struct inode *in);
/* One more reference on an inode the caller has a reference of: with no
 * lock, for a copy made under a lock the lock of the files may not be taken
 * under. */
struct inode *fs_inode_hold(struct inode *in);
/* The inode itself is let go of under the lock of the files by the next call
 * of a system where that lock could not be taken at the last reference
 * (fs_release_retired), so a reference may be let go of anywhere. */
void          fs_inode_put(struct inode *in);
/* The inodes waiting so are let go of: with no spinlock held. */
void          fs_release_retired(void);
/* The inodes held of the file INO of MNT are let go of their name, as an
 * unlink lets a file go and a rename does of what was under the new name.
 * Each is marked, and release lets go of what it holds when the last of them
 * does.  How many are held.  fs_lock held. */
int           fs_mount_inodes_detached(struct vfs_mount *mnt, uint32_t ino);
/* What the files let go of their names still hold goes now: before the
 * machine stops, as no holder will let go of its inode. */
void          fs_let_go_of_detached(void);
struct inode *fs_resolve(struct inode *cwd, const char *path);
/* Like fs_resolve but the last name of the path is not followed through a
 * symlink: the FT_LNK inode itself is returned. */
struct inode *fs_resolve_nofollow(struct inode *cwd, const char *path);
/* May the thread that asks do MASK of the file IN: MAY_READ, MAY_WRITE,
 * MAY_EXEC.  Root, an effective user of 0, reads and writes anything and runs
 * what some bit lets run; another is answered by the bits of its class alone:
 * the owner's where its user is the owner, else the group's where its group
 * is the file's, else the others'.  0, or -EACCES.  fs_may_search is the same
 * question put to a directory a filesystem's own walk goes through, by its
 * bits and its owner; fs_caller_identity is the identity the thread that asks
 * has for files, root's where there is no thread. */
/* Why the last path P resolved came to nothing: -EACCES where a directory of
 * the way refused to let itself be searched, and 0 where that was not it.  The
 * resolvers say only whether a path came to an inode; this says the rest */
int           fs_resolve_err(struct proc *p);
int           fs_may_access(struct inode *in, uint32_t mask);
int           fs_may_search(uint32_t mode, uint32_t uid, uint32_t gid);
int           fs_may_access_bits(uint32_t mode, uint32_t uid, uint32_t gid, uint32_t mask,
                                uint32_t fsuid, uint32_t fsgid, bool root);
void          fs_caller_identity(uint32_t *fsuid, uint32_t *fsgid, bool *root);
ssize_t       fs_readlink(struct inode *in, char *buf, size_t bufsz);
struct vfs_mount *vfs_get_mount(const char *mountpoint);
int vfs_register_ram(const char *mountpoint);
int vfs_unregister_mount(const char *mountpoint);
bool fs_boot_root(void);
struct inode *fs_start_root(void);
int           fs_get_path(struct inode *dir, char *buf, size_t size);

/* MODE is what a new file gets, the permission bits: MODE_FILE or MODE_DIR
 * from the kernel itself, and from a syscall what the program asked for less
 * the umask */
struct file  *fs_open(struct inode *cwd, const char *path, uint32_t flags, uint32_t mode,
                      int *err_out);
struct file  *fs_open_console(uint32_t flags);
struct file  *fs_file_dup(struct file *f);
/* The same on a file whose reference is held by a table of descriptors whose
 * lock the caller holds: with no lock. */
struct file  *fs_file_hold(struct file *f);
void          fs_close(struct file *f);
ssize_t       fs_read(struct file *f, void *buf, size_t count);
ssize_t       fs_write(struct file *f, const void *buf, size_t count);
ssize_t       fs_recvfrom(struct file *f, void *buf, size_t count, uint32_t *ip, uint16_t *port);
ssize_t       fs_sendto(struct file *f, const void *buf, size_t count, uint32_t ip, uint16_t port);
int           fs_ioctl(struct file *f, uint32_t req, uint64_t arg);

int           fs_stat_path(struct inode *cwd, const char *path, struct malix_stat *st);
int           fs_stat_path_nofollow(struct inode *cwd, const char *path, struct malix_stat *st);
int           fs_readdir_idx(struct file *f, uint32_t index, struct malix_dirent *de);
int           fs_mkdir(struct inode *cwd, const char *path, uint32_t mode);
/* mknod(2): a file of the kind the mode says where the path says, a named
 * pipe or a plain file.  A device is the kernel's own to have: any other kind
 * is not made. */
int           fs_mknod(struct inode *cwd, const char *path, uint32_t mode, uint64_t dev);
int           fs_chmod(struct inode *cwd, const char *path, uint32_t mode);
int           fs_utime(struct inode *cwd, const char *path, uint64_t mtime_ns);
/* The same two through an open descriptor */
int           fs_fchmod(struct file *f, uint32_t mode);
int           fs_chown(struct inode *cwd, const char *path, uint32_t uid, uint32_t gid);
int           fs_lchown(struct inode *cwd, const char *path, uint32_t uid, uint32_t gid);   /* the last name not followed */
int           fs_fchown(struct file *f, uint32_t uid, uint32_t gid);
int           fs_futime(struct file *f, uint64_t mtime_ns);
int           fs_unlink(struct inode *cwd, const char *path);
/* rename(2): each name from its own directory.  Both in the kernel's tree
 * of files in RAM, or both in one mounted filesystem that renames; a name
 * in one and a name in the other is -EXDEV. */
int           fs_rename(struct inode *cwd_old, const char *oldpath, struct inode *cwd_new,
                        const char *newpath);
int           fs_symlink(struct inode *cwd, const char *target, const char *linkpath);
/* link(2): each name from its own directory, both in one mounted filesystem
 * that keeps hard links.  The last name of OLDPATH is not gone through where
 * it is a symlink, unless FOLLOW, as linkat(2) asks by its flag.  The tree in
 * RAM keeps none, and answers -EPERM; a name in each of two filesystems is
 * -EXDEV, as for a rename. */
int           fs_link(struct inode *cwd_old, const char *oldpath, struct inode *cwd_new,
                      const char *newpath, bool follow);
int           fs_truncate_inode(struct inode *in, uint32_t size);
uint64_t      inode_mtime_ns(struct inode *in);
int           fs_pipe_create(struct file **rf_out, struct file **wf_out);
struct file  *fs_file_from_socket(struct socket *sock);
/* FT_EPOLL file owning a kernel epoll interest-list object (freed at close) */
struct file  *fs_file_alloc_epoll(void *epoll_obj);
ssize_t       fs_read_inode(struct inode *in, uint32_t off, void *dst, size_t len);

#endif /* MALIX_FS_H */
