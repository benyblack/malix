/* File locks: the record locks of fcntl and the locks of flock.
 *
 * One list holds every lock, under filelock_lock, which is taken for the
 * walk of the list alone and is never held across a request to the disk: who
 * waits for a lock sleeps on one channel, as the readers of a pipe do, and
 * looks again when any lock is let go.  A file is its mount and its inode
 * number, not the kernel's inode: the kernel makes one of those anew at
 * every lookup of a disk, so two processes that opened one file have two
 * inodes and the one file.
 *
 * A record lock (fcntl: F_SETLK, F_SETLKW, F_GETLK) is a process's, the
 * leader of its threads standing for the process, on a range of bytes.  A
 * write lock refuses every lock of another process on the range and a read
 * lock refuses a write one.  The locks of a process never refuse it, and a
 * lock it sets takes the place of what it had there.  As POSIX has them,
 * they all go when the process closes any descriptor of the file, and at its
 * death; a child of fork has none of its parent's.
 *
 * A flock lock is the open file description's, the struct file, which the
 * descriptors dup'd of the first and a child of fork share: on the whole
 * file, shared or exclusive, let go by LOCK_UN or when the description is.
 * The two kinds never refuse each other, as in Linux.
 *
 * Nothing finds a deadlock: two processes each waiting for what the other
 * holds wait for ever, where Linux would say EDEADLK.
 */
#include "filelock.h"
#include "fs.h"
#include "kmalloc.h"
#include "proc.h"
#include "spinlock.h"

/* flock's operations, as Linux numbers them */
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

/* a lock [start, LOCK_TO_END) is to the end of the file */
#define LOCK_TO_END 0xffffffffffffffffULL

enum { FLK_POSIX = 0, FLK_FLOCK = 1 };

struct file_lock {
    struct file_lock *next;
    struct vfs_mount *mnt;    /* the file: its mount, NULL for the tree in RAM, */
    uint32_t          ino;    /* and its inode number there */
    struct proc      *owner;  /* FLK_POSIX: the leader of the process */
    struct file      *ofile;  /* FLK_FLOCK: the open file description */
    uint64_t          start;  /* the bytes [start, end) */
    uint64_t          end;
    uint8_t           kind;
    uint8_t           write;  /* a write or an exclusive lock; a read or a shared one otherwise */
};

static struct spinlock filelock_lock = SPINLOCK_INIT;
static struct file_lock *filelocks;
static uint8_t filelock_chan;

/* The file behind a descriptor, as the locks know it; false where there is
 * none, as for a pipe or a socket */
static bool lock_key(struct file *f, struct vfs_mount **mnt, uint32_t *ino) {
    if (!f->inode) {
        return false;
    }
    *mnt = f->inode->mount;
    *ino = f->inode->ino;
    return true;
}

/* Whether L is a lock of KIND on the file, held by OWNER (a record lock) or
 * by OFILE (a flock lock) */
static bool held_by(struct file_lock *l, uint8_t kind, struct vfs_mount *mnt, uint32_t ino,
                    struct proc *owner, struct file *ofile) {
    if (l->kind != kind || l->mnt != mnt || l->ino != ino) {
        return false;
    }
    return kind == FLK_POSIX ? l->owner == owner : l->ofile == ofile;
}

/* The lock of another holder that would refuse, on [start, end), a lock of
 * KIND that writes or reads: the first there is, or NULL */
static struct file_lock *refuses_locked(uint8_t kind, struct vfs_mount *mnt, uint32_t ino,
                                        struct proc *owner, struct file *ofile, bool write,
                                        uint64_t start, uint64_t end) {
    for (struct file_lock *l = filelocks; l; l = l->next) {
        if (l->kind != kind || l->mnt != mnt || l->ino != ino) {
            continue;
        }
        if (l->start >= end || start >= l->end) {
            continue; /* nothing in common */
        }
        if (kind == FLK_POSIX ? l->owner == owner : l->ofile == ofile) {
            continue; /* the holder's own */
        }
        if (!write && !l->write) {
            continue; /* two read locks agree */
        }
        return l;
    }
    return NULL;
}

/* Takes the holder's locks out of [start, end): one inside the range goes,
 * one beyond an end of it is cut back to it, and one beyond both ends is
 * split.  SPARE makes the right piece of a split and is used up when it
 * does.  What went whole is put on *FREED, for the caller to give back
 * outside the lock.  Whether SPARE was used. */
static bool cut_locked(uint8_t kind, struct vfs_mount *mnt, uint32_t ino,
                       struct proc *owner, struct file *ofile,
                       uint64_t start, uint64_t end, struct file_lock *spare,
                       struct file_lock **freed) {
    struct file_lock **pp = &filelocks;
    while (*pp) {
        struct file_lock *l = *pp;
        if (!held_by(l, kind, mnt, ino, owner, ofile) || l->start >= end || start >= l->end) {
            pp = &l->next;
            continue;
        }
        if (l->start < start && l->end > end) {
            *spare = *l;
            spare->start = end;
            spare->next = l->next;
            l->end = start;
            l->next = spare;
            return true;
        }
        if (l->start < start) {
            l->end = start;
            pp = &l->next;
        } else if (l->end > end) {
            l->start = end;
            pp = &l->next;
        } else {
            *pp = l->next;
            l->next = *freed;
            *freed = l;
        }
    }
    return false;
}

static void give_back(struct file_lock *l) {
    while (l) {
        struct file_lock *n = l->next;
        kfree(l);
        l = n;
    }
}

static void discard(struct file_lock *l) {
    if (l) {
        kfree(l);
    }
}

/* The record locks LEADER holds, on the file or on every file where ANY_FILE
 * is set, off the list and onto *FREED; whether any went.  A file of the
 * tree in RAM has no mount, so NULL there is a file, not every one. */
static bool take_record_locks_locked(struct proc *leader, struct vfs_mount *mnt, uint32_t ino,
                                     bool any_file, struct file_lock **freed) {
    bool gone = false;
    struct file_lock **pp = &filelocks;
    while (*pp) {
        struct file_lock *l = *pp;
        if (l->kind == FLK_POSIX && l->owner == leader &&
            (any_file || (l->mnt == mnt && l->ino == ino))) {
            *pp = l->next;
            l->next = *freed;
            *freed = l;
            gone = true;
        } else {
            pp = &l->next;
        }
    }
    return gone;
}

/* The flock lock of the open file description F, off the list and onto
 * *FREED; whether it went */
static bool take_flock_locked(struct file *f, struct file_lock **freed) {
    bool gone = false;
    struct file_lock **pp = &filelocks;
    while (*pp) {
        struct file_lock *l = *pp;
        if (l->kind == FLK_FLOCK && l->ofile == f) {
            *pp = l->next;
            l->next = *freed;
            *freed = l;
            gone = true;
        } else {
            pp = &l->next;
        }
    }
    return gone;
}

int fs_fcntl_lock(struct proc *p, struct file *f, int cmd, int type, int whence,
                  int64_t start, int64_t len, struct filelock_found *found) {
    struct vfs_mount *mnt;
    uint32_t ino;
    if (!lock_key(f, &mnt, &ino)) {
        return -EBADF;
    }
    if ((cmd != FILELOCK_GETLK && cmd != FILELOCK_SETLK && cmd != FILELOCK_SETLKW) ||
        (type != FILELOCK_RDLCK && type != FILELOCK_WRLCK && type != FILELOCK_UNLCK) ||
        (cmd == FILELOCK_GETLK && type == FILELOCK_UNLCK)) {
        return -EINVAL;
    }
    int64_t base;
    switch (whence) {
    case 0:
        base = 0;
        break;
    case 1:
        base = (int64_t)f->offset;
        break;
    case 2:
        base = (int64_t)f->inode->size;
        break;
    default:
        return -EINVAL;
    }
    int64_t at = base + start;
    if (at < 0) {
        return -EINVAL;
    }
    uint64_t first = (uint64_t)at;
    uint64_t last;
    if (len == 0) {
        last = LOCK_TO_END;
    } else if (len > 0) {
        if ((uint64_t)len > LOCK_TO_END - first) {
            return -EINVAL;
        }
        last = first + (uint64_t)len;
    } else {
        at += len;
        if (at < 0) {
            return -EINVAL;
        }
        last = first;
        first = (uint64_t)at;
    }
    uint32_t acc = f->flags & O_ACCMODE;
    if (cmd != FILELOCK_GETLK) {
        if (type == FILELOCK_WRLCK && acc == O_RDONLY) {
            return -EBADF;
        }
        if (type == FILELOCK_RDLCK && acc == O_WRONLY) {
            return -EBADF;
        }
    }

    struct proc *me = p->leader;
    if (cmd == FILELOCK_GETLK) {
        uint64_t daif = spin_lock_irqsave(&filelock_lock);
        struct file_lock *l = refuses_locked(FLK_POSIX, mnt, ino, me, NULL,
                                             type == FILELOCK_WRLCK, first, last);
        found->type = FILELOCK_UNLCK;
        if (l) {
            found->type = l->write ? FILELOCK_WRLCK : FILELOCK_RDLCK;
            found->pid = l->owner->pid;
            found->start = (int64_t)l->start;
            found->len = (l->end == LOCK_TO_END) ? 0 : (int64_t)(l->end - l->start);
        }
        spin_unlock_irqrestore(&filelock_lock, daif);
        return 0;
    }

    /* a lock to set, and a piece for a lock that is split: both had before
     * the lock of the list is taken, and given back if unused */
    struct file_lock *fresh = kmalloc(sizeof(struct file_lock));
    struct file_lock *spare = kmalloc(sizeof(struct file_lock));
    if (!fresh || !spare) {
        discard(fresh);
        discard(spare);
        return -ENOMEM;
    }
    struct file_lock *freed = NULL;
    int rc = 0;
    bool changed = false;
    uint64_t daif = spin_lock_irqsave(&filelock_lock);
    for (;;) {
        struct file_lock *c = (type == FILELOCK_UNLCK) ? NULL :
            refuses_locked(FLK_POSIX, mnt, ino, me, NULL, type == FILELOCK_WRLCK, first, last);
        if (!c) {
            break;
        }
        if (cmd == FILELOCK_SETLK) {
            rc = -EAGAIN;
            break;
        }
        if (sig_actionable_mask(p) != 0) {
            rc = -EINTR;
            break;
        }
        proc_sleep_unlock(&filelock_chan, &filelock_lock);
    }
    if (rc == 0) {
        if (cut_locked(FLK_POSIX, mnt, ino, me, NULL, first, last, spare, &freed)) {
            spare = NULL;
            changed = true;
        }
        changed = changed || freed != NULL;
        if (type != FILELOCK_UNLCK) {
            fresh->next = filelocks;
            fresh->mnt = mnt;
            fresh->ino = ino;
            fresh->owner = me;
            fresh->ofile = NULL;
            fresh->start = first;
            fresh->end = last;
            fresh->kind = FLK_POSIX;
            fresh->write = (type == FILELOCK_WRLCK);
            filelocks = fresh;
            fresh = NULL;
        }
    }
    spin_unlock_irqrestore(&filelock_lock, daif);
    if (changed) {
        filelock_wake();
    }
    discard(fresh);
    discard(spare);
    give_back(freed);
    return rc;
}

int fs_flock(struct proc *p, struct file *f, int operation) {
    struct vfs_mount *mnt;
    uint32_t ino;
    if (!lock_key(f, &mnt, &ino)) {
        return -EBADF;
    }
    if ((operation & ~(LOCK_SH | LOCK_EX | LOCK_NB | LOCK_UN)) != 0) {
        return -EINVAL; /* LOCK_MAND and whatever else: not here */
    }
    int op = operation & ~LOCK_NB;
    if (op != LOCK_SH && op != LOCK_EX && op != LOCK_UN) {
        return -EINVAL;
    }
    struct file_lock *freed = NULL;
    struct file_lock *fresh = NULL;
    int rc = 0;
    bool changed = false;
    if (op == LOCK_UN) {
        uint64_t daif = spin_lock_irqsave(&filelock_lock);
        changed = take_flock_locked(f, &freed);
        spin_unlock_irqrestore(&filelock_lock, daif);
    } else {
        fresh = kmalloc(sizeof(struct file_lock));
        if (!fresh) {
            return -ENOMEM;
        }
        bool write = (op == LOCK_EX);
        uint64_t daif = spin_lock_irqsave(&filelock_lock);
        for (;;) {
            struct file_lock *c = refuses_locked(FLK_FLOCK, mnt, ino, NULL, f, write, 0, LOCK_TO_END);
            if (!c) {
                break;
            }
            if (operation & LOCK_NB) {
                rc = -EAGAIN;
                break;
            }
            if (sig_actionable_mask(p) != 0) {
                rc = -EINTR;
                break;
            }
            proc_sleep_unlock(&filelock_chan, &filelock_lock);
        }
        if (rc == 0) {
            struct file_lock *mine = NULL;
            for (struct file_lock *l = filelocks; l; l = l->next) {
                if (held_by(l, FLK_FLOCK, mnt, ino, NULL, f)) {
                    mine = l;
                    break;
                }
            }
            if (mine) {
                /* the description held the other kind: who waited on the
                 * kind it had is let in, or kept out longer */
                changed = (mine->write != write);
                mine->write = write;
            } else {
                fresh->next = filelocks;
                fresh->mnt = mnt;
                fresh->ino = ino;
                fresh->owner = NULL;
                fresh->ofile = f;
                fresh->start = 0;
                fresh->end = LOCK_TO_END;
                fresh->kind = FLK_FLOCK;
                fresh->write = write;
                filelocks = fresh;
                fresh = NULL;
            }
        }
        spin_unlock_irqrestore(&filelock_lock, daif);
    }
    if (changed) {
        filelock_wake();
    }
    discard(fresh);
    give_back(freed);
    return rc;
}

/* The record locks of the process P on the file of its descriptor F go, as
 * POSIX has them, when any descriptor of it closes; who waits for a lock is
 * woken, for another may be had now */
void filelock_file_closed(struct proc *p, struct file *f) {
    if (!p || !f || !f->inode) {
        return;
    }
    struct file_lock *freed = NULL;
    uint64_t daif = spin_lock_irqsave(&filelock_lock);
    bool gone = take_record_locks_locked(p->leader, f->inode->mount, f->inode->ino, false, &freed);
    spin_unlock_irqrestore(&filelock_lock, daif);
    give_back(freed);
    if (gone) {
        filelock_wake();
    }
}

/* Every record lock of the process is gone with it: the last of its threads
 * lets them go, and wakes who waited */
void filelock_owner_gone(struct proc *leader) {
    struct file_lock *freed = NULL;
    uint64_t daif = spin_lock_irqsave(&filelock_lock);
    bool gone = take_record_locks_locked(leader, NULL, 0, true, &freed);
    spin_unlock_irqrestore(&filelock_lock, daif);
    give_back(freed);
    if (gone) {
        filelock_wake();
    }
}

/* The open file description is going, and its flock lock with it.  The
 * caller holds the lock of the files here and wakes the waiters itself once
 * that is let go of: this says whether any lock went */
bool filelock_file_gone(struct file *f) {
    struct file_lock *freed = NULL;
    uint64_t daif = spin_lock_irqsave(&filelock_lock);
    bool gone = take_flock_locked(f, &freed);
    spin_unlock_irqrestore(&filelock_lock, daif);
    give_back(freed);
    return gone;
}

void filelock_wake(void) {
    proc_wakeup(&filelock_chan);
}

void filelock_owner_moved(struct proc *from, struct proc *to) {
    uint64_t daif = spin_lock_irqsave(&filelock_lock);
    for (struct file_lock *l = filelocks; l; l = l->next) {
        if (l->kind == FLK_POSIX && l->owner == from) {
            l->owner = to;
        }
    }
    spin_unlock_irqrestore(&filelock_lock, daif);
}
