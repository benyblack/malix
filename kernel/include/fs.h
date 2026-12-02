#ifndef MALIX_FS_H
#define MALIX_FS_H

#include <malix/syscall.h>
#include <malix/types.h>

#define MAX_INODES       128
#define MAX_FILES        128
#define MAX_PIPES        16
#define MAX_FILE_PAGES   32   /* Up to 128 KiB per regular file */
#define PIPE_BUF_SIZE    1024

struct inode {
    uint32_t      ino;
    uint32_t      type;       /* FT_NONE, FT_FILE, FT_DIR, FT_DEV */
    uint32_t      size;
    char          name[NAME_MAX];
    struct inode *parent;
    struct inode *first_child;
    struct inode *next_sibling;
    void         *pages[MAX_FILE_PAGES];
    uint32_t      num_pages;
};

struct pipe {
    bool     used;
    uint8_t  buf[PIPE_BUF_SIZE];
    uint32_t rpos;
    uint32_t wpos;
    uint32_t readers;
    uint32_t writers;
};

struct file {
    uint32_t      refcnt;
    uint32_t      type;       /* FT_NONE, FT_FILE, FT_DIR, FT_DEV, FT_PIPE */
    uint32_t      flags;
    uint32_t      offset;
    struct inode *inode;
    struct pipe  *pipe;
    bool          pipe_write;
};

void          fs_init(const void *initrd_start, size_t initrd_size);
struct inode *fs_root(void);
struct inode *fs_resolve(struct inode *cwd, const char *path);
int           fs_get_path(struct inode *dir, char *buf, size_t size);

struct file  *fs_open(struct inode *cwd, const char *path, uint32_t flags, int *err_out);
struct file  *fs_open_console(uint32_t flags);
struct file  *fs_file_dup(struct file *f);
void          fs_close(struct file *f);
ssize_t       fs_read(struct file *f, void *buf, size_t count);
ssize_t       fs_write(struct file *f, const void *buf, size_t count);

int           fs_stat_path(struct inode *cwd, const char *path, struct malix_stat *st);
int           fs_readdir_idx(struct file *f, uint32_t index, struct malix_dirent *de);
int           fs_mkdir(struct inode *cwd, const char *path);
int           fs_unlink(struct inode *cwd, const char *path);
int           fs_pipe_create(struct file **rf_out, struct file **wf_out);
ssize_t       fs_read_inode(struct inode *in, uint32_t off, void *dst, size_t len);

#endif /* MALIX_FS_H */
