#ifndef MALIX_FILELOCK_H
#define MALIX_FILELOCK_H
#include <malix/types.h>

struct file;
struct proc;

/* The kinds of lock and the commands of fcntl, with the numbers Linux gives
 * them */
enum {
    FILELOCK_RDLCK  = 0,
    FILELOCK_WRLCK  = 1,
    FILELOCK_UNLCK  = 2,
    FILELOCK_GETLK  = 5,
    FILELOCK_SETLK  = 6,
    FILELOCK_SETLKW = 7,
};

/* What F_GETLK tells: the lock of another process that would refuse the one
 * asked for, or that nothing would */
struct filelock_found {
    int      type;   /* FILELOCK_RDLCK or FILELOCK_WRLCK; FILELOCK_UNLCK: nothing */
    int      pid;    /* the process that holds it */
    int64_t  start;  /* its first byte, from the start of the file */
    int64_t  len;    /* and how many bytes: 0 for a lock to the end of the file */
};

/* The record locks of fcntl on the file of the descriptor F: from START, as
 * WHENCE sees it (0, 1 and 2: the start of the file, the place of the next
 * read or write, and its end), LEN bytes, 0 for to the end of the file; a
 * negative LEN counts back from START.  A lock is the process's, and the
 * process's own never refuse it.  0, or -EAGAIN when SETLK finds the range
 * held by another process, -EINTR when SETLKW's wait is cut short by a
 * signal, -EINVAL for a command, a kind of lock or a place that is none,
 * -EBADF for a descriptor that is not open for writing when a write lock is
 * asked for, nor for reading when a read lock is, and for one with no file
 * behind it.  F_GETLK tells in *FOUND. */
int  fs_fcntl_lock(struct proc *p, struct file *f, int cmd, int type, int whence,
                   int64_t start, int64_t len, struct filelock_found *found);

/* flock: a lock on the whole file held by the open file description, which
 * the descriptors dup'd of the first and a child of fork share.  OPERATION
 * is LOCK_SH (1), LOCK_EX (2) or LOCK_UN (8), with LOCK_NB (4) beside the
 * first two.  0, -EAGAIN with LOCK_NB when another description holds what
 * refuses it, -EINTR when the wait is cut short, -EINVAL for another
 * operation, -EBADF for a descriptor with no file behind it. */
int  fs_flock(struct proc *p, struct file *f, int operation);

/* The record locks of a process on a file go when it closes any descriptor
 * of the file, and all of its record locks when it dies; a flock lock goes
 * when its description does.  Who waits for a lock is woken by the first
 * two; the third is called with the lock of the files held, says whether a
 * lock went, and leaves the waking to the caller: filelock_wake, once that
 * lock is let go of. */
void filelock_file_closed(struct proc *p, struct file *f);
void filelock_owner_gone(struct proc *leader);
bool filelock_file_gone(struct file *f);
void filelock_wake(void);

/* exec from a thread that is not the leader: that thread becomes the leader,
 * and the record locks are its process's still */
void filelock_owner_moved(struct proc *from, struct proc *to);

#endif /* MALIX_FILELOCK_H */
