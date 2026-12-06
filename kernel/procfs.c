#include "procfs.h"
#include "arch.h"
#include "board.h"
#include "kmalloc.h"
#include "kprintf.h"
#include "kstring.h"
#include "mm.h"
#include "pagecache.h"
#include "proc.h"
#include "smp.h"
#include "timer.h"

enum procfs_kind {
    PROC_ROOT = 0,
    PROC_VERSION,
    PROC_UPTIME,
    PROC_MEMINFO,
    PROC_CPUINFO,
    PROC_CMDLINE,
    PROC_PID_DIR,
    PROC_PID_STATUS,
    PROC_PID_CMDLINE,
};

struct procfs_node {
    enum procfs_kind kind;
    pid_t            pid;
};

struct sbuf {
    char  *buf;
    size_t len;
    size_t cap;
};

static void sb_init(struct sbuf *sb, char *buf, size_t cap) {
    sb->buf = buf;
    sb->len = 0;
    sb->cap = cap;
    if (cap > 0) {
        buf[0] = '\0';
    }
}

static void sb_putc(struct sbuf *sb, char c) {
    if (sb->len + 1 < sb->cap) {
        sb->buf[sb->len++] = c;
        sb->buf[sb->len] = '\0';
    }
}

static void sb_puts(struct sbuf *sb, const char *s) {
    while (*s) {
        sb_putc(sb, *s++);
    }
}

static void sb_uint(struct sbuf *sb, uint64_t val, int min_width, char pad) {
    char tmp[32];
    int n = 0;
    if (val == 0) {
        tmp[n++] = '0';
    } else {
        while (val > 0) {
            tmp[n++] = (char)('0' + (val % 10UL));
            val /= 10UL;
        }
    }
    while (n < min_width) {
        sb_putc(sb, pad);
        min_width--;
    }
    while (n > 0) {
        sb_putc(sb, tmp[--n]);
    }
}

static void sb_int(struct sbuf *sb, int64_t val) {
    if (val < 0) {
        sb_putc(sb, '-');
        sb_uint(sb, (uint64_t)(-(val + 1)) + 1UL, 0, ' ');
    } else {
        sb_uint(sb, (uint64_t)val, 0, ' ');
    }
}

static const char *proc_state_name(uint32_t state) {
    switch (state) {
    case PSTATE_RUNNABLE: return "RUNNABLE";
    case PSTATE_RUNNING:  return "RUNNING";
    case PSTATE_SLEEPING: return "SLEEPING";
    case PSTATE_STOPPED:  return "STOPPED";
    case PSTATE_ZOMBIE:   return "ZOMBIE";
    default:              return "UNKNOWN";
    }
}

static bool parse_pid_str(const char *s, size_t len, pid_t *out) {
    if (len == 0) {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = v * 10UL + (uint64_t)(s[i] - '0');
        if (v > 0x7FFFFFFFUL) {
            return false;
        }
    }
    if (v == 0) {
        return false;
    }
    *out = (pid_t)v;
    return true;
}

static bool find_proc_info(pid_t pid, struct malix_procinfo *out) {
    return proc_get_info(pid, out) == 0;
}

static size_t procfs_generate(const struct procfs_node *pn, char *buf, size_t cap) {
    struct sbuf sb;
    sb_init(&sb, buf, cap);

    switch (pn->kind) {
    case PROC_VERSION:
        sb_puts(&sb, "Malix version 0.1.0 (aarch64)\n");
        break;

    case PROC_UPTIME: {
        uint64_t ms = timer_uptime_ms();
        uint64_t ticks = timer_ticks();
        sb_uint(&sb, ms / 1000UL, 0, ' ');
        sb_putc(&sb, '.');
        sb_uint(&sb, ms % 1000UL, 3, '0');
        sb_putc(&sb, ' ');
        sb_uint(&sb, ticks, 0, ' ');
        sb_putc(&sb, '\n');
        break;
    }

    case PROC_MEMINFO: {
        uint64_t total_kb = (mm_total_pages() * PAGE_SIZE) / 1024UL;
        uint64_t free_kb  = (mm_free_pages() * PAGE_SIZE) / 1024UL;
        uint64_t cached_kb = (pagecache_page_count() * PAGE_SIZE) / 1024UL;
        sb_puts(&sb, "MemTotal: ");
        sb_uint(&sb, total_kb, 0, ' ');
        sb_puts(&sb, " kB\nMemFree: ");
        sb_uint(&sb, free_kb, 0, ' ');
        sb_puts(&sb, " kB\nCached: ");
        sb_uint(&sb, cached_kb, 0, ' ');
        sb_puts(&sb, " kB\nPageSize: ");
        sb_uint(&sb, PAGE_SIZE, 0, ' ');
        sb_puts(&sb, " B\n");
        break;
    }

    case PROC_CPUINFO: {
        uint32_t online = smp_online_cpus();
        for (uint32_t i = 0; i < MAX_CPUS; i++) {
            struct cpu *c = smp_cpu_by_id(i);
            if (!c || !c->online) {
                continue;
            }
            sb_puts(&sb, "processor\t: ");
            sb_uint(&sb, c->id, 0, ' ');
            sb_puts(&sb, "\narch\t\t: AArch64\nticks\t\t: ");
            sb_uint(&sb, c->ticks, 0, ' ');
            sb_puts(&sb, "\n\n");
        }
        sb_puts(&sb, "online_cpus\t: ");
        sb_uint(&sb, online, 0, ' ');
        sb_putc(&sb, '\n');
        break;
    }

    case PROC_CMDLINE:
        /* The kernel command line, exactly as the firmware gave it (Linux
         * does not append a newline either) */
        sb_puts(&sb, g_board.cmdline);
        break;

    case PROC_PID_STATUS: {
        struct malix_procinfo info;
        if (!find_proc_info(pn->pid, &info)) {
            return 0;
        }
        sb_puts(&sb, "Name:\t");
        sb_puts(&sb, info.name);
        sb_puts(&sb, "\nPid:\t");
        sb_int(&sb, info.pid);
        sb_puts(&sb, "\nPPid:\t");
        sb_int(&sb, info.ppid);
        sb_puts(&sb, "\nPGid:\t");
        sb_int(&sb, info.pgrp);
        sb_puts(&sb, "\nSid:\t");
        sb_int(&sb, info.sid);
        sb_puts(&sb, "\nState:\t");
        sb_puts(&sb, proc_state_name(info.state));
        sb_puts(&sb, "\nCpu:\t");
        sb_uint(&sb, info.cpu_id, 0, ' ');
        sb_puts(&sb, "\nTicks:\t");
        sb_uint(&sb, info.ticks, 0, ' ');
        sb_putc(&sb, '\n');
        break;
    }

    case PROC_PID_CMDLINE: {
        struct malix_procinfo info;
        if (!find_proc_info(pn->pid, &info)) {
            return 0;
        }
        sb_puts(&sb, info.name);
        sb_putc(&sb, '\n');
        break;
    }

    default:
        break;
    }

    return sb.len;
}

static struct inode *procfs_alloc_inode(struct vfs_mount *mnt, enum procfs_kind kind,
                                        pid_t pid, uint32_t type, uint32_t ino,
                                        const char *name) {
    struct inode *in = (struct inode *)kzalloc(sizeof(*in));
    if (!in) {
        return NULL;
    }
    struct procfs_node *pn = (struct procfs_node *)kzalloc(sizeof(*pn));
    if (!pn) {
        kfree(in);
        return NULL;
    }
    pn->kind = kind;
    pn->pid  = pid;

    in->ino       = ino;
    in->type      = type;
    in->refcnt    = 1;
    in->ephemeral = true;
    in->mount     = mnt;
    in->fs_priv   = pn;
    /* /proc is read-only, and its files are made as they are looked up: so
     * they are 0444 and its directories 0555, and their time is now */
    in->mode      = (type == FT_DIR) ? 0555 : 0444;
    in->mtime_ns  = timer_walltime_ns();
    strncpy(in->name, name, NAME_MAX - 1);
    in->name[NAME_MAX - 1] = '\0';
    return in;
}

static int procfs_lookup(struct vfs_mount *mnt, const char *relpath, struct inode **out) {
    if (!relpath || relpath[0] == '\0') {
        struct inode *in = procfs_alloc_inode(mnt, PROC_ROOT, 0, FT_DIR, 1U, "proc");
        if (!in) return -ENOMEM;
        *out = in;
        return 0;
    }

    if (strcmp(relpath, "version") == 0) {
        struct inode *in = procfs_alloc_inode(mnt, PROC_VERSION, 0, FT_FILE, 2U, "version");
        if (!in) return -ENOMEM;
        *out = in;
        return 0;
    }
    if (strcmp(relpath, "uptime") == 0) {
        struct inode *in = procfs_alloc_inode(mnt, PROC_UPTIME, 0, FT_FILE, 3U, "uptime");
        if (!in) return -ENOMEM;
        *out = in;
        return 0;
    }
    if (strcmp(relpath, "meminfo") == 0) {
        struct inode *in = procfs_alloc_inode(mnt, PROC_MEMINFO, 0, FT_FILE, 4U, "meminfo");
        if (!in) return -ENOMEM;
        *out = in;
        return 0;
    }
    if (strcmp(relpath, "cpuinfo") == 0) {
        struct inode *in = procfs_alloc_inode(mnt, PROC_CPUINFO, 0, FT_FILE, 5U, "cpuinfo");
        if (!in) return -ENOMEM;
        *out = in;
        return 0;
    }
    if (strcmp(relpath, "cmdline") == 0) {
        struct inode *in = procfs_alloc_inode(mnt, PROC_CMDLINE, 0, FT_FILE, 6U, "cmdline");
        if (!in) return -ENOMEM;
        *out = in;
        return 0;
    }

    /* Check <pid> or <pid>/<file> */
    const char *slash = strchr(relpath, '/');
    size_t pid_len = slash ? (size_t)(slash - relpath) : strlen(relpath);
    pid_t pid = 0;
    if (!parse_pid_str(relpath, pid_len, &pid)) {
        return -ENOENT;
    }
    if (!find_proc_info(pid, NULL)) {
        return -ENOENT;
    }

    uint32_t base_ino = 100U + (uint32_t)pid * 4U;
    if (!slash) {
        struct inode *in = procfs_alloc_inode(mnt, PROC_PID_DIR, pid, FT_DIR, base_ino, relpath);
        if (!in) return -ENOMEM;
        *out = in;
        return 0;
    }

    const char *sub = slash + 1;
    if (strcmp(sub, "status") == 0) {
        struct inode *in = procfs_alloc_inode(mnt, PROC_PID_STATUS, pid, FT_FILE,
                                              base_ino + 1U, "status");
        if (!in) return -ENOMEM;
        *out = in;
        return 0;
    }
    if (strcmp(sub, "cmdline") == 0) {
        struct inode *in = procfs_alloc_inode(mnt, PROC_PID_CMDLINE, pid, FT_FILE,
                                              base_ino + 2U, "cmdline");
        if (!in) return -ENOMEM;
        *out = in;
        return 0;
    }

    return -ENOENT;
}

static ssize_t procfs_read(struct inode *in, uint32_t off, void *dst, size_t len) {
    if (!in || !in->fs_priv || in->type != FT_FILE) {
        return -EINVAL;
    }
    const struct procfs_node *pn = (const struct procfs_node *)in->fs_priv;
    char buf[512];
    size_t total = procfs_generate(pn, buf, sizeof(buf));
    if (off >= total) {
        return 0;
    }
    size_t avail = total - off;
    if (len > avail) {
        len = avail;
    }
    memcpy(dst, buf + off, len);
    return (ssize_t)len;
}

static int procfs_readdir(struct inode *dir, uint32_t index, struct malix_dirent *de) {
    if (!dir || !dir->fs_priv || dir->type != FT_DIR) {
        return -ENOTDIR;
    }
    const struct procfs_node *pn = (const struct procfs_node *)dir->fs_priv;

    if (pn->kind == PROC_ROOT) {
        if (index == 0) {
            de->ino = 3U;
            de->type = FT_FILE;
            de->size = 0;
            strcpy(de->name, "uptime");
            return 1;
        }
        if (index == 1) {
            de->ino = 4U;
            de->type = FT_FILE;
            de->size = 0;
            strcpy(de->name, "meminfo");
            return 1;
        }
        if (index == 2) {
            de->ino = 2U;
            de->type = FT_FILE;
            de->size = 0;
            strcpy(de->name, "version");
            return 1;
        }
        if (index == 3) {
            de->ino = 5U;
            de->type = FT_FILE;
            de->size = 0;
            strcpy(de->name, "cpuinfo");
            return 1;
        }
        if (index == 4) {
            de->ino = 6U;
            de->type = FT_FILE;
            de->size = 0;
            strcpy(de->name, "cmdline");
            return 1;
        }
        uint32_t pidx = index - 5U;
        pid_t pid = proc_listed_pid((int)pidx);
        if (pid > 0) {
            struct sbuf sb;
            sb_init(&sb, de->name, NAME_MAX);
            sb_int(&sb, pid);
            de->ino = 100U + (uint32_t)pid * 4U;
            de->type = FT_DIR;
            de->size = 0;
            return 1;
        }
        return 0;
    }

    if (pn->kind == PROC_PID_DIR) {
        uint32_t base_ino = 100U + (uint32_t)pn->pid * 4U;
        if (index == 0) {
            de->ino = base_ino + 1U;
            de->type = FT_FILE;
            de->size = 0;
            strcpy(de->name, "status");
            return 1;
        }
        if (index == 1) {
            de->ino = base_ino + 2U;
            de->type = FT_FILE;
            de->size = 0;
            strcpy(de->name, "cmdline");
            return 1;
        }
        return 0;
    }

    return 0;
}

static int procfs_stat(struct inode *in, struct malix_stat *st) {
    if (!in || !in->fs_priv || !st) {
        return -EINVAL;
    }
    const struct procfs_node *pn = (const struct procfs_node *)in->fs_priv;
    st->ino  = in->ino;
    st->type = in->type;
    if (in->type == FT_FILE) {
        char buf[512];
        st->size = (uint32_t)procfs_generate(pn, buf, sizeof(buf));
    } else {
        st->size = 0;
    }
    return 0;
}

static void procfs_release(struct inode *in) {
    if (!in) {
        return;
    }
    if (in->fs_priv) {
        kfree(in->fs_priv);
        in->fs_priv = NULL;
    }
    kfree(in);
}

const struct vfs_ops procfs_ops = {
    .name     = "procfs",
    .lookup   = procfs_lookup,
    .create   = NULL,
    .unlink   = NULL,
    .read     = procfs_read,
    .write    = NULL,
    .truncate = NULL,
    .readdir  = procfs_readdir,
    .stat     = procfs_stat,
    .release  = procfs_release,
};

void procfs_init(void) {
    if (vfs_register_mount("/proc", &procfs_ops, NULL) < 0) {
        kpanic("procfs: failed to mount /proc");
    }
}
