#!/usr/bin/env python3
"""File locks: the record locks of fcntl and the locks of flock.

Both were answered with a yes and kept nothing: F_GETLK said every range
unlocked, F_SETLK never refused, and flock was 0.  sqlite takes a record lock
at the gigabyte of its file before every transaction it writes, and with the
locks kept nowhere two of its processes wrote one database at once, each told
"committed", and the database was left corrupt, its index missing rows.

kernel/filelock.c keeps them now: a record lock is a process's, on a range of
a file, and goes when the process closes any descriptor of the file or dies; a
flock lock is the open file description's.  A program of the build container's
gcc, linked statically, goes on a small disk and runs on Malix, asking for what
POSIX and Linux promise:

  1.  In one process: nothing refuses a lock of the process's own, a lock
      set over another takes its place, an unlocked range inside a lock
      splits it, and a length of zero locks to the end of the file.  A child
      finds the shape of it, range by range.
  2.  Between processes: F_GETLK tells the other's lock, its kind, its
      owner and its range; a write lock inside it is EAGAIN and a read lock
      too; a read lock beside a read lock is had, and a write one over the
      other's read lock is not; the holder's death lets it go; closing a dup
      of the descriptor lets it go, as POSIX has it; a child of fork has none
      of its parent's; and the threads of a process share them.
  3.  F_SETLKW waits for the lock and has it when the holder dies; a signal
      cuts the wait short, EINTR.  Two files refuse each other nothing, and
      SEEK_CUR and SEEK_END place a range as they place a read.
  4.  A kind of lock that is none, a command that is none, F_GETLK asked
      about F_UNLCK, a whence that is none and a start before the file are
      EINVAL; a descriptor with no file behind it is EBADF; and so is a write
      lock on a descriptor open for reading only, a read lock on one open for
      writing only.
  5.  flock: exclusive and shared, through a dup the same description, and a
      description opened anew another; a child shares its parent's
      description and has a lock of its own refused; the lock lives while the
      parent holds the description, and goes when the last descriptor of it
      closes; it waits, and a signal cuts that short; and neither kind of
      lock refuses the other.
  6.  exec: the descriptors marked for it close, and the record locks with
      them; a description that stays keeps its flock.
  7.  A file of the tree in RAM is locked the same way, and closing another
      file of the tree touches none of its locks.

Runs inside the build container:  make test-filelock
  or directly:  python3 scripts/test_filelock.py <build/malix.elf>
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import debian_toolchain as dt  # noqa: E402

TEST_C = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void die(const char *what) {
    perror(what);
    _exit(99);
}

/* the name of what a call answered: ok, or the error */
static const char *ans(int rc) {
    if (rc == 0) return "ok";
    switch (errno) {
    case EAGAIN: return "EAGAIN";
    case EINVAL: return "EINVAL";
    case EBADF:  return "EBADF";
    case EINTR:  return "EINTR";
    case ENOMEM: return "ENOMEM";
    default:     return "other";
    }
}

static struct flock lk(int type, int whence, long long start, long long len) {
    struct flock fl;
    memset(&fl, 0, sizeof fl);
    fl.l_type = (short)type;
    fl.l_whence = (short)whence;
    fl.l_start = start;
    fl.l_len = len;
    return fl;
}

#define SETLK(fd, name, ...) do { \
    struct flock f_ = lk(__VA_ARGS__); \
    printf("%s: %s\n", name, ans(fcntl(fd, F_SETLK, &f_))); \
} while (0)

#define GETLK(fd, name, ...) do { \
    struct flock f_ = lk(__VA_ARGS__); \
    int r_ = fcntl(fd, F_GETLK, &f_); \
    if (r_ != 0) printf("%s: %s\n", name, ans(r_)); \
    else printf("%s: ok type %d pid %d start %lld len %lld\n", name, (int)f_.l_type, (int)f_.l_pid, \
                 (long long)f_.l_start, (long long)f_.l_len); \
} while (0)

#define FLOCK(fd, name, op) printf("%s: %s\n", name, ans(flock(fd, (op))))

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static long long ms_since(double t0) {
    return (long long)((now_s() - t0) * 1000.0);
}

static void asleep(double s) {
    struct timespec left = { .tv_sec = (time_t)s, .tv_nsec = (long)((s - (double)(time_t)s) * 1e9) };
    while (nanosleep(&left, &left) == -1 && errno == EINTR) {
        continue;
    }
}

static void tell(int fd) {
    char c = 'L';
    if (write(fd, &c, 1) != 1) die("write");
}

static void waitfor(int fd) {
    char c;
    if (read(fd, &c, 1) != 1) die("read");
}

/* a pipe pair: [0] the child tells the parent it holds its lock, [1] the
 * parent tells the child to let it go and end */
static int hold[2], go[2];

static void pipes(void) {
    if (pipe(hold) != 0 || pipe(go) != 0) die("pipe");
}

static volatile sig_atomic_t alarms_n;

static void count_alarm(int sig) {
    (void)sig;
    alarms_n++;
}

static void arm_alarm(double s) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = count_alarm;              /* no SA_RESTART: the wait is cut short */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, NULL);
    struct itimerval it;
    it.it_interval.tv_sec = 0;
    it.it_interval.tv_usec = 0;
    it.it_value.tv_sec = 0;
    it.it_value.tv_usec = (long)(s * 1e6);
    setitimer(ITIMER_REAL, &it, NULL);
}

static int thread_fd;
static void *thread_locks(void *path) {
    struct flock fl = lk(F_WRLCK, SEEK_SET, 1000, 100);
    thread_fd = open((const char *)path, O_RDWR);
    if (thread_fd < 0) die("thread open");
    printf("thread setlk write 1000-1100: %s\n", ans(fcntl(thread_fd, F_SETLK, &fl)));
    return NULL;                              /* the descriptor stays open: so does the lock */
}

/* After exec: the descriptor marked for it is gone, with its record lock;
 * the other is the same open file description, with its flock */
static int again(int argc, char **argv) {
    if (argc != 5) die("again: arguments");
    const char *pa = argv[2];
    int keep = atoi(argv[3]), gone = atoi(argv[4]);
    printf("exec descriptor marked for it: %s\n", ans(fcntl(gone, F_GETFD)));
    printf("exec descriptor kept: %s\n", ans(fcntl(keep, F_GETFD)));
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(pa, O_RDWR);
        SETLK(fd, "exec child setlk the range of the gone one", F_WRLCK, SEEK_SET, 3000, 100);
        _exit(0);
    }
    int st;
    waitpid(pid, &st, 0);
    pid = fork();
    if (pid == 0) {
        int fd = open(pa, O_RDWR);
        FLOCK(fd, "exec child flock on a description of its own", LOCK_SH | LOCK_NB);
        _exit(0);
    }
    waitpid(pid, &st, 0);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 5 && strcmp(argv[1], "again") == 0) {
        return again(argc, argv);
    }
    const char *dir = "/disk/w";
    char pa[128];
    snprintf(pa, sizeof pa, "%s/a", dir);
    char pb[128];
    snprintf(pb, sizeof pb, "%s/b", dir);
    int a = open(pa, O_RDWR | O_CREAT | O_TRUNC, 0644);
    int b = open(pb, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (a < 0 || b < 0) die("open");
    if (ftruncate(a, 4096) != 0) die("ftruncate");
    pipes();
    int st;

    /* --- 1. in one process */
    GETLK(a, "getlk before any", F_WRLCK, SEEK_SET, 10, 10);
    SETLK(a, "setlk write 10-20", F_WRLCK, SEEK_SET, 10, 10);
    GETLK(a, "getlk own", F_WRLCK, SEEK_SET, 10, 10);
    SETLK(a, "setlk write 15-25", F_WRLCK, SEEK_SET, 15, 10);
    SETLK(a, "unlock 12-14", F_UNLCK, SEEK_SET, 12, 2);
    SETLK(a, "setlk write 30-end", F_WRLCK, SEEK_SET, 30, 0);
    if (fork() == 0) {                       /* a child finds the shape, range by range */
        int fd = open(pa, O_RDWR);
        SETLK(fd, "child setlk 10-12", F_WRLCK, SEEK_SET, 10, 2);
        SETLK(fd, "child setlk 12-14", F_WRLCK, SEEK_SET, 12, 2);
        SETLK(fd, "child setlk 14-25", F_WRLCK, SEEK_SET, 14, 11);
        SETLK(fd, "child setlk 25-30", F_WRLCK, SEEK_SET, 25, 5);
        SETLK(fd, "child setlk 30 to a million", F_WRLCK, SEEK_SET, 30, 1000000);
        SETLK(fd, "child setlk past a million", F_WRLCK, SEEK_SET, 1030000, 5);
        _exit(0);
    }
    waitpid(-1, &st, 0);
    SETLK(a, "unlock 10 to a million", F_UNLCK, SEEK_SET, 0, 2000000);

    /* --- 2. between processes */
    SETLK(a, "setlk write 100-200", F_WRLCK, SEEK_SET, 100, 100);
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        struct flock fl = lk(F_WRLCK, SEEK_SET, 150, 10);
        int rc = fcntl(fd, F_GETLK, &fl);
        printf("child getlk the parent's lock: %s type %d pid %d start %lld len %lld\n", ans(rc),
               rc ? -1 : (int)fl.l_type, rc ? -1 : (int)fl.l_pid, rc ? -1 : (long long)fl.l_start,
               rc ? -1 : (long long)fl.l_len);
        printf("child getlk the owner is the parent: %d\n", rc == 0 && fl.l_pid == getppid());
        GETLK(fd, "child getlk a read asked inside it", F_RDLCK, SEEK_SET, 160, 5);
        SETLK(fd, "child setlk write inside it", F_WRLCK, SEEK_SET, 150, 10);
        SETLK(fd, "child setlk read inside it", F_RDLCK, SEEK_SET, 150, 10);
        SETLK(fd, "child setlk read beside it", F_RDLCK, SEEK_SET, 0, 50);
        tell(hold[1]);
        waitfor(go[0]);
        SETLK(fd, "child unlock the read", F_UNLCK, SEEK_SET, 0, 50);
        _exit(0);
    }
    waitfor(hold[0]);
    SETLK(a, "setlk read beside a read", F_RDLCK, SEEK_SET, 0, 50);
    SETLK(a, "setlk write against a read", F_WRLCK, SEEK_SET, 0, 50);
    SETLK(a, "unlock the read", F_UNLCK, SEEK_SET, 0, 50);
    tell(go[1]);
    waitpid(-1, &st, 0);
    SETLK(a, "setlk write after the read went", F_WRLCK, SEEK_SET, 0, 50);
    SETLK(a, "unlock 0-50", F_UNLCK, SEEK_SET, 0, 50);

    /* a descriptor's closing lets them go, and wakes who waits for them */
    {
        int a5 = open(pa, O_RDWR);
        SETLK(a5, "setlk write 350-360", F_WRLCK, SEEK_SET, 350, 10);
        if (fork() == 0) {
            int fd = open(pa, O_RDWR);
            double t = now_s();
            struct flock f2 = lk(F_WRLCK, SEEK_SET, 350, 10);
            printf("child setlkw released by a close: %s\n", ans(fcntl(fd, F_SETLKW, &f2)));
            printf("child setlkw released by a close waited ms: %lld\n", ms_since(t));
            _exit(0);
        }
        asleep(0.2);
        close(a5);
        waitpid(-1, &st, 0);
    }

    /* the holder's death lets it go */
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        SETLK(fd, "child setlk write 400-500", F_WRLCK, SEEK_SET, 400, 100);
        tell(hold[1]);
        asleep(1.0);                          /* ends with the lock held */
        _exit(0);
    }
    waitfor(hold[0]);
    SETLK(a, "setlk while the holder lives", F_WRLCK, SEEK_SET, 400, 100);
    waitpid(-1, &st, 0);
    SETLK(a, "setlk after the holder died", F_WRLCK, SEEK_SET, 400, 100);
    SETLK(a, "unlock 400-500", F_UNLCK, SEEK_SET, 400, 100);

    /* closing any descriptor of the file lets them go: a dup's closing does */
    {
        int a3 = open(pa, O_RDWR), a4 = dup(a3);
        SETLK(a3, "setlk write 600-700", F_WRLCK, SEEK_SET, 600, 100);
        close(a4);
        if (fork() == 0) {
            int fd = open(pa, O_RDWR);
            SETLK(fd, "child setlk after a dup of the holder's closed", F_WRLCK, SEEK_SET, 600, 100);
            _exit(0);
        }
        waitpid(-1, &st, 0);
        close(a3);
    }

    /* a child of fork has none of its parent's */
    int a2 = open(pa, O_RDWR);
    SETLK(a2, "setlk write 800-900", F_WRLCK, SEEK_SET, 800, 100);
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        GETLK(fd, "child getlk what its parent holds", F_WRLCK, SEEK_SET, 850, 10);
        SETLK(fd, "child setlk what its parent holds", F_WRLCK, SEEK_SET, 800, 100);
        _exit(0);
    }
    waitpid(-1, &st, 0);
    SETLK(a2, "setlk the parent's own again", F_WRLCK, SEEK_SET, 800, 100);
    SETLK(a2, "unlock 800-900", F_UNLCK, SEEK_SET, 800, 100);

    /* the threads of a process share them */
    pthread_t th;
    if (pthread_create(&th, NULL, thread_locks, pa) != 0) die("pthread_create");
    pthread_join(th, NULL);
    GETLK(a2, "getlk the thread's lock from the main thread", F_WRLCK, SEEK_SET, 1050, 30);
    SETLK(a2, "setlk over the thread's lock", F_WRLCK, SEEK_SET, 1000, 100);
    SETLK(a2, "unlock 1000-1100", F_UNLCK, SEEK_SET, 1000, 100);

    /* --- 3. F_SETLKW waits */
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        SETLK(fd, "child setlk write 1200-1300", F_WRLCK, SEEK_SET, 1200, 100);
        tell(hold[1]);
        asleep(0.3);
        _exit(0);
    }
    waitfor(hold[0]);
    double t0 = now_s();
    struct flock fl = lk(F_WRLCK, SEEK_SET, 1200, 100);
    int rc = fcntl(a2, F_SETLKW, &fl);
    printf("setlkw: %s\n", ans(rc));
    printf("setlkw waited ms: %lld\n", ms_since(t0));
    waitpid(-1, &st, 0);
    SETLK(a2, "unlock 1200-1300", F_UNLCK, SEEK_SET, 1200, 100);

    /* a signal cuts the wait short */
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        SETLK(fd, "child setlk write 1400-1500", F_WRLCK, SEEK_SET, 1400, 100);
        tell(hold[1]);
        asleep(3.0);
        _exit(0);
    }
    waitfor(hold[0]);
    alarms_n = 0;
    arm_alarm(0.3);
    t0 = now_s();
    fl = lk(F_WRLCK, SEEK_SET, 1400, 100);
    rc = fcntl(a2, F_SETLKW, &fl);
    printf("setlkw cut by a signal: %s\n", ans(rc));
    printf("setlkw waited until the signal ms: %lld\n", ms_since(t0));
    printf("alarms: %d\n", (int)alarms_n);
    waitpid(-1, &st, 0);

    /* two files refuse each other nothing */
    if (fork() == 0) {
        SETLK(b, "child setlk write on b 0-100", F_WRLCK, SEEK_SET, 0, 100);
        tell(hold[1]);
        waitfor(go[0]);
        _exit(0);
    }
    waitfor(hold[0]);
    SETLK(a2, "setlk the same range on a", F_WRLCK, SEEK_SET, 0, 100);
    SETLK(b, "setlk the locked range on b", F_WRLCK, SEEK_SET, 0, 100);
    tell(go[1]);
    waitpid(-1, &st, 0);
    SETLK(a2, "unlock a 0-100", F_UNLCK, SEEK_SET, 0, 100);

    /* SEEK_CUR and SEEK_END place a range as they place a read */
    if (lseek(a2, 100, SEEK_SET) != 100) die("lseek");
    SETLK(a2, "setlk from here 10 for 5", F_WRLCK, SEEK_CUR, 10, 5);
    SETLK(a2, "setlk from the end back 100 for 10", F_WRLCK, SEEK_END, -100, 10);
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        SETLK(fd, "child setlk 110-115", F_WRLCK, SEEK_SET, 110, 5);
        SETLK(fd, "child setlk 115-116", F_WRLCK, SEEK_SET, 115, 1);
        SETLK(fd, "child setlk 4000-4006", F_WRLCK, SEEK_SET, 4000, 6);
        SETLK(fd, "child setlk 3995-3996", F_WRLCK, SEEK_SET, 3995, 1);
        _exit(0);
    }
    waitpid(-1, &st, 0);
    SETLK(a2, "unlock from here", F_UNLCK, SEEK_CUR, 10, 5);
    SETLK(a2, "unlock from the end", F_UNLCK, SEEK_END, -100, 10);

    /* --- 4. what is refused */
    SETLK(a2, "kind 3", 3, SEEK_SET, 0, 10);
    GETLK(a2, "getlk asked about unlocked", F_UNLCK, SEEK_SET, 0, 10);
    SETLK(a2, "whence 7", F_WRLCK, 7, 0, 10);
    SETLK(a2, "start before the file", F_WRLCK, SEEK_SET, -1, 10);
    fl = lk(F_WRLCK, SEEK_SET, 0, 10);
    printf("command 99: %s\n", ans(fcntl(a2, 99, &fl)));
    int p[2];
    if (pipe(p) != 0) die("pipe");
    SETLK(p[0], "record lock on a pipe", F_WRLCK, SEEK_SET, 0, 10);
    int ro = open(pa, O_RDONLY), wo = open(pa, O_WRONLY);
    SETLK(ro, "write lock on a read-only descriptor", F_WRLCK, SEEK_SET, 0, 10);
    SETLK(wo, "read lock on a write-only descriptor", F_RDLCK, SEEK_SET, 0, 10);
    SETLK(ro, "read lock on a read-only descriptor", F_RDLCK, SEEK_SET, 0, 10);
    SETLK(wo, "write lock on a write-only descriptor", F_WRLCK, SEEK_SET, 0, 10);
    SETLK(ro, "unlock the read-only's", F_UNLCK, SEEK_SET, 0, 10);
    SETLK(wo, "unlock the write-only's", F_UNLCK, SEEK_SET, 0, 10);
    close(ro);
    close(wo);
    close(p[0]);
    close(p[1]);

    /* --- 5. flock */
    int fa = open(pa, O_RDWR), fa2 = dup(fa), fb = open(pa, O_RDWR);
    FLOCK(fa, "flock ex", LOCK_EX);
    FLOCK(fa2, "flock ex again through the dup", LOCK_EX | LOCK_NB);
    FLOCK(fa2, "flock sh the same description", LOCK_SH | LOCK_NB);
    FLOCK(fb, "flock ex another description", LOCK_EX | LOCK_NB);
    FLOCK(fb, "flock sh another description", LOCK_SH | LOCK_NB);
    FLOCK(fa2, "flock ex against a shared one", LOCK_EX | LOCK_NB);
    FLOCK(fb, "flock un", LOCK_UN);
    FLOCK(fa2, "flock ex after the other let go", LOCK_EX | LOCK_NB);
    if (fork() == 0) {
        FLOCK(fa2, "child flock ex on its parent's description", LOCK_EX | LOCK_NB);
        int fc = open(pa, O_RDWR);
        FLOCK(fc, "child flock sh on a description of its own", LOCK_SH | LOCK_NB);
        _exit(0);
    }
    waitpid(-1, &st, 0);
    FLOCK(fb, "flock sh while the parent holds the description", LOCK_SH | LOCK_NB);
    close(fa2);
    FLOCK(fb, "flock sh with one descriptor of the holder left", LOCK_SH | LOCK_NB);
    close(fa);
    FLOCK(fb, "flock sh after the last descriptor of the holder closed", LOCK_SH | LOCK_NB);
    FLOCK(fb, "flock un again", LOCK_UN);

    /* it waits */
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        FLOCK(fd, "child flock ex to be waited for", LOCK_EX);
        tell(hold[1]);
        asleep(0.3);
        _exit(0);
    }
    waitfor(hold[0]);
    t0 = now_s();
    rc = flock(fb, LOCK_EX);
    printf("flock waiting: %s\n", ans(rc));
    printf("flock waited ms: %lld\n", ms_since(t0));
    waitpid(-1, &st, 0);
    FLOCK(fb, "flock un the waited-for", LOCK_UN);

    /* a signal cuts that short */
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        FLOCK(fd, "child flock ex to be cut", LOCK_EX);
        tell(hold[1]);
        asleep(3.0);
        _exit(0);
    }
    waitfor(hold[0]);
    alarms_n = 0;
    arm_alarm(0.3);
    t0 = now_s();
    rc = flock(fb, LOCK_EX);
    printf("flock cut by a signal: %s\n", ans(rc));
    printf("flock waited until the signal ms: %lld\n", ms_since(t0));
    printf("alarms again: %d\n", (int)alarms_n);
    waitpid(-1, &st, 0);

    /* the closing of the holder's last descriptor lets a waiter in */
    FLOCK(fb, "flock ex for a close to release", LOCK_EX | LOCK_NB);
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        double t = now_s();
        close(fb);                             /* the copy of the holder's description, inherited: with it the lock would be the child's too */
        printf("child flock released by a close: %s\n", ans(flock(fd, LOCK_EX)));
        printf("child flock released by a close waited ms: %lld\n", ms_since(t));
        _exit(0);
    }
    asleep(0.2);
    close(fb);
    waitpid(-1, &st, 0);
    fb = open(pa, O_RDWR);

    /* neither kind refuses the other */
    FLOCK(fb, "flock ex held against record locks", LOCK_EX | LOCK_NB);
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        SETLK(fd, "child setlk beside a flock", F_WRLCK, SEEK_SET, 2000, 100);
        tell(hold[1]);
        waitfor(go[0]);
        _exit(0);
    }
    waitfor(hold[0]);
    SETLK(a2, "setlk against the child's record lock", F_WRLCK, SEEK_SET, 2000, 100);
    tell(go[1]);
    waitpid(-1, &st, 0);
    SETLK(a2, "setlk write 2100-2200, a record lock held", F_WRLCK, SEEK_SET, 2100, 100);
    FLOCK(fb, "flock un the held", LOCK_UN);  /* the flock gone: the record lock alone is held */
    if (fork() == 0) {
        int fd = open(pa, O_RDWR);
        FLOCK(fd, "child flock beside a record lock", LOCK_SH | LOCK_NB);
        _exit(0);
    }
    waitpid(-1, &st, 0);
    SETLK(a2, "unlock 2100-2200", F_UNLCK, SEEK_SET, 2100, 100);

    /* what flock refuses */
    int q[2];
    if (pipe(q) != 0) die("pipe");
    FLOCK(q[0], "flock on a pipe", LOCK_EX);
    FLOCK(fb, "flock 0", 0);
    FLOCK(fb, "flock mandatory", LOCK_MAND);
    close(q[0]);
    close(q[1]);

    /* --- a file of the tree in RAM, which has no mount */
    int r1 = open("/tmp/fl-a", O_RDWR | O_CREAT | O_TRUNC, 0644);
    int r2 = open("/tmp/fl-b", O_RDWR | O_CREAT | O_TRUNC, 0644);
    int r3 = open("/tmp/fl-c", O_RDWR | O_CREAT | O_TRUNC, 0644);
    SETLK(r1, "ram setlk write 0-10", F_WRLCK, SEEK_SET, 0, 10);
    SETLK(r2, "ram setlk write on another file", F_WRLCK, SEEK_SET, 0, 10);
    close(r3);                               /* another file of the tree: touches neither */
    if (fork() == 0) {
        int fd = open("/tmp/fl-a", O_RDWR);
        SETLK(fd, "ram child setlk 0-10", F_WRLCK, SEEK_SET, 0, 10);
        _exit(0);
    }
    waitpid(-1, &st, 0);
    SETLK(r1, "ram unlock", F_UNLCK, SEEK_SET, 0, 10);
    close(r1);
    close(r2);

    /* --- 6. exec */
    SETLK(a2, "setlk write 3000-3100 for exec", F_WRLCK, SEEK_SET, 3000, 100);
    if (fcntl(a2, F_SETFD, FD_CLOEXEC) != 0) die("cloexec");
    FLOCK(fb, "flock ex for exec", LOCK_EX | LOCK_NB);
    char keep[16], gone[16];
    snprintf(keep, sizeof keep, "%d", fb);
    snprintf(gone, sizeof gone, "%d", a2);
    fflush(stdout);
    execl(argv[0], argv[0], "again", pa, keep, gone, NULL);
    die("execl");
    return 1;
}
"""

GETLK_LINE = re.compile(r"^ok type (-?\d+) pid (-?\d+) start (-?\d+) len (-?\d+)$")


def said(out: str) -> str:
    """what the shell printed of a command: without its echo and the prompt after"""
    if "\r\n" in out:
        out = out.split("\r\n", 1)[1]
    return out.rsplit("malix:/# ", 1)[0].strip()


def make_disk(disk: str, files) -> None:
    """a small ext2 disk with FILES, (path here, path on the disk), on it"""
    with tempfile.TemporaryDirectory() as stage:
        for src, rel in files:
            dst = os.path.join(stage, rel)
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil.copyfile(src, dst)
            shutil.copymode(src, dst)
        subprocess.run(["dd", "if=/dev/zero", "of=" + disk, "bs=1M", "count=32", "status=none"], check=True)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", stage, "-O", "^dir_index",
                        "-F", "-q", disk], check=True)


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2
    elf = os.path.abspath(sys.argv[1])
    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message +
              ("" if cond else "  " + str(detail)[-1500:]), flush=True)
        if not cond:
            failures += 1

    work = tempfile.mkdtemp(prefix="malix-filelock-")
    sess = None
    try:
        # the program, built by the container's gcc, static: it needs no library on the disk
        src = os.path.join(work, "filelockw.c")
        with open(src, "w") as f:
            f.write(TEST_C.lstrip("\n"))
        prog = os.path.join(work, "filelockw")
        rc, out, err = dt.run(["gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-static",
                               "-pthread", "-o", prog, src])
        assert rc == 0, f"gcc did not build the program:\n{out}{err}"
        disk = os.path.join(work, "disk.img")
        make_disk(disk, [(prog, "w/filelockw")])
        sess = dt.QemuDiskSession(elf, disk)
        boot = sess.read_until("malix:/# ", 30.0)
        check("[ext2] mounted /disk" in boot and "[KERNEL PANIC]" not in boot,
              "boot: the disk is mounted", boot[-1500:])

        out = said(sess.run("/disk/w/filelockw", timeout=180.0))
        lines = dict((k.strip(), v.strip()) for k, v in
                     (l.split(":", 1) for l in out.splitlines() if ": " in l))
        print(out, flush=True)

        def is_(name, want):
            return lines.get(name) == want

        def number(name):
            m = re.search(r"(\d+)", lines.get(name, ""))
            return int(m.group(1)) if m else -1

        def getlk(name):
            m = GETLK_LINE.match(lines.get(name, ""))
            return (int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4))) if m else None

        # --- 1. in one process
        check(getlk("getlk before any") == (2, 0, 10, 10), "before any, F_GETLK says the range unlocked", lines)
        check(is_("setlk write 10-20", "ok") and getlk("getlk own") == (2, 0, 10, 10),
              "a write lock is had, and the process's own lock refuses the process not", lines)
        shape = [is_("child setlk 10-12", "EAGAIN"), is_("child setlk 12-14", "ok"),
                 is_("child setlk 14-25", "EAGAIN"), is_("child setlk 25-30", "ok")]
        check(all(shape), "a lock set over another takes its place, and an unlocked range inside it splits it: "
              "a child finds 10-12 held, 12-14 free, 14-25 held, 25-30 free", lines)
        check(is_("child setlk 30 to a million", "EAGAIN") and is_("child setlk past a million", "EAGAIN"),
              "and a length of zero locks from there to the end of the file: a probe far beyond a million is refused too", lines)

        # --- 2. between processes
        found = getlk("child getlk the parent's lock")
        check(is_("setlk write 100-200", "ok") and found is not None and found[0] == 1 and found[2:] == (100, 100)
              and is_("child getlk the owner is the parent", "1"),
              "F_GETLK tells another process's lock: write, the owner its parent, 100 for 100", lines)
        asked = getlk("child getlk a read asked inside it")
        check(asked is not None and asked[0] == 1 and asked[2:] == (100, 100),
              "and the same to a read lock asked for inside it, which the write lock refuses", lines)
        check(is_("child setlk write inside it", "EAGAIN") and is_("child setlk read inside it", "EAGAIN"),
              "a write lock refuses another process's write lock and its read lock: EAGAIN", lines)
        check(is_("child setlk read beside it", "ok") and is_("setlk read beside a read", "ok")
              and is_("setlk write against a read", "EAGAIN") and is_("child unlock the read", "ok")
              and is_("setlk write after the read went", "ok"),
              "a read lock beside a read lock is had; a write lock over the other's read lock is not, and is once the read goes", lines)
        check(is_("child setlk write 400-500", "ok") and is_("setlk while the holder lives", "EAGAIN")
              and is_("setlk after the holder died", "ok"),
              "the holder's death lets its locks go: refused while it lives, had after", lines)
        waited = number("child setlkw released by a close waited ms")
        check(is_("child setlkw released by a close", "ok") and 100 <= waited <= 3000,
              f"the closing of the holder's descriptor lets a waiter in, and wakes it: {waited} ms after it began to wait", lines)
        check(is_("child setlk after a dup of the holder's closed", "ok"),
              "closing any descriptor of the file lets the process's locks go: the closing of a dup does", lines)
        held = getlk("child getlk what its parent holds")
        check(held is not None and held[0] == 1 and held[2:] == (800, 100)
              and is_("child setlk what its parent holds", "EAGAIN") and is_("setlk the parent's own again", "ok"),
              "a child of fork has none of its parent's locks: it sees them, is refused by them, while the parent is not", lines)
        check(is_("thread setlk write 1000-1100", "ok") and getlk("getlk the thread's lock from the main thread") == (2, 0, 1050, 30)
              and is_("setlk over the thread's lock", "ok"),
              "the threads of a process share its locks: what a thread locked, the main thread sees as its own and sets over", lines)

        # --- 3. waiting
        waited = number("setlkw waited ms")
        check(is_("setlkw", "ok") and 250 <= waited <= 3000,
              f"F_SETLKW waits for the lock, and has it when the holder dies: {waited} ms for a holder gone in 300", lines)
        cut = number("setlkw waited until the signal ms")
        check(is_("setlkw cut by a signal", "EINTR") and 250 <= cut <= 3000 and number("alarms") == 1,
              f"a signal cuts the wait of F_SETLKW short: EINTR at {cut} ms, the handler run once", lines)
        check(is_("setlk the same range on a", "ok") and is_("setlk the locked range on b", "EAGAIN"),
              "two files refuse each other nothing", lines)
        check(is_("child setlk 110-115", "EAGAIN") and is_("child setlk 115-116", "ok")
              and is_("child setlk 4000-4006", "EAGAIN") and is_("child setlk 3995-3996", "ok"),
              "SEEK_CUR and SEEK_END place a range as they place a read: 110-115 from 100, and 3996-4006 from the end of 4096", lines)

        # --- 4. what is refused
        check(is_("kind 3", "EINVAL") and is_("getlk asked about unlocked", "EINVAL")
              and is_("whence 7", "EINVAL") and is_("start before the file", "EINVAL") and is_("command 99", "EINVAL"),
              "a kind of lock that is none, F_GETLK asked about F_UNLCK, a whence that is none, a start before the file and a command that is none are EINVAL", lines)
        check(is_("record lock on a pipe", "EBADF") and is_("write lock on a read-only descriptor", "EBADF")
              and is_("read lock on a write-only descriptor", "EBADF") and is_("read lock on a read-only descriptor", "ok")
              and is_("write lock on a write-only descriptor", "ok"),
              "a descriptor with no file behind it is EBADF, and a write lock on one open for reading only, a read lock on one open for writing only; the others are had", lines)

        # --- 5. flock
        check(is_("flock ex", "ok") and is_("flock ex again through the dup", "ok")
              and is_("flock sh the same description", "ok"), "flock: exclusive, again through a dup, and shared by the same description", lines)
        check(is_("flock ex another description", "EAGAIN") and is_("flock sh another description", "ok")
              and is_("flock ex against a shared one", "EAGAIN") and is_("flock un", "ok")
              and is_("flock ex after the other let go", "ok"),
              "another description: exclusive refused while the first holds shared, shared had, and exclusive had once the other lets go", lines)
        check(is_("child flock ex on its parent's description", "ok") and is_("child flock sh on a description of its own", "EAGAIN"),
              "a child shares its parent's open file description, and has its own description refused", lines)
        check(is_("flock sh while the parent holds the description", "EAGAIN")
              and is_("flock sh with one descriptor of the holder left", "EAGAIN")
              and is_("flock sh after the last descriptor of the holder closed", "ok"),
              "the lock lives while the parent holds the description, and goes when the last descriptor of it closes", lines)
        waited = number("flock waited ms")
        check(is_("flock waiting", "ok") and 250 <= waited <= 3000 and is_("flock un the waited-for", "ok"),
              f"flock waits for the lock: {waited} ms for a holder gone in 300", lines)
        cut = number("flock waited until the signal ms")
        check(is_("flock cut by a signal", "EINTR") and 250 <= cut <= 3000 and number("alarms again") == 1,
              f"and a signal cuts that short: EINTR at {cut} ms", lines)
        check(is_("flock ex held against record locks", "ok") and is_("child setlk beside a flock", "ok")
              and is_("setlk against the child's record lock", "EAGAIN") and is_("flock un the held", "ok")
              and is_("setlk write 2100-2200, a record lock held", "ok") and is_("child flock beside a record lock", "ok"),
              "neither kind of lock refuses the other: a record lock beside a flock, a flock beside a record lock, each own kind refusing", lines)
        waited = number("child flock released by a close waited ms")
        check(is_("flock ex for a close to release", "ok") and is_("child flock released by a close", "ok")
              and 100 <= waited <= 3000,
              f"the closing of the holder's last descriptor lets a waiter of flock in: {waited} ms after it began to wait", lines)
        check(is_("flock on a pipe", "EBADF") and is_("flock 0", "EINVAL") and is_("flock mandatory", "EINVAL"),
              "flock on a pipe is EBADF; no operation, and a mandatory one, are EINVAL", lines)

        # --- a file of the tree in RAM
        check(is_("ram setlk write 0-10", "ok") and is_("ram child setlk 0-10", "EAGAIN") and is_("ram unlock", "ok"),
              "a file of the tree in RAM is locked the same way, and closing another file of the tree touched it not", lines)

        # --- 6. exec
        check(is_("exec descriptor marked for it", "EBADF") and is_("exec descriptor kept", "ok")
              and is_("exec child setlk the range of the gone one", "ok") and is_("exec child flock on a description of its own", "EAGAIN"),
              "exec: the descriptor marked for it closes and its record lock goes; the one kept holds its flock still", lines)

        sess.check_kernel_log("the file locks")
        print("[pass] the kernel answered every syscall the program asked for, without a word")
        sess.poweroff()
        sess.close()
        sess = None
        print("[pass] clean PSCI poweroff")
    finally:
        if sess:
            sess.close()
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        print(f"\n{failures} check(s) failed")
        return 1
    print("\nFile locks: all tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
