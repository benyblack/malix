#!/usr/bin/env python3
"""Named pipes, for Malix.

A fifo is an inode of a kind of its own that opens as a pipe does: mknod
and mkfifo make one, in the kernel's tree of files in RAM and on an ext2
disk, and every descriptor open on it is an end of one pipe.  A C program,
a shell script and GNU make each say what they see of one, through the
Linux ABI that Debian's programs use:

  fifotest, the program: what stat says of a fifo and what a listing says
     of it; the openings that wait for the other end, a reader for a
     writer and a writer for a reader, and the ones that do not wait
     (ENXIO for a writer with no reader); 200000 bytes through one, whole;
     the end of the file once the last writer closed; the pipe gone with
     its last end, so that what no one read is lost; both ends in one
     descriptor; SIGPIPE and EPIPE;
     poll and select on its ends; a fifo let go of its name while its ends
     are open; as many open at once as there are pipes and ENOSPC for the
     next, and how many that is, which the suite asks again after the
     rest of its work; an end that is an end still in the program exec'd
     on it; and one on the disk, left there for the host
  the script, with dash and busybox: mkfifo, the p of ls -l, fifo from
     stat, a word through one from a writer that started first, 20000
     lines through one, and one on the disk
  GNU make -j4, building a project of three sub-makes with eight jobs of
     200 ms each: make's job server is a fifo, there in /tmp while make
     runs and gone when it ends, and it hands out four tokens, so of the
     24 jobs at the most 4 ran at once (the same project on Linux gives
     4).  Make says nothing of a fifo it could not make, as it said at
     each run on the kernel as it was: "jobserver mkfifo: /tmp/GMfifoNNN:
     Function not implemented".  The recipes that need a shell run through
     dash, as on Malix they must: make runs the rest through /bin/sh -c,
     and Malix's own /bin/sh has no -c but reads the console.

After the poweroff the host reads the disk back: debugfs says the fifo left
on it is a fifo, and e2fsck -fn finds nothing to do.  All of it runs twice.
The first pass grows the kernel's caches to what the work needs, as a slab
allocator's do.  Before the second pass and after each part of it the
program says how many named pipes can be had at once, sixteen on Malix,
where a pipe is sixteen pages and there are sixteen: a pipe left behind by
the script's writers in the background or by make and its three sub-makes
is one fewer, and the number must be the same each time.  The free pages
are not compared.  The kernel as it is does not give back all it gave a
process that was exec'd out of a program of Linux's ABI: 24 programs so
started and ended cost 2 to 3 pages, each time, and a build of make's 8 to
12, on main as here.  That is older than named pipes and not this suite's
to judge; a pipe is what is looked for here.

The program's lines hold on Linux, where it was run first, but one: mknod
of a device is EPERM on Malix, where a device is the kernel's own to have,
and there root makes it.

Runs inside the build container:  make test-fifo
  or directly:  python3 scripts/test_fifo.py <build/malix.elf> [--cpus N]
"""

import argparse
import os
import pty
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time
import tty

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import debian_toolchain as dt  # noqa: E402
import qemu_hang  # noqa: E402

DISK_MB = 16
MAKE_JOBS = 4
# the jobs of the project: three sub-makes with eight each
JOBS = 24
# the [pass] lines the program prints when all of it holds
PROGRAM_PASSES = 53
# the [pass] lines the script prints when all of it holds
SCRIPT_PASSES = 8

FIFOTEST_C = r"""/* Named pipes on Malix, through the Linux ABI that Debian's programs use:
 * what a program sees of a fifo, on the kernel's tree of files in RAM (/tmp)
 * and on the ext2 disk (/disk).  It prints a [pass] line for what holds and a
 * [fail] line, with why, for what does not, and says PASS or FAIL at the end.
 *
 * It is five programs in one, by its first argument:
 *   (nothing)              the tests
 *   only NAME...           the tests named: make, mknod, listing, open,
 *                          nonblock, data, newpipe, rdwr, broken, poll,
 *                          unlinked, many, exec, disk
 *   writer FD              writes a line to the descriptor FD: a program that
 *                          was exec'd with an end of a fifo open
 *   overlap NAME MS        notes when it starts and when it ends, in files of
 *                          /tmp/js: a job for GNU make's job server to limit
 *   overlap-check MOST DIR how many of the noted jobs ran at once, at the
 *                          most: MOST at the most, or it is a fail, and two at
 *                          the least, or none ran together */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *F = "/tmp/fifotest.fifo";
static const char *F2 = "/tmp/fifotest.other";
static const char *SELF = "/disk/bin/fifotest"; /* itself, as it was run */

#define BIG 200000

static int fails;
static int passes;

static void ok(const char *what) {
    passes++;
    printf("[pass] %s\n", what);
}

static void bad(const char *what, const char *why) {
    fails++;
    printf("[fail] %s: %s\n", what, why);
}

#define ES() (strerror(errno))

/* what holds is said as WHAT; what does not is said with why, from the rest */
#define CHECK(cond, what, ...) \
    do { \
        if (cond) { \
            ok(what); \
        } else { \
            char why_[300]; \
            snprintf(why_, sizeof(why_), __VA_ARGS__); \
            bad(what, why_); \
        } \
    } while (0)

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static long long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

static void msleep(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static unsigned char pattern_byte(long i) {
    return (unsigned char)((i * 131L + 7L) & 0xff);
}

/* 1. made, and what stat says of it: on the tree in RAM and on the disk */
static void t_make(const char *path) {
    struct stat st;
    char msg[128];
    unlink(path);
    errno = 0;
    snprintf(msg, sizeof(msg), "mkfifo makes a named pipe at %s", path);
    CHECK(mkfifo(path, 0640) == 0, msg, "%s", ES());
    errno = 0;
    snprintf(msg, sizeof(msg), "stat says %s is a fifo", path);
    CHECK(lstat(path, &st) == 0 && S_ISFIFO(st.st_mode), msg, "%s", ES());
    CHECK(st.st_size == 0, "a fifo has no size", "size %lld", (long long)st.st_size);
    CHECK((st.st_mode & 0777) == 0640, "the fifo has the bits it was given", "mode %o",
          (unsigned)(st.st_mode & 0777));
    errno = 0;
    CHECK(mkfifo(path, 0600) == -1 && errno == EEXIST, "a second mkfifo on the name is EEXIST", "%s", ES());
}

/* 2. mknod: the kinds it makes, and the ones it does not */
static void t_mknod(void) {
    struct stat st;
    unlink(F2);
    errno = 0;
    CHECK(mknod(F2, S_IFIFO | 0600, 0) == 0 && lstat(F2, &st) == 0 && S_ISFIFO(st.st_mode),
          "mknod with S_IFIFO makes a fifo", "%s", ES());
    unlink(F2);
    errno = 0;
    CHECK(mknod(F2, S_IFREG | 0644, 0) == 0 && lstat(F2, &st) == 0 && S_ISREG(st.st_mode),
          "mknod with S_IFREG makes a plain file", "%s", ES());
    unlink(F2);
    errno = 0;
    CHECK(mknod(F2, S_IFCHR | 0644, makedev(1, 3)) == -1 && errno == EPERM,
          "mknod of a device is EPERM: a device is the kernel's own to have", "%s", ES());
    unlink(F2);
    errno = 0;
    CHECK(mknod(F2, 0644, 0) == 0 && lstat(F2, &st) == 0 && S_ISREG(st.st_mode),
          "mknod with no kind in the mode makes a plain file, as on Linux", "%s", ES());
    unlink(F2);
    errno = 0;
    CHECK(access(F2, F_OK) == -1, "nothing is left under the name", "%s", ES());
}

/* 3. a listing tells its kind */
static void t_listing(void) {
    DIR *d = opendir("/tmp");
    int seen = -1;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, "fifotest.fifo") == 0) {
                seen = e->d_type;
            }
        }
        closedir(d);
    }
    CHECK(seen == DT_FIFO, "a directory listing says the fifo is a fifo", "d_type %d", seen);
}

/* 4. an opening waits for the other end: a child opens the other end a
 *    third of a second in, and the opening here must take that long */
static void t_open_waits(void) {
    pid_t pid = fork();
    if (pid == 0) {
        msleep(300);
        int fd = open(F, O_WRONLY);
        if (fd < 0) {
            _exit(1);
        }
        msleep(50);
        if (write(fd, "x", 1) != 1) {
            _exit(2);
        }
        _exit(0);
    }
    double t0 = now_ms();
    errno = 0;
    int rfd = open(F, O_RDONLY);
    double waited = now_ms() - t0;
    CHECK(rfd >= 0 && waited >= 250.0, "open for reading waits for a writer", "waited %.0f ms, %s", waited, ES());
    char c = 0;
    errno = 0;
    CHECK(read(rfd, &c, 1) == 1 && c == 'x', "what the writer wrote came through the same pipe", "%s", ES());
    close(rfd);
    int st;
    waitpid(pid, &st, 0);

    pid = fork();
    if (pid == 0) {
        msleep(300);
        int fd = open(F, O_RDONLY);
        _exit(fd < 0 ? 1 : 0);
    }
    t0 = now_ms();
    errno = 0;
    int wfd = open(F, O_WRONLY);
    waited = now_ms() - t0;
    CHECK(wfd >= 0 && waited >= 250.0, "open for writing waits for a reader", "waited %.0f ms, %s", waited, ES());
    close(wfd);
    waitpid(pid, &st, 0);
}

/* 5. the ends not to block */
static void t_nonblock(void) {
    char c;
    char buf[4];
    errno = 0;
    CHECK(open(F, O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO,
          "a writer not to block, with no reader, gets ENXIO", "%s", ES());
    double t0 = now_ms();
    errno = 0;
    int r = open(F, O_RDONLY | O_NONBLOCK);
    CHECK(r >= 0 && now_ms() - t0 < 100.0, "a reader not to block has its end at once", "%s", ES());
    errno = 0;
    CHECK(read(r, &c, 1) == 0, "a read on a fifo no one writes to is the end of the file", "%s", ES());
    errno = 0;
    int w = open(F, O_WRONLY | O_NONBLOCK);
    CHECK(w >= 0, "a writer not to block goes through once a reader is there", "%s", ES());
    errno = 0;
    CHECK(read(r, &c, 1) == -1 && errno == EAGAIN, "a read with nothing in the fifo is EAGAIN, with a writer there",
          "%s", ES());
    errno = 0;
    CHECK(write(w, "abc", 3) == 3, "the ends not to block take what is written", "%s", ES());
    errno = 0;
    CHECK(read(r, buf, 3) == 3 && memcmp(buf, "abc", 3) == 0, "and give it back", "%s", ES());
    close(r);
    close(w);
}

/* 6. more than the pipe holds, from one process to another */
static unsigned char out_[BIG], in_[BIG];

static void t_data(void) {
    long i;
    for (i = 0; i < BIG; i++) {
        out_[i] = pattern_byte(i);
    }
    pid_t pid = fork();
    if (pid == 0) {
        int w = open(F, O_WRONLY);
        if (w < 0) {
            _exit(1);
        }
        long done = 0;
        while (done < BIG) {
            ssize_t n = write(w, out_ + done, BIG - done);
            if (n <= 0) {
                _exit(2);
            }
            done += n;
        }
        close(w);
        _exit(0);
    }
    int r = open(F, O_RDONLY);
    long got = 0;
    while (got < BIG) {
        ssize_t n = read(r, in_ + got, BIG - got);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        got += n;
    }
    int st;
    waitpid(pid, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && got == BIG && memcmp(in_, out_, BIG) == 0,
          "200000 bytes written by one process came out whole in the other", "writer's status %d, read %ld",
          st, got);
    char c;
    errno = 0;
    CHECK(read(r, &c, 1) == 0, "and after the writer closed, the reader reads the end of the file", "%s", ES());
    close(r);
}

/* 7. the pipe is gone with its last end */
static void t_new_pipe(void) {
    char c;
    errno = 0;
    int r = open(F, O_RDONLY | O_NONBLOCK);
    int w = open(F, O_WRONLY | O_NONBLOCK);
    CHECK(r >= 0 && w >= 0, "both ends of the fifo are open", "%s", ES());
    errno = 0;
    CHECK(write(w, "lost", 4) == 4, "something is written and not read", "%s", ES());
    close(r);
    close(w);
    errno = 0;
    r = open(F, O_RDONLY | O_NONBLOCK);
    w = open(F, O_WRONLY | O_NONBLOCK);
    CHECK(r >= 0 && w >= 0 && read(r, &c, 1) == -1 && errno == EAGAIN,
          "with the last end closed the pipe is gone: the next ends find nothing in it", "%s", ES());
    close(r);
    close(w);
}

/* 7b. both ends in one descriptor, opened for reading and writing */
static void t_rdwr(void) {
    char buf[8];
    errno = 0;
    int rw = open(F, O_RDWR | O_NONBLOCK);
    CHECK(rw >= 0, "a fifo opens for reading and writing at once, with no one at the other end", "%s", ES());
    errno = 0;
    CHECK(write(rw, "loop", 4) == 4 && read(rw, buf, 4) == 4 && memcmp(buf, "loop", 4) == 0,
          "and what it writes, it reads back", "%s", ES());
    close(rw);
    errno = 0;
    CHECK(open(F, O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO,
          "with that descriptor closed the fifo has no reader left", "%s", ES());
}

/* 8. a write with no reader left */
static void t_broken_pipe(void) {
    errno = 0;
    int r = open(F, O_RDONLY | O_NONBLOCK);
    int w = open(F, O_WRONLY | O_NONBLOCK);
    pid_t pid = fork();
    if (pid == 0) {
        close(r);
        msleep(200);
        _exit(write(w, "x", 1) == 1 ? 0 : 3);
    }
    close(r);
    int st;
    waitpid(pid, &st, 0);
    close(w);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGPIPE, "a write with no reader left ends the writer with SIGPIPE",
          "status %d", st);

    r = open(F, O_RDONLY | O_NONBLOCK);
    w = open(F, O_WRONLY | O_NONBLOCK);
    pid = fork();
    if (pid == 0) {
        signal(SIGPIPE, SIG_IGN);
        close(r);
        msleep(200);
        errno = 0;
        ssize_t n = write(w, "x", 1);
        int e = errno;
        _exit(n == -1 && e == EPIPE ? 0 : 4);
    }
    close(r);
    waitpid(pid, &st, 0);
    close(w);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "with SIGPIPE ignored, the write returns EPIPE", "status %d", st);
}

/* 9. poll and select */
static void t_poll(void) {
    struct pollfd p;
    fd_set rs;
    struct timeval zero = {0, 0};
    char buf[8];
    errno = 0;
    int r = open(F, O_RDONLY | O_NONBLOCK);
    int w = open(F, O_WRONLY | O_NONBLOCK);
    p.fd = r;
    p.events = POLLIN;
    p.revents = 0;
    errno = 0;
    CHECK(poll(&p, 1, 0) == 0, "poll: a fifo with nothing in it is not ready to read", "revents %x, %s",
          p.revents, ES());
    p.fd = w;
    p.events = POLLOUT;
    p.revents = 0;
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLOUT), "poll: the write end is ready while a reader is there",
          "revents %x", p.revents);
    errno = 0;
    CHECK(write(w, "hi", 2) == 2, "two bytes in", "%s", ES());
    p.fd = r;
    p.events = POLLIN;
    p.revents = 0;
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLIN), "poll: the read end is ready once something is in",
          "revents %x", p.revents);
    FD_ZERO(&rs);
    FD_SET(r, &rs);
    errno = 0;
    CHECK(select(r + 1, &rs, NULL, NULL, &zero) == 1, "select: the same of the read end", "%s", ES());
    errno = 0;
    CHECK(read(r, buf, 2) == 2, "the two bytes come out", "%s", ES());
    close(w);
    p.fd = r;
    p.events = POLLIN | POLLRDHUP | POLLHUP;
    p.revents = 0;
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLHUP),
          "poll: the last writer gone shows as a hangup", "revents %x", p.revents);
    close(r);
}

/* 10. let go of its name while its ends are open */
static void t_unlinked(void) {
    char buf[8];
    errno = 0;
    int r = open(F, O_RDONLY | O_NONBLOCK);
    int w = open(F, O_WRONLY | O_NONBLOCK);
    CHECK(unlink(F) == 0, "the fifo is let go of its name while both its ends are open", "%s", ES());
    errno = 0;
    CHECK(write(w, "after", 5) == 5 && read(r, buf, 5) == 5 && memcmp(buf, "after", 5) == 0,
          "and passes what is written after that", "%s", ES());
    close(r);
    close(w);
    errno = 0;
    CHECK(open(F, O_RDONLY | O_NONBLOCK) == -1 && errno == ENOENT, "with the ends closed the name is gone for good",
          "%s", ES());
    errno = 0;
    CHECK(mkfifo(F, 0600) == 0, "the name can name a new fifo", "%s", ES());
}

/* 11. as many at once as there are pipes, and the next told so */
#define MANY 40

static void t_many(void) {
    static int fds[MANY][2];
    int had = 0, refused = 0, other = 0, i;
    for (i = 0; i < MANY; i++) {
        char name[64];
        snprintf(name, sizeof(name), "/tmp/fifotest.%d", i);
        unlink(name);
        fds[i][0] = fds[i][1] = -1;
        errno = 0;
        if (mkfifo(name, 0600) != 0) {
            other++;
            continue;
        }
        fds[i][0] = open(name, O_RDONLY | O_NONBLOCK);
        if (fds[i][0] < 0) {
            if (errno == ENOSPC) {
                refused++;
            } else {
                other++;
            }
            continue;
        }
        fds[i][1] = open(name, O_WRONLY | O_NONBLOCK);
        if (fds[i][1] < 0) {
            close(fds[i][0]);
            fds[i][0] = -1;
            other++;
            continue;
        }
        had++;
    }
    CHECK(had >= 8 && refused + had == MANY && other == 0,
          "as many fifos open at once as there are pipes, and the next told so with ENOSPC",
          "%d open, %d refused, %d other", had, refused, other);
    for (i = 0; i < MANY; i++) {
        char name[64];
        snprintf(name, sizeof(name), "/tmp/fifotest.%d", i);
        if (fds[i][0] >= 0) {
            close(fds[i][0]);
        }
        if (fds[i][1] >= 0) {
            close(fds[i][1]);
        }
        unlink(name);
    }
    errno = 0;
    int r = open(F, O_RDONLY | O_NONBLOCK);
    CHECK(r >= 0, "with them all closed, a fifo opens again", "%s", ES());
    close(r);
}

/* 12. through an exec: the new program has the end, and what it writes is read */
static void t_exec(void) {
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(F, O_WRONLY);
        if (fd < 0) {
            _exit(1);
        }
        char arg[16];
        snprintf(arg, sizeof(arg), "%d", fd);
        execl(SELF, SELF, "writer", arg, (char *)NULL);
        _exit(2);
    }
    errno = 0;
    int r = open(F, O_RDONLY);
    char buf[32];
    memset(buf, 0, sizeof(buf));
    ssize_t n = r >= 0 ? read(r, buf, sizeof(buf) - 1) : -1;
    int st;
    waitpid(pid, &st, 0);
    CHECK(n == 10 && memcmp(buf, "from-exec\n", 10) == 0, "an end of a fifo is an end still in the program exec'd on it",
          "read %d, %s", (int)n, ES());
    if (r >= 0) {
        close(r);
    }
}

/* 13. on the disk: through it, and one left for the host to find */
static void t_disk(void) {
    const char *D = "/disk/fifotest.fifo";
    char buf[8];
    t_make(D);
    errno = 0;
    int r = open(D, O_RDONLY | O_NONBLOCK);
    int w = open(D, O_WRONLY | O_NONBLOCK);
    errno = 0;
    CHECK(write(w, "disk", 4) == 4 && read(r, buf, 4) == 4 && memcmp(buf, "disk", 4) == 0,
          "a fifo of the disk passes what is written through it", "%s", ES());
    close(r);
    close(w);
    errno = 0;
    CHECK(unlink(D) == 0, "the disk's fifo is let go of its name", "%s", ES());
    errno = 0;
    CHECK(mkfifo("/disk/kept.fifo", 0640) == 0, "a fifo is left on the disk for the host to find", "%s", ES());
}

static int overlap_check(int most, const char *dir) {
    /* each job's start and end: the most that ran at once is what counting
     * them at each start gives */
    static long long st[256], en[256];
    int n = 0, i, j, best = 0;
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL && n < 256) {
        size_t len = strlen(e->d_name);
        char p[256];
        FILE *f;
        if (len <= 6 || strcmp(e->d_name + len - 6, ".start") != 0) {
            continue;
        }
        size_t dlen = strlen(dir);
        if (dlen + len + 2 > sizeof(p)) {
            continue;
        }
        memcpy(p, dir, dlen);
        p[dlen] = '/';
        memcpy(p + dlen + 1, e->d_name, len + 1);
        f = fopen(p, "r");
        if (!f || fscanf(f, "%lld", &st[n]) != 1) {
            continue;
        }
        fclose(f);
        strcpy(p + strlen(p) - 6, ".end");
        f = fopen(p, "r");
        if (!f || fscanf(f, "%lld", &en[n]) != 1) {
            continue;
        }
        fclose(f);
        n++;
    }
    if (d) {
        closedir(d);
    }
    for (i = 0; i < n; i++) {
        int c = 0;
        for (j = 0; j < n; j++) {
            if (st[j] <= st[i] && en[j] > st[i]) {
                c++;
            }
        }
        if (c > best) {
            best = c;
        }
    }
    printf("[time] %d jobs of GNU make, at the most %d at once\n", n, best);
    if (n == 0) {
        bad("GNU make's job server", "no job noted its times");
        return 1;
    }
    if (best > most) {
        bad("GNU make's job server holds the jobs to the number make was given",
            "more ran at once than that");
        return 1;
    }
    if (best < 2) {
        bad("GNU make's job server lets jobs run together", "the jobs ran one at a time");
        return 1;
    }
    ok("GNU make's job server holds the jobs to the number make was given, and lets them run together");
    return 0;
}

static const struct {
    const char *name;
    void (*fn)(void);
} tests[] = {
    {"make", NULL}, {"mknod", t_mknod}, {"listing", t_listing}, {"open", t_open_waits},
    {"nonblock", t_nonblock}, {"data", t_data}, {"newpipe", t_new_pipe}, {"rdwr", t_rdwr},
    {"broken", t_broken_pipe},
    {"poll", t_poll}, {"unlinked", t_unlinked}, {"many", t_many}, {"exec", t_exec}, {"disk", t_disk},
};

int main(int argc, char **argv) {
    if (argc > 0 && argv[0][0] == '/') {
        SELF = argv[0];
    }
    if (argc >= 3 && strcmp(argv[1], "only") == 0) {
        int i, k;
        umask(0);
        unlink(F);
        unlink(F2);
        if (strcmp(argv[2], "make") != 0) {
            mkfifo(F, 0600);
        }
        for (k = 2; k < argc; k++) {
            for (i = 0; i < (int)(sizeof(tests) / sizeof(tests[0])); i++) {
                if (strcmp(argv[k], tests[i].name) == 0) {
                    if (tests[i].fn) {
                        tests[i].fn();
                    } else {
                        t_make(F);
                    }
                    break;
                }
            }
            if (i == (int)(sizeof(tests) / sizeof(tests[0]))) {
                printf("[fail] no test is named %s\n", argv[k]);
                return 2;
            }
        }
        return fails ? 1 : 0;
    }
    if (argc >= 3 && strcmp(argv[1], "writer") == 0) {
        return write(atoi(argv[2]), "from-exec\n", 10) == 10 ? 0 : 1;
    }
    if (argc >= 4 && strcmp(argv[1], "overlap") == 0) {
        char path[128];
        FILE *f;
        snprintf(path, sizeof(path), "/tmp/js/%s.start", argv[2]);
        f = fopen(path, "w");
        if (!f) {
            return 1;
        }
        fprintf(f, "%lld\n", now_us());
        fclose(f);
        msleep(atoi(argv[3]));
        snprintf(path, sizeof(path), "/tmp/js/%s.end", argv[2]);
        f = fopen(path, "w");
        if (!f) {
            return 1;
        }
        fprintf(f, "%lld\n", now_us());
        fclose(f);
        return 0;
    }
    if (argc >= 4 && strcmp(argv[1], "overlap-check") == 0) {
        return overlap_check(atoi(argv[2]), argv[3]);
    }
    if (argc == 2 && strcmp(argv[1], "pipes") == 0) {
        /* How many named pipes can be had at once: the suite asks it before
         * and after the rest of its work, as a pipe left behind, sixteen
         * pages of it, is one fewer here.  One end of each, and nothing
         * written: the pipe is had at the first end, as it goes with the last. */
        enum { MOST = 256 };
        static int fds[MOST];
        static char names[MOST][64];
        int n;
        for (n = 0; n < MOST; n++) {
            snprintf(names[n], sizeof(names[n]), "/tmp/fifotest.p%d", n);
            unlink(names[n]);
            if (mkfifo(names[n], 0600) != 0) {
                break;
            }
            fds[n] = open(names[n], O_RDONLY | O_NONBLOCK);
            if (fds[n] < 0) {
                break;
            }
        }
        printf("[pipes] %d could be opened at once\n", n);
        while (n > 0) {
            close(fds[--n]);
        }
        for (n = 0; n < MOST; n++) {
            unlink(names[n]);
        }
        return 0;
    }

    umask(0);
    unlink(F);
    unlink(F2);
    unlink("/disk/fifotest.fifo");
    unlink("/disk/kept.fifo");
    t_make(F);
    t_mknod();
    t_listing();
    t_open_waits();
    t_nonblock();
    t_data();
    t_new_pipe();
    t_rdwr();
    t_broken_pipe();
    t_poll();
    t_unlinked();
    t_many();
    t_exec();
    t_disk();
    unlink(F);
    unlink(F2);
    if (fails) {
        printf("\n[fifotest] FAIL: %d of %d checks\n", fails, passes + fails);
        return 1;
    }
    printf("\n[fifotest] PASS: %d checks\n", passes);
    return 0;
}"""

# The recipes run through dash.  Make runs a recipe itself when it has no
# shell syntax in it, and the rest through /bin/sh -c: on Malix /bin/sh is
# Malix's own shell, which takes its commands from the terminal alone and
# has no -c, so through it a recipe waits for a line on the console for
# ever.  As everywhere on Malix, a Makefile names the shell.
MAKE_SHELL = "SHELL := /disk/bin/sh\n"

# What a sub-make builds: eight jobs that each note when they start and
# when they end, in /tmp/js, each under the name of its directory.  One of
# them says too how many of make's fifos are in /tmp while make runs: the
# job server's, if make has one.  The command substitution is the shell's,
# so in a Makefile it is written $$: $(...) there is make's own.
def sub_makefile(directory: str, counts_fifos: bool = False) -> str:
    say = ""
    if counts_fifos:
        say = ('say:\n'
               '\t@echo "in /tmp while make runs: $$(/disk/bin/busybox ls /tmp | '
               '/disk/bin/busybox grep -c GMfifo) of make\'s fifos"\n')
    said = "say " if counts_fifos else ""
    return MAKE_SHELL + f"""\
N = 1 2 3 4 5 6 7 8
all: {said}$(N)
{say}$(N):
	/disk/bin/fifotest overlap {directory}$@ 200
.PHONY: all {said}$(N)
"""

# The sub-makes are not told a number of jobs: they take the job server of
# the make that started them, as make's own way of limiting the jobs over
# a whole build.
JOB_MAKEFILE = MAKE_SHELL + """\
all:
	/disk/bin/busybox rm -rf /tmp/js
	/disk/bin/busybox mkdir -p /tmp/js
	+$(MAKE) -C a --no-print-directory
	+$(MAKE) -C b --no-print-directory
	+$(MAKE) -C c --no-print-directory
	/disk/bin/fifotest overlap-check 4 /tmp/js
"""

# The shell's: dash and the busybox.
SHELL_SCRIPT = """\
#!/disk/bin/sh
BB=/disk/bin/busybox
n=0
bad=0
say() {
    if [ "$1" = 0 ]; then
        echo "[pass] $2"
    else
        echo "[fail] $2"
        bad=$((bad + 1))
    fi
    n=$((n + 1))
}
$BB mkfifo /tmp/sf
say $? "busybox mkfifo makes one in the tree in RAM"
$BB ls -l /tmp/sf > /tmp/sf.ls
read l < /tmp/sf.ls
case "$l" in
    p*) say 0 "busybox ls -l tells a pipe: $l" ;;
    *) say 1 "busybox ls -l tells a pipe: $l" ;;
esac
[ "$($BB stat -c %F /tmp/sf)" = fifo ]
say $? "busybox stat says fifo"
echo hello > /tmp/sf &
read l < /tmp/sf
[ "$l" = hello ]
say $? "a word written in the background comes out to a reader that opens after it"
wait
$BB seq 1 20000 > /tmp/sf &
[ "$($BB wc -l < /tmp/sf)" = 20000 ]
say $? "20000 lines come through it, all of them"
wait
$BB mkfifo /disk/sf
[ "$($BB stat -c %F /disk/sf)" = fifo ]
say $? "busybox mkfifo makes one on the ext2 disk, and stat says fifo of it"
echo disk > /disk/sf &
read l < /disk/sf
[ "$l" = disk ]
say $? "and a word goes through the one on the disk"
wait
$BB rm /disk/sf /tmp/sf /tmp/sf.ls
say $? "both are removed"
echo "[script] $n checks, $bad failed"
[ $bad = 0 ]
"""


def build_disk(disk_path: str, exe: str) -> None:
    """A disk with the program, the script, the project make builds, dash,
    busybox, GNU make and libc."""
    with tempfile.TemporaryDirectory(prefix="malix-fifodisk-") as root:
        for d in ("bin", "usr/bin", "lib/aarch64-linux-gnu", "fifo", "jobtest/a", "jobtest/b", "jobtest/c"):
            os.makedirs(os.path.join(root, d), exist_ok=True)
        shutil.copy2(exe, os.path.join(root, "bin/fifotest"))
        shutil.copy2("/bin/busybox", os.path.join(root, "bin/busybox"))
        shutil.copy2("/bin/dash", os.path.join(root, "bin/sh"))
        shutil.copy2("/usr/bin/make", os.path.join(root, "usr/bin/make"))
        libc = os.path.realpath("/lib/aarch64-linux-gnu/libc.so.6")
        shutil.copy2(libc, os.path.join(root, "lib/aarch64-linux-gnu/libc.so.6"))
        with open(os.path.join(root, "fifo/sh.sh"), "w") as f:
            f.write(SHELL_SCRIPT)
        os.chmod(os.path.join(root, "fifo/sh.sh"), 0o755)
        with open(os.path.join(root, "jobtest/Makefile"), "w") as f:
            f.write(JOB_MAKEFILE)
        for d in "abc":
            with open(os.path.join(root, f"jobtest/{d}/Makefile"), "w") as f:
                f.write(sub_makefile(d, counts_fifos=(d == "b")))
        # as at the epoch, as an image carries its files: make is told of a
        # file changed in the future otherwise
        for p in ("fifo/sh.sh", "jobtest/Makefile", "jobtest/a/Makefile", "jobtest/b/Makefile", "jobtest/c/Makefile"):
            os.utime(os.path.join(root, p), (0, 0))
        subprocess.run(["dd", "if=/dev/zero", f"of={disk_path}", "bs=1M",
                        f"count={DISK_MB}", "status=none"], check=True)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", root,
                        "-O", "^dir_index", "-F", "-q", disk_path], check=True)


class QemuSession:
    def __init__(self, kernel_elf: str, disk_path: str, ncpus: int = 1) -> None:
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", "256M",
            "-smp", str(ncpus),
            "-nic", "none",
            "-nographic",
            "-monitor", "none",
            *qemu_hang.gdb_args(self.gdb_port),
            "-drive", f"file={disk_path},if=none,format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
            "-kernel", kernel_elf,
        ]
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
        )
        os.close(slave_fd)
        self.transcript: list[str] = []

    def read_until(self, marker: str, timeout: float = 30.0) -> str:
        buf = ""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.0, deadline - time.monotonic())
            rlist, _, _ = select.select([self.master_fd], [], [], min(remaining, 0.2))
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 65536)
                except OSError:
                    break
                if not chunk:
                    break
                text = chunk.decode("utf-8", errors="replace")
                buf += text
                self.transcript.append(text)
                if marker in buf:
                    return buf
            elif self.proc.poll() is not None:
                break
        raise RuntimeError(qemu_hang.format_timeout(
            f"Timeout waiting for {marker!r}.\n--- Output ---\n{buf[-3000:]}",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def run(self, cmd: str, timeout: float = 30.0) -> str:
        os.write(self.master_fd, (cmd + "\n").encode())
        return self.read_until("malix:/# ", timeout=timeout)

    def poweroff(self) -> None:
        os.write(self.master_fd, b"poweroff\n")
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                return
            rlist, _, _ = select.select([self.master_fd], [], [], 0.2)
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 4096)
                    if chunk:
                        self.transcript.append(chunk.decode("utf-8", errors="replace"))
                except OSError:
                    time.sleep(0.05)
        msg = qemu_hang.format_timeout(
            "QEMU did not exit after poweroff",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        )
        self.proc.kill()
        raise RuntimeError(msg)

    def said(self) -> str:
        return "".join(self.transcript)

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        os.close(self.master_fd)


def clean(out: str) -> str:
    """the console's text without its colours and with a newline a line"""
    return re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", out).replace("\r", "\n")


def free_pages(out: str):
    m = re.search(r"Pages\(4K\):\s+\d+\s+\d+\s+(\d+)", out)
    return int(m.group(1)) if m else None


def stable_free(vm: QemuSession):
    """the free pages, of two readings of `free` in a row that agree"""
    last = None
    for _ in range(6):
        now = free_pages(vm.run("free"))
        if now is not None and now == last:
            return now
        last = now
        time.sleep(0.5)
    return last


def pipes(vm: QemuSession):
    """how many named pipes can be had at once, as the program counts them"""
    out = clean(vm.run("/disk/bin/fifotest pipes", timeout=60.0))
    m = re.search(r"\[pipes\] (\d+) could be opened at once", out)
    return int(m.group(1)) if m else None


def run_all(vm: QemuSession, check, n: int, had=None) -> None:
    """the script, the program and GNU make: once each, the pass N.  From the
    second pass on HAD is how many pipes could be had before it, and the
    same number must be had after each part."""
    out = clean(vm.run("/disk/fifo/sh.sh", timeout=120.0))
    lines = [s.strip() for s in out.splitlines()]
    said = [s for s in lines if s.startswith("[pass] ") or s.startswith("[fail] ")]
    for s in said:
        print(("  " if s.startswith("[pass] ") else "") + s[:400], flush=True)
    passes = sum(s.startswith("[pass] ") for s in said)
    fails = sum(s.startswith("[fail] ") for s in said)
    check(f"[script] {SCRIPT_PASSES} checks, 0 failed" in lines and passes == SCRIPT_PASSES and fails == 0,
          f"pass {n}, the shell: mkfifo, ls -l, stat, a word and 20000 lines through one, and one on the disk",
          f"{passes} lines said pass and {fails} said fail")
    if had is not None:
        now = pipes(vm)
        check(now == had, f"pass {n}, as many pipes can be had after the script as before it ({had})",
              f"{now} could be opened" if now != had else "")

    t0 = time.monotonic()
    out = clean(vm.run("/disk/bin/fifotest", timeout=600.0))
    guest_seconds = time.monotonic() - t0
    said = [s.strip() for s in out.splitlines()]
    passes = sum(s.startswith("[pass] ") for s in said)
    fails = sum(s.startswith("[fail] ") for s in said)
    for s in said:
        if s.startswith("[pass] ") or s.startswith("[fail] "):
            print(("  " if s.startswith("[pass] ") else "") + s[:400], flush=True)
    check(f"[fifotest] PASS: {PROGRAM_PASSES} checks" in out and passes == PROGRAM_PASSES and fails == 0,
          f"pass {n}, the program: every one of its checks of a fifo holds",
          f"{passes} lines said pass and {fails} said fail; "
          f"the program says pass {PROGRAM_PASSES} times when all of it holds")
    print(f"[time] the program took {guest_seconds:.1f} s in the guest")
    if had is not None:
        now = pipes(vm)
        check(now == had, f"pass {n}, as many pipes can be had after the program as before it ({had})",
              f"{now} could be opened" if now != had else "")

    started = time.monotonic()
    out = clean(vm.run("/disk/usr/bin/make -C /disk/jobtest --no-print-directory -j4", timeout=300.0))
    for s in (s.strip() for s in out.splitlines()):
        if s and "make -C /disk/jobtest" not in s:
            print("  " + s[:300], flush=True)
    print(f"[time] GNU make's build of {JOBS} jobs took {time.monotonic() - started:.1f} s in the guest")
    most = re.search(r"at the most (\d+) at once", out)
    fifos = re.search(r"in /tmp while make runs: (\d+) of make's fifos", out)
    check(most is not None and int(most.group(1)) <= MAKE_JOBS and "more ran at once" not in out,
          f"pass {n}, GNU make -j4 builds the project with at most {MAKE_JOBS} of its {JOBS} jobs at once",
          f"at the most {most.group(1) if most else '?'} at once")
    check(f"[time] {JOBS} jobs" in out and "one at a time" not in out,
          f"pass {n}, and lets its jobs run together through its job server")
    check(fifos is not None and int(fifos.group(1)) >= 1,
          f"pass {n}, make's job server is a fifo in /tmp while make runs", out[-1500:])
    check("mkfifo" not in out, f"pass {n}, make says nothing of a fifo it could not make", out[-1500:])
    out = vm.run("/disk/bin/busybox ls /tmp | /disk/bin/busybox grep -c GMfifo", timeout=30.0)
    check(re.search(r"^0\s*$", clean(out), re.M) is not None,
          f"pass {n}, and the fifo is gone from /tmp when make has ended", out[-800:])
    if had is not None:
        now = pipes(vm)
        check(now == had, f"pass {n}, as many pipes can be had after make's build as before it ({had})",
              f"{now} could be opened" if now != had else "")


def debugfs(img: str, cmd: str) -> str:
    r = subprocess.run(["debugfs", "-R", cmd, img], capture_output=True, text=True, timeout=300)
    return r.stdout + r.stderr


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("kernel_elf")
    ap.add_argument("--cpus", type=int, default=None,
                    help="guest CPUs (default: MALIX_CPUS, or 4)")
    args = ap.parse_args()
    kernel_elf = os.path.abspath(args.kernel_elf)
    if dt.compiler() is None:
        print("test-fifo: the build container has no native gcc/libc6-dev "
              "(cross-architecture container); nothing to test")
        return 0
    cpus = args.cpus or qemu_hang.default_cpus(4)

    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message + ("" if cond else "  " + str(detail)[-1500:]),
              flush=True)
        if not cond:
            failures += 1

    workdir = tempfile.mkdtemp(prefix="malix-test-fifo-")
    try:
        src = os.path.join(workdir, "fifotest.c")
        exe = os.path.join(workdir, "fifotest")
        disk = os.path.join(workdir, "fifo.img")
        with open(src, "w") as f:
            f.write(FIFOTEST_C)
        code, out, err = dt.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", src, "-o", exe])
        assert code == 0, f"failed to compile fifotest:\n{out}{err}"
        build_disk(disk, exe)

        vm = QemuSession(kernel_elf, disk, ncpus=cpus)
        try:
            boot = vm.read_until("malix:/# ", timeout=30.0)
            assert "[ext2]" in boot, boot
            if cpus > 1:
                assert f"[smp]  {cpus} CPUs online" in boot, f"not {cpus} CPUs online:\n{boot[-1500:]}"
            print(f"[pass] boot with the fifo disk, {cpus} CPUs")
            print("[time] the first pass: what the work needs of the kernel's caches is taken here")
            run_all(vm, check, 1)
            free_first = stable_free(vm)
            had = pipes(vm)
            check(had is not None and had >= 1, f"pipes can be had after the first pass ({had} at once)",
                  "the program said nothing of how many")
            run_all(vm, check, 2, had)
            free_second = stable_free(vm)
            print(f"  the free pages: {free_first} after the first pass, {free_second} after the second")

            vm.poweroff()
            log = vm.said()
            assert "unhandled syscall" not in log, (
                "unhandled Linux syscall:\n" + "\n".join(l for l in log.splitlines() if "unhandled syscall" in l)[-2000:])
            assert "PANIC" not in log, log[-2000:]
            print("[pass] clean poweroff with no unhandled syscalls")
        finally:
            vm.close()

        st = debugfs(disk, "stat /kept.fifo")
        check("fifo" in st.lower(), "debugfs says the fifo left on the disk is a fifo", st[-800:])
        r = subprocess.run(["e2fsck", "-fn", disk], capture_output=True, text=True, timeout=300)
        check(r.returncode == 0, f"e2fsck -fn of the disk after all of it (exit {r.returncode})",
              (r.stdout + r.stderr)[-1500:])
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"test-fifo: {failures} check(s) failed")
    else:
        print("test-fifo: all checks passed!")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
