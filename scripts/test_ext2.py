#!/usr/bin/env python3
"""End-to-end persistence, ELF-from-ext2, indirect-block, and e2fsck test for Malix."""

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

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import debian_toolchain as dt  # noqa: E402
import qemu_hang  # noqa: E402

# A hole beyond a file's twelfth block, written while its page is mapped.
# Built by gcc, one piece (no C library to put on the disk), put at
# /disk/holeblock, and run on four CPUs in Boot 2.
HOLEBLOCK_C = r"""
/* A hole beyond a file's twelfth block, written while its page is mapped.
 *
 * The block the write is given goes into the file's indirect block, which
 * reaches the disk at once; until the page is written back, the disk holds
 * in the block what an earlier file left there.  A mapping that takes the
 * page in between read the whole page as that file's bytes.  It reads zeros
 * (the hole, the write not in yet) or the write.
 *
 * Three processes.  The writer makes the file again each round (a hole at
 * its twentieth page, beyond the twelfth), lets a file of 0xEE go (the
 * hole's write is given one of its blocks), tells the mapper, and a random
 * while under a millisecond later writes the hole with the round's byte.
 * The mapper maps the file and, from the word that tells it, reads the
 * hole's page.  The third reads a file in RAM again and again: the page
 * cache's lock is busy whenever two files are read at once, and the writer
 * waits for it between the block's giving and the page's reading, which is
 * when the mapper gets in. */
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096
#define HOLE "/disk/holeblock_hole.tmp"
#define MARK "/disk/holeblock_mark.tmp"
#define FLAG "/tmp/holeblock.flag"
#define HAMMER "/tmp/holeblock.hammer"
#define HOLE_PG 20
#define NPAGES 26
#define MARK_PAGES 4
#define ROUNDS 150

static uint8_t page[PAGE];

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static sigjmp_buf gone;
static void on_gone(int sig) {
    (void)sig;
    siglongjmp(gone, 1);
}

/* One page, all one byte, at OFF; the file new when TRUNC says so */
static int put(const char *path, int off, int trunc) {
    int fd = open(path, O_WRONLY | O_CREAT | (trunc ? O_TRUNC : 0), 0644);
    if (fd < 0) {
        return -1;
    }
    ssize_t w = pwrite(fd, page, PAGE, off);
    close(fd);
    return w == PAGE ? 0 : -1;
}

/* Up to a minute for a word to hold WANT: 0 when it never does.  (It was
 * five seconds: on a host under a load of 80 the other process had not made
 * its forty files in that time, and the holder gave up on it.) */
static int wait_word(volatile uint64_t *f, uint64_t want) {
    double until = now_us() + 60e6;
    while (*f != want) {
        if (now_us() > until) {
            return 0;
        }
    }
    return 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int bad = 0;
    const char *why = "";

    int sfd = open(FLAG, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (sfd < 0 || write(sfd, page, PAGE) != PAGE) {
        printf("[holeblock] FAIL: no %s: %s\n", FLAG, strerror(errno));
        return 1;
    }
    /* words: 0 the file is made, 1 the mapper has it mapped, 2 now, 3 the
     * mapper is past the round, 4 the looks that read another's bytes, 5 the
     * looks, 6 the first such byte */
    volatile uint64_t *w = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (w == MAP_FAILED) {
        printf("[holeblock] FAIL: no shared %s: %s\n", FLAG, strerror(errno));
        return 1;
    }

    int hfd = open(HAMMER, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    memset(page, 0x5C, PAGE);
    for (int i = 0; i < 1024 && hfd >= 0; i++) {
        if (write(hfd, page, PAGE) != PAGE) {
            hfd = -1;
        }
    }
    if (hfd >= 0) {
        close(hfd);
    }
    pid_t hammer = hfd >= 0 ? fork() : -1;
    if (hammer == 0) {
        /* a file in RAM of 1024 pages, read again from its first byte
         * whenever its last is read */
        for (;;) {
            int fd = open(HAMMER, O_RDONLY);
            if (fd < 0) {
                _exit(3);
            }
            while (read(fd, page, PAGE) == PAGE) {
            }
            close(fd);
        }
    }

    pid_t mapper = fork();
    if (mapper == 0) {
        signal(SIGBUS, on_gone);
        signal(SIGSEGV, on_gone);
        for (int r = 0; r < ROUNDS; r++) {
            if (!wait_word(&w[0], (uint64_t)r + 1U)) {
                _exit(2);
            }
            int fd = open(HOLE, O_RDONLY);
            uint8_t *m = fd < 0 ? MAP_FAILED
                                : mmap(NULL, NPAGES * PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
            if (m == MAP_FAILED) {
                _exit(3);
            }
            w[1] = (uint64_t)r + 1U;
            if (!wait_word(&w[2], (uint64_t)r + 1U)) {
                _exit(4);
            }
            const uint8_t *p = m + HOLE_PG * PAGE;
            volatile uint8_t want = (uint8_t)(0x21 + r % 200);
            volatile uint8_t first = 0;
            if (sigsetjmp(gone, 1) == 0) {
                for (int i = 0; i < PAGE; i++) {
                    if (p[i] != 0 && p[i] != want && first == 0) {
                        first = p[i];
                    }
                }
                w[5]++;
                if (first != 0) {
                    w[4]++;
                    if (w[6] == 0) {
                        w[6] = first;
                    }
                }
            }
            munmap(m, NPAGES * PAGE);
            close(fd);
            w[3] = (uint64_t)r + 1U;
        }
        _exit(0);
    }

    unsigned rng = 4242u;
    for (int r = 0; r < ROUNDS && bad == 0; r++) {
        if (r > 0 && !wait_word(&w[3], (uint64_t)r)) {
            bad = 1;
            why = "the mapper stopped answering";
            break;
        }
        /* the file again, whole: its blocks go and the cache with them; the
         * page at the thirteenth makes the file's indirect block, and the
         * one at the twenty-fifth its length past the hole */
        memset(page, 0xA7, PAGE);
        if (put(HOLE, 0, 1) != 0 || put(HOLE, 13 * PAGE, 0) != 0 ||
            put(HOLE, 25 * PAGE, 0) != 0) {
            bad = 1;
            why = "the file with the hole was not made";
            break;
        }
        /* the marker goes to the disk, and its blocks go: they hold 0xEE */
        int fd = open(MARK, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        memset(page, 0xEE, PAGE);
        for (int i = 0; i < MARK_PAGES && bad == 0; i++) {
            if (fd < 0 || write(fd, page, PAGE) != PAGE) {
                bad = 1;
                why = "the marker was not written";
            }
        }
        close(fd);
        fd = open(MARK, O_WRONLY | O_TRUNC);
        close(fd);
        if (bad) {
            break;
        }

        fd = open(HOLE, O_WRONLY);
        memset(page, (uint8_t)(0x21 + r % 200), PAGE);
        if (fd < 0 || lseek(fd, HOLE_PG * PAGE, SEEK_SET) != HOLE_PG * PAGE) {
            bad = 1;
            why = "the hole's file would not open";
            break;
        }
        w[0] = (uint64_t)r + 1U;
        if (!wait_word(&w[1], (uint64_t)r + 1U)) {
            bad = 1;
            why = "the mapper did not map the file";
            break;
        }
        rng = rng * 1103515245u + 12345u;
        double wait_us = (double)(rng >> 8 & 0xFFFF) / 65536.0 * 900.0;
        w[2] = (uint64_t)r + 1U;
        double until = now_us() + wait_us;
        while (now_us() < until) {
        }
        if (write(fd, page, PAGE) != PAGE) {
            bad = 1;
            why = "the hole was not written";
            break;
        }
        close(fd);
    }
    if (hammer > 0) {
        kill(hammer, SIGKILL);
        int st = -1;
        waitpid(hammer, &st, 0);
    }
    int st = -1;
    waitpid(mapper, &st, 0);
    unlink(HOLE);
    unlink(MARK);
    unlink(FLAG);
    unlink(HAMMER);
    if (bad || st != 0) {
        printf("[holeblock] FAIL: %s (the mapper's %d)\n",
               bad ? why : "the mapper did not end well", st);
        return 1;
    }
    if (w[4] != 0) {
        printf("[holeblock] FAIL: %lu of %lu looks at the hole's page read bytes that are not the hole's and not the write's, the first 0x%02x\n",
               (unsigned long)w[4], (unsigned long)w[5], (unsigned)w[6]);
        return 1;
    }
    printf("[holeblock] PASS: %lu looks at the hole's page, none read an earlier file's bytes\n",
           (unsigned long)w[5]);
    return 0;
}
"""




# rename(2) on a filesystem on a disk: the cases, each leaving what it
# should.  A directory is read from the disk each time it is listed (the
# page cache keeps files, not directories), and e2fsck reads the disk after.
RENAME_C = r"""
/* rename(2) on a filesystem on a disk. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define D "/disk/rn"

static uint8_t buf[4096];
static int fails, cases;

static int put(const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return -1;
    }
    ssize_t w = write(fd, text, strlen(text));
    close(fd);
    return w == (ssize_t)strlen(text) ? 0 : -1;
}

static int holds(const char *path, const char *text) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    return n == (ssize_t)strlen(text) && memcmp(buf, text, (size_t)n) == 0;
}

static int gone(const char *path) {
    struct stat st;
    return stat(path, &st) != 0 && errno == ENOENT;
}

static int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int listed(const char *dir, const char *name) {
    DIR *d = opendir(dir);
    if (!d) {
        return 0;
    }
    int found = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, name) == 0) {
            found = 1;
        }
    }
    closedir(d);
    return found;
}

static int same_inode(const char *a, const char *b) {
    struct stat sa, sb;
    return stat(a, &sa) == 0 && stat(b, &sb) == 0 &&
           sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

static int ok(const char *what, int cond) {
    cases++;
    if (!cond) {
        printf("[rename] FAIL: %s\n", what);
        fails++;
    }
    return cond;
}

/* The rename must fail with ERR, and says what it did when it did not */
static int refuses(const char *old, const char *new, int err) {
    if (rename(old, new) == 0) {
        printf("[rename] FAIL: rename %s to %s worked, and %s was expected\n",
               old, new, strerror(err));
        cases++;
        fails++;
        return 0;
    }
    if (errno != err) {
        printf("[rename] FAIL: rename %s to %s: %s was expected, and it says %s\n",
               old, new, strerror(err), strerror(errno));
        cases++;
        fails++;
        return 0;
    }
    cases++;
    return 1;
}

/* What an earlier run may have left, from the leaves in */
static void clean_up(void) {
    static const char *const files[] = {
        D "/a", D "/b", D "/b2", D "/b3", D "/q", D "/x/c", D "/x/f", D "/y/d", D "/y/e",
        D "/y/g", D "/y/moved", D "/y/h/child", D "/empty/child", D "/empty/sub/in",
        D "/full/k", D "/w/in/here", D "/v/in/here", D "/v/up",
    };
    static const char *const dirs[] = {
        D "/empty/sub", D "/empty/child", D "/empty/inside", D "/empty", D "/full", D "/y/h",
        D "/y",
        D "/v/in", D "/v", D "/w/in", D "/w", D "/x", D,
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        unlink(files[i]);
    }
    for (int i = 39; i >= 0; i--) {
        char n1[64], n2[64];
        snprintf(n1, sizeof(n1), D "/x/f%02d-long-name-%d", i, i);
        snprintf(n2, sizeof(n2), D "/y/g%d", i);
        unlink(n1);
        unlink(n2);
    }
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        rmdir(dirs[i]);
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    clean_up();

    ok("mkdir " D, mkdir(D, 0755) == 0);
    ok("mkdir " D "/x", mkdir(D "/x", 0755) == 0);
    ok("mkdir " D "/y", mkdir(D "/y", 0755) == 0);

    /* a new name in its directory */
    ok("a file is written", put(D "/a", "alpha") == 0);
    ok("rename a to b", rename(D "/a", D "/b") == 0);
    ok("b holds a's bytes", holds(D "/b", "alpha"));
    ok("a is gone", gone(D "/a"));
    ok("the directory lists b and not a", listed(D, "b") && !listed(D, "a"));

    /* into another directory */
    ok("x/c is written", put(D "/x/c", "charlie") == 0);
    ok("rename x/c to y/d", rename(D "/x/c", D "/y/d") == 0);
    ok("y/d holds c's bytes", holds(D "/y/d", "charlie"));
    ok("x/c is gone", gone(D "/x/c"));

    /* over a file */
    ok("y/e is written", put(D "/y/e", "echo-old") == 0);
    ok("rename y/d over y/e", rename(D "/y/d", D "/y/e") == 0);
    ok("y/e holds d's bytes", holds(D "/y/e", "charlie"));
    ok("y/d is gone", gone(D "/y/d"));
    ok("rename y/e over y/e is nothing to do", rename(D "/y/e", D "/y/e") == 0);
    ok("y/e still holds its bytes", holds(D "/y/e", "charlie"));

    /* an open descriptor follows the file */
    int fd = open(D "/y/e", O_RDONLY);
    ok("rename y/e to y/moved", rename(D "/y/e", D "/y/moved") == 0);
    ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf)) : -1;
    ok("the open descriptor reads the file under its new name",
       n == 7 && memcmp(buf, "charlie", 7) == 0);
    close(fd);

    /* renameat with a directory for each name */
    int fx = open(D "/x", O_RDONLY | O_DIRECTORY);
    int fy = open(D "/y", O_RDONLY | O_DIRECTORY);
    ok("x/f is written", put(D "/x/f", "foxtrot") == 0);
    ok("renameat(x, f, y, g)", fx >= 0 && fy >= 0 && renameat(fx, "f", fy, "g") == 0);
    ok("y/g holds f's bytes", holds(D "/y/g", "foxtrot"));
    ok("x/f is gone", gone(D "/x/f"));
    ok("x does not list f", !listed(D "/x", "f"));
    close(fx);
    close(fy);

    /* what may not go over what */
    ok("mkdir y/h", mkdir(D "/y/h", 0755) == 0);
    refuses(D "/y/g", D "/y/h", EISDIR);
    refuses(D "/y/h", D "/y/g", ENOTDIR);
    ok("both are as they were", holds(D "/y/g", "foxtrot") && is_dir(D "/y/h"));

    /* a directory with a child, over an empty one, under another parent */
    ok("y/h/child is written", put(D "/y/h/child", "kid") == 0);
    ok("mkdir empty", mkdir(D "/empty", 0755) == 0);
    ok("rename y/h over empty", rename(D "/y/h", D "/empty") == 0);
    ok("empty/child holds its bytes", holds(D "/empty/child", "kid"));
    ok("y/h is gone", gone(D "/y/h"));
    ok("y does not list h", !listed(D "/y", "h"));
    ok(".. of empty is " D, same_inode(D "/empty/..", D));
    ok("empty lists child", listed(D "/empty", "child"));

    /* a directory with a child is not gone under another */
    ok("mkdir full", mkdir(D "/full", 0755) == 0);
    ok("full/k is written", put(D "/full/k", "kilo") == 0);
    refuses(D "/empty", D "/full", ENOTEMPTY);
    ok("both are as they were", holds(D "/full/k", "kilo") && holds(D "/empty/child", "kid"));

    /* not under itself */
    ok("mkdir empty/sub", mkdir(D "/empty/sub", 0755) == 0);
    refuses(D "/empty", D "/empty/inside", EINVAL);
    refuses(D "/empty", D "/empty/sub/in", EINVAL);
    ok("empty is still where it was", holds(D "/empty/child", "kid"));

    /* names that are not there, and another filesystem */
    refuses(D "/nope", D "/q", ENOENT);
    refuses(D "/b", D "/nodir/q", ENOENT);
    refuses(D "/b", "/tmp/rn_t", EXDEV);
    ok("b is still where it was", holds(D "/b", "alpha"));

    /* onto one name again and again: the one under it goes each time */
    ok("b2 is written", put(D "/b2", "second") == 0);
    ok("rename b2 over b", rename(D "/b2", D "/b") == 0);
    ok("b holds b2's bytes", holds(D "/b", "second"));
    ok("b3 is written", put(D "/b3", "third") == 0);
    ok("rename b3 over b", rename(D "/b3", D "/b") == 0);
    ok("b holds b3's bytes", holds(D "/b", "third"));

    /* forty names out of one directory into another, and back under others */
    int moved = 1, back = 1;
    for (int i = 0; i < 40; i++) {
        char n1[64], n2[64], n3[64], text[32];
        snprintf(n1, sizeof(n1), D "/x/f%02d-long-name-%d", i, i);
        snprintf(n2, sizeof(n2), D "/y/g%d", i);
        snprintf(n3, sizeof(n3), D "/x/back-%d", i);
        snprintf(text, sizeof(text), "data-%d", i);
        if (put(n1, text) != 0 || rename(n1, n2) != 0 || !holds(n2, text) || !gone(n1)) {
            moved = 0;
        }
        if (rename(n2, n3) != 0 || !holds(n3, text) || !gone(n2)) {
            back = 0;
        }
        unlink(n3);
    }
    ok("forty names moved into another directory", moved);
    ok("and back under other names", back);
    ok("x lists none of them", !listed(D "/x", "f00-long-name-0") && !listed(D "/x", "back-39"));
    ok("y lists none of them", !listed(D "/y", "g0") && !listed(D "/y", "g39"));

    /* a working directory that is renamed: the kernel's inode of it, made
     * when it was looked up, is given the new name */
    ok("mkdir w", mkdir(D "/w", 0755) == 0);
    ok("mkdir w/in", mkdir(D "/w/in", 0755) == 0);
    ok("chdir to w/in", chdir(D "/w/in") == 0);
    ok("rename w to v", rename(D "/w", D "/v") == 0);
    ok("a relative name works from the renamed directory",
       put("here", "relative") == 0 && holds(D "/v/in/here", "relative"));
    char cwd[128];
    ok("the kernel says the new path of it",
       getcwd(cwd, sizeof(cwd)) == cwd && strcmp(cwd, D "/v/in") == 0);
    ok(".. is the renamed directory", same_inode("..", D "/v"));
    ok("a file is made in .. by a relative name",
       put("../up", "upper") == 0 && holds(D "/v/up", "upper"));
    ok("back to /", chdir("/") == 0);

    clean_up();
    ok("everything is gone", gone(D "/b") && gone(D));
    if (fails == 0) {
        printf("[rename] PASS: %d cases\n", cases);
        return 0;
    }
    printf("[rename] FAIL: %d of %d cases\n", fails, cases);
    return 1;
}
"""


# Appending to one file of a disk's filesystem from descriptors that were
# opened before the file grew or was cut.  Built by gcc, one piece, put at
# /disk/appendtest, and run on four CPUs in Boot 2.
APPEND_C = r"""
/* Appending to one file of a disk's filesystem.
 *
 * The kernel makes an inode for a file on a disk at each lookup, and the
 * inode keeps the size of then.  An append went on from the size its own
 * descriptor's inode remembered.  Three processes that had opened the file
 * before any wrote each wrote over the others' records; an append after
 * another descriptor's write landed at the old end; and one after another
 * descriptor cut the file left a hole as long as the file had been.
 *
 * Three processes open the file, each for appending, and at a word each
 * writes its records, one record in a write. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define D "/disk/ap"
#define LOG D "/log"
#define LOG2 D "/log2"
#define LOG3 D "/log3"
#define FLAG "/tmp/appendtest.flag"
#define REC 64
#define NPROC 3
#define NREC 200
#define TOTAL (NPROC * NREC * REC)

static uint8_t buf[TOTAL];
static int fails, cases;

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

/* Up to a minute for a word to hold WANT: 0 when it never does.  (It was
 * five seconds: on a host under a load of 80 the other process had not made
 * its forty files in that time, and the holder gave up on it.) */
static int wait_word(volatile uint64_t *f, uint64_t want) {
    double until = now_us() + 60e6;
    while (*f != want) {
        if (now_us() > until) {
            return 0;
        }
    }
    return 1;
}

static int ok(const char *what, int cond) {
    cases++;
    if (!cond) {
        printf("[append] FAIL: %s\n", what);
        fails++;
    }
    return cond;
}

/* The record SEQ of process WHO: its name in the first nine bytes, and a
 * byte for every place after it from all three */
static void make_rec(uint8_t *r, int who, int seq) {
    r[0] = (uint8_t)('0' + who);
    r[1] = ',';
    for (int k = 7; k >= 2; k--) {
        r[k] = (uint8_t)('0' + seq % 10);
        seq /= 10;
    }
    r[8] = ',';
    for (int k = 9; k < REC; k++) {
        r[k] = (uint8_t)('a' + (who * 7 + seq * 13 + k) % 26);
    }
}

/* Whether the record at R is whole and names one that was written: its
 * process and number in WHO and SEQ */
static int parse_rec(const uint8_t *r, int *who, int *seq) {
    if (r[0] < '0' || r[0] >= '0' + NPROC || r[1] != ',' || r[8] != ',') {
        return 0;
    }
    for (int k = 2; k < 8; k++) {
        if (r[k] < '0' || r[k] > '9') {
            return 0;
        }
    }
    *who = r[0] - '0';
    *seq = atoi((const char *)r + 2);
    if (*seq >= NREC) {
        return 0;
    }
    uint8_t want[REC];
    make_rec(want, *who, *seq);
    return memcmp(want, r, REC) == 0;
}

/* The whole of a file into buf: its bytes, or -1 */
static ssize_t take(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    ssize_t n = 0;
    while (n < (ssize_t)sizeof(buf)) {
        ssize_t got = read(fd, buf + n, sizeof(buf) - (size_t)n);
        if (got <= 0) {
            break;
        }
        n += got;
    }
    close(fd);
    return n;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    unlink(LOG);
    unlink(LOG2);
    unlink(LOG3);
    mkdir(D, 0755);

    int sfd = open(FLAG, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (sfd < 0 || write(sfd, buf, 4096) != 4096) {
        printf("[append] FAIL: no %s: %s\n", FLAG, strerror(errno));
        return 1;
    }
    /* words: 0 go, 1 to 3 the process has its descriptor */
    volatile uint64_t *w = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (w == MAP_FAILED) {
        printf("[append] FAIL: no shared %s: %s\n", FLAG, strerror(errno));
        return 1;
    }
    int fd = open(LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    close(fd);

    /* three processes, each with its descriptor before any writes */
    pid_t pid[NPROC];
    for (int who = 0; who < NPROC; who++) {
        pid[who] = fork();
        if (pid[who] != 0) {
            continue;
        }
        int fd = open(LOG, O_WRONLY | O_APPEND);
        if (fd < 0) {
            _exit(2);
        }
        w[1 + who] = 1;
        if (!wait_word(&w[0], 1)) {
            _exit(2);
        }
        uint8_t rec[REC];
        for (int seq = 0; seq < NREC; seq++) {
            make_rec(rec, who, seq);
            if (write(fd, rec, REC) != REC) {
                _exit(3);
            }
        }
        _exit(0);
    }
    int opened = 1;
    for (int who = 0; who < NPROC; who++) {
        if (pid[who] <= 0 || !wait_word(&w[1 + who], 1)) {
            opened = 0;
        }
    }
    w[0] = 1;
    int ended = 1;
    for (int who = 0; who < NPROC; who++) {
        int st = -1;
        if (pid[who] <= 0 || waitpid(pid[who], &st, 0) != pid[who] ||
            !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            ended = 0;
        }
    }

    ssize_t n = take(LOG);
    struct stat st;
    if (n != TOTAL) {
        printf("[append] the file holds %zd bytes, not %d\n", n, TOTAL);
    }
    ok("each of the three processes wrote its 200 records", opened && ended);
    ok("the file is 600 records, 38400 bytes", n == TOTAL);
    ok("stat says the same", stat(LOG, &st) == 0 && st.st_size == (off_t)TOTAL);
    static int seen[NPROC][NREC];
    int torn = 0;
    if (n >= 0) {
        for (ssize_t off = 0; off + REC <= n; off += REC) {
            int who = 0, seq = 0;
            if (parse_rec(buf + off, &who, &seq)) {
                seen[who][seq]++;
            } else {
                torn++;
            }
        }
    }
    int once = 0, missing = 0, again = 0;
    for (int who = 0; who < NPROC; who++) {
        for (int seq = 0; seq < NREC; seq++) {
            if (seen[who][seq] == 1) {
                once++;
            } else if (seen[who][seq] == 0) {
                missing++;
            } else {
                again++;
            }
        }
    }
    if (torn || missing || again) {
        printf("[append] %d records are torn, %d of the 600 are not there and %d are there twice\n",
               torn, missing, again);
    }
    ok("no record is torn or half another's", torn == 0);
    ok("each of the 600 records is in the file once", missing == 0 && again == 0 && once == NPROC * NREC);

    /* an append after another descriptor's write, both of one process */
    fd = open(LOG2, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    close(fd);
    int fa = open(LOG2, O_WRONLY | O_APPEND);
    int fw = open(LOG2, O_WRONLY);
    uint8_t rec[REC];
    make_rec(rec, 0, 0);
    memset(buf, 'W', 100);
    ok("100 bytes are written through one descriptor", fw >= 0 && write(fw, buf, 100) == 100);
    ok("a record is appended through the other, opened before", fa >= 0 && write(fa, rec, REC) == REC);
    close(fa);
    close(fw);
    n = take(LOG2);
    if (n != 100 + REC) {
        printf("[append] the file holds %zd bytes, not %d\n", n, 100 + REC);
    }
    int kept = n == 100 + REC;
    for (int k = 0; k < 100 && kept; k++) {
        kept = buf[k] == 'W';
    }
    ok("the file is 164 bytes: the append is after the write", n == 100 + REC);
    ok("the write's 100 bytes are as they were written", kept);
    ok("the record is the last 64 bytes", n == 100 + REC && memcmp(buf + 100, rec, REC) == 0);

    /* an append after another descriptor cut the file */
    fd = open(LOG3, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    memset(buf, 'X', 4096);
    int made = fd >= 0 && write(fd, buf, 4096) == 4096;
    close(fd);
    fa = open(LOG3, O_WRONLY | O_APPEND);
    fw = open(LOG3, O_WRONLY | O_TRUNC);
    close(fw);
    ok("a file of 4096 bytes is cut by another descriptor", made && fa >= 0 && fw >= 0);
    ok("a record is appended", write(fa, rec, REC) == REC);
    close(fa);
    n = take(LOG3);
    if (n != REC) {
        printf("[append] the file holds %zd bytes, not %d\n", n, REC);
    }
    ok("the file is the record's 64 bytes, with no hole of the old length", n == REC);
    ok("the record is all of it", n == REC && memcmp(buf, rec, REC) == 0);

    unlink(LOG);
    unlink(LOG2);
    unlink(LOG3);
    unlink(FLAG);
    rmdir(D);
    if (fails) {
        printf("[append] FAIL: %d of %d cases\n", fails, cases);
        return 1;
    }
    printf("[append] PASS: %d cases\n", cases);
    return 0;
}
"""



# A file let go of its name while a process holds it: unlinked, and renamed
# over.  Built by gcc, one piece, put at /disk/heldtest; run in Boot 2, and
# with "keep" in Boot 3, where the machine stops with such a file held.
HELD_C = r"""
/* A file of a disk's filesystem let go of its name while a process holds
 * it.  An unlink, and a rename over a file, let the inode go at once: its
 * blocks, its number and its pages.  A descriptor still open read a file
 * that was no longer there, and a write through it went into the file that
 * was given the number next.
 *
 * A process holds a file open and maps another.  Meanwhile the first is
 * unlinked and forty files are made, and a third file is renamed over the
 * other's name.  With "keep" a process holds a deleted file, and has a
 * working directory that was removed, for good. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define D "/disk/held"
#define FILE D "/file"
#define OTHER D "/other"
#define OTHER2 D "/other2"
#define GONE D "/gone"
#define FLAG "/tmp/heldtest.flag"
#define PAGE 4096
#define NFILE 16
#define NOTHER 8
#define NNEW 40
#define MAGIC 0x48454C44U /* HELD */

static uint8_t page[PAGE];
static int fails, cases;

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

/* Up to a minute for a word to hold WANT: 0 when it never does.  (It was
 * five seconds: on a host under a load of 80 the other process had not made
 * its forty files in that time, and the holder gave up on it.) */
static int wait_word(volatile uint64_t *f, uint64_t want) {
    double until = now_us() + 60e6;
    while (*f != want) {
        if (now_us() > until) {
            return 0;
        }
    }
    return 1;
}

static int ok(const char *what, int cond) {
    cases++;
    if (!cond) {
        printf("[held] FAIL: %s\n", what);
        fails++;
    }
    return cond;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* Page P of the file F, written the VTH time: its three numbers in the first
 * sixteen bytes, and a byte for every place after them from all four */
static void make_page(uint8_t *pg, int f, int p, int v) {
    put32(pg, MAGIC);
    put32(pg + 4, (uint32_t)f);
    put32(pg + 8, (uint32_t)p);
    put32(pg + 12, (uint32_t)v);
    for (int k = 16; k < PAGE; k++) {
        pg[k] = (uint8_t)('A' + (f * 5 + p * 7 + v + k) % 26);
    }
}

static int page_ok(const uint8_t *pg, int f, int p, int v) {
    uint8_t want[PAGE];
    make_page(want, f, p, v);
    return memcmp(pg, want, PAGE) == 0;
}

/* A file of N pages, written the VTH time */
static int make_file(const char *path, int f, int n, int v) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return -1;
    }
    for (int p = 0; p < n; p++) {
        make_page(page, f, p, v);
        if (write(fd, page, PAGE) != PAGE) {
            close(fd);
            return -1;
        }
    }
    close(fd);
    return 0;
}

/* How many of a file's N pages are not the VTH time's pages; -1 when it
 * is not there */
static int not_whole(const char *path, int f, int n, int v) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    int bad = 0;
    for (int p = 0; p < n; p++) {
        if (pread(fd, page, PAGE, (off_t)p * PAGE) != PAGE || !page_ok(page, f, p, v)) {
            bad++;
        }
    }
    close(fd);
    return bad;
}

/* Page P of the open file into PG: whether a whole page came */
static int take(int fd, int p, uint8_t *pg) {
    return pread(fd, pg, PAGE, (off_t)p * PAGE) == PAGE;
}

static int gone(const char *path) {
    struct stat st;
    return stat(path, &st) != 0 && errno == ENOENT;
}

static sigjmp_buf away;

static void on_away(int sig) {
    (void)sig;
    siglongjmp(away, 1);
}

/* A page of a mapping copied out: 1 when the page was taken from under it */
static int copy_mapped(const uint8_t *from, uint8_t *to) {
    if (sigsetjmp(away, 1) == 0) {
        memcpy(to, from, PAGE);
        return 0;
    }
    return 1;
}

static void clean_up(void) {
    char path[64];
    unlink(FILE);
    unlink(OTHER);
    unlink(OTHER2);
    for (int i = 0; i < NNEW; i++) {
        snprintf(path, sizeof(path), D "/new%02d", i);
        unlink(path);
    }
    rmdir(GONE);
    rmdir(D);
}

/* The directory, and the words the two processes speak by.  What an earlier
 * run may have left is taken away first. */
static volatile uint64_t *start(void) {
    clean_up();
    mkdir(D, 0755);
    int sfd = open(FLAG, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (sfd < 0 || write(sfd, page, PAGE) != PAGE) {
        printf("[held] FAIL: no %s: %s\n", FLAG, strerror(errno));
        exit(1);
    }
    /* words: 0 the step, 1 the holder has the file open, 2 it has the other
     * mapped, 3 the file's pages read after the unlink that were not its,
     * 4 the mapped file's pages lost or another's after the rename, 5 the
     * first such page of the file, 6 a page written through the descriptor
     * did not read back, 7 the file's pages not its own after the write,
     * 8 the mapped file's first page was not its */
    volatile uint64_t *w = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (w == MAP_FAILED) {
        printf("[held] FAIL: no shared %s: %s\n", FLAG, strerror(errno));
        exit(1);
    }
    return w;
}

/* With "keep": a process holds a deleted file, and has a working directory
 * that was removed, for good.  The machine is stopped with them held. */
static int keep(void) {
    volatile uint64_t *w = start();
    pid_t held = fork();
    if (held == 0) {
        int fd = open(FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        int fine = fd >= 0;
        make_page(page, 0, 0, 0);
        fine = fine && write(fd, page, PAGE) == PAGE;
        make_page(page, 0, 1, 0);
        fine = fine && write(fd, page, PAGE) == PAGE;
        close(fd);
        fd = open(FILE, O_RDWR);
        fine = fine && fd >= 0 && unlink(FILE) == 0;
        fine = fine && mkdir(GONE, 0755) == 0 && chdir(GONE) == 0 && rmdir(GONE) == 0;
        if (!fine) {
            _exit(1);
        }
        w[1] = 1;
        for (;;) {
            sleep(3600);
        }
    }
    if (held < 0 || !wait_word(&w[1], 1)) {
        printf("[held] FAIL: nothing holds a deleted file\n");
        return 1;
    }
    printf("[held] PASS: held for good\n");
    return 0;
}

/* A process holds a file open and maps another, while both names go */
static int held(void) {
    volatile uint64_t *w = start();
    ok("two files are made", make_file(FILE, 0, NFILE, 0) == 0 &&
                               make_file(OTHER, 1, NOTHER, 0) == 0);

    pid_t holder = fork();
    if (holder == 0) {
        signal(SIGBUS, on_away);
        signal(SIGSEGV, on_away);
        static uint8_t pg[PAGE], copy[PAGE];
        int fd = open(FILE, O_RDWR);
        int ofd = open(OTHER, O_RDONLY);
        void *m = ofd >= 0 ? mmap(NULL, NOTHER * PAGE, PROT_READ, MAP_PRIVATE, ofd, 0)
                           : MAP_FAILED;
        int bad = fd < 0 || m == MAP_FAILED;
        if (!bad && (!take(fd, 0, pg) || !page_ok(pg, 0, 0, 0))) {
            bad = 1;
        }
        w[1] = 1;
        if (bad || !wait_word(&w[0], 1)) {
            _exit(2);
        }
        /* let go of its name, and forty files made since: the rest of it */
        unsigned others = 0;
        for (int p = 1; p < NFILE; p++) {
            if (!take(fd, p, pg) || !page_ok(pg, 0, p, 0)) {
                if (others == 0) {
                    w[5] = (uint64_t)p;
                }
                others++;
            }
        }
        w[3] = others;
        /* a page written through the descriptor, and read back */
        make_page(pg, 0, 3, 1);
        if (pwrite(fd, pg, PAGE, 3 * PAGE) != PAGE || !take(fd, 3, copy) ||
            !page_ok(copy, 0, 3, 1)) {
            w[6] = 1;
        }
        unsigned again = 0;
        for (int p = 0; p < NFILE; p++) {
            if (!take(fd, p, pg) || !page_ok(pg, 0, p, p == 3 ? 1 : 0)) {
                again++;
            }
        }
        w[7] = again;
        /* the other file, mapped: its first page before its name goes */
        if (copy_mapped((const uint8_t *)m, copy) || !page_ok(copy, 1, 0, 0)) {
            w[8] = 1;
        }
        w[2] = 1;
        if (!wait_word(&w[0], 2)) {
            _exit(3);
        }
        /* another file renamed over its name: the rest of the mapping */
        unsigned lost = 0;
        for (int p = 1; p < NOTHER; p++) {
            if (copy_mapped((const uint8_t *)m + (size_t)p * PAGE, copy) ||
                !page_ok(copy, 1, p, 0)) {
                lost++;
            }
        }
        w[4] = lost;
        _exit(0);
    }
    int opened = holder > 0 && wait_word(&w[1], 1);

    /* the file is let go of its name, and forty files are made: they take
     * blocks, and its number if that was given back */
    int let_go = unlink(FILE) == 0;
    char path[64];
    int made = 0;
    for (int i = 0; i < NNEW; i++) {
        snprintf(path, sizeof(path), D "/new%02d", i);
        made += make_file(path, 100 + i, NFILE, 0) == 0;
    }
    w[0] = 1;
    int mapped = wait_word(&w[2], 1);

    /* another file under the mapped one's name */
    int renamed = make_file(OTHER2, 2, NOTHER, 0) == 0 && rename(OTHER2, OTHER) == 0;
    w[0] = 2;
    int st = -1;
    int ended = holder > 0 && waitpid(holder, &st, 0) == holder &&
                WIFEXITED(st) && WEXITSTATUS(st) == 0;

    if (w[3]) {
        printf("[held] the holder read %lu of the file's 15 other pages as another's, the first page %lu\n",
               (unsigned long)w[3], (unsigned long)w[5]);
    }
    if (w[7]) {
        printf("[held] after the write %lu of the file's 16 pages were not its own\n",
               (unsigned long)w[7]);
    }
    if (w[4] || w[8]) {
        printf("[held] of the mapped file's 8 pages, %lu were taken from under the mapping or were another's after the rename\n",
               (unsigned long)w[4]);
    }
    ok("the holder had the file open", opened);
    ok("the file is let go of its name", let_go && gone(FILE));
    ok("the file reads on whole through the open descriptor", w[3] == 0);
    ok("a page written through the descriptor reads back", w[6] == 0);
    ok("and the file reads on whole after the write", w[7] == 0);
    ok("the mapped file reads on whole after another was renamed over its name",
       mapped && w[8] == 0 && w[4] == 0);
    ok("the holder ended well", ended);

    int bad = 0, first = -1;
    for (int i = 0; i < NNEW; i++) {
        snprintf(path, sizeof(path), D "/new%02d", i);
        if (not_whole(path, 100 + i, NFILE, 0) != 0) {
            if (first < 0) {
                first = i;
            }
            bad++;
        }
    }
    if (bad) {
        printf("[held] %d of the forty files made since are not whole, the first new%02d\n",
               bad, first);
    }
    ok("forty files were made since", made == NNEW);
    ok("none of them was given the held file's pages or its number", bad == 0);
    ok("the file renamed over the mapped one's name holds its own pages there",
       renamed && not_whole(OTHER, 2, NOTHER, 0) == 0);

    unlink(FLAG);
    clean_up();
    if (fails) {
        printf("[held] FAIL: %d of %d cases\n", fails, cases);
        return 1;
    }
    printf("[held] PASS: %d cases\n", cases);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1 && strcmp(argv[1], "keep") == 0) {
        return keep();
    }
    return held();
}
"""



# A file cut to a length, and made longer again.  Built by gcc, one piece,
# put at /disk/cuttest; run in Boot 2, and with "left" in Boot 3, where what
# the first run left is read from the disk again.
CUT_C = r"""
/* A file cut to a length, and made longer again.
 *
 * A cut to a length changed the size and nothing else: the blocks past the
 * new end stayed the file's, and so did the pages in the cache.  A byte
 * written past the end then made a file that read, in between, what it had
 * before the cut: of a file of three pages cut to 100 bytes, all of the
 * 12188 bytes up to the new one.  And a big file cut small kept its room.
 *
 * Four files: one with direct blocks only; one past the twelfth block, which
 * stays on the disk for e2fsck and for the next boot; one of 1100 pages,
 * past the (12 + 1024)th block where the double indirect blocks begin; and
 * two that between them do not fit on the disk unless a cut gives blocks
 * back.  The files are read back by pread and through mappings made after
 * they were made longer again. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define DIRECT "/disk/cut_direct.tmp"
#define LEFT "/disk/cut.left"
#define DIND "/disk/cut_dind.tmp"
#define ROOM_A "/disk/cut_room_a.tmp"
#define ROOM_B "/disk/cut_room_b.tmp"
#define PAGE 4096
#define CHUNK (16 * PAGE)
#define IND_PAGES 20
#define DIND_PAGES 1100
#define ROOM_PAGES 2000

static uint8_t data[CHUNK], got[CHUNK];
static int fails, cases;
static int why; /* what a write that could not go on said */

static int ok(const char *what, int cond) {
    cases++;
    if (!cond) {
        printf("[cut] FAIL: %s\n", what);
        fails++;
    }
    return cond;
}

/* The byte at I of a file that was made whole: never zero */
static uint8_t byte_at(long i) {
    return (uint8_t)(1 + (i * 31 + (i >> 12) * 7) % 255);
}

/* A file of N pages, every byte its own */
static int make_file(const char *path, long pages) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        why = errno;
        return -1;
    }
    for (long off = 0; off < pages * PAGE; off += CHUNK) {
        size_t n = (size_t)(pages * PAGE - off) < CHUNK ? (size_t)(pages * PAGE - off) : CHUNK;
        for (size_t k = 0; k < n; k++) {
            data[k] = byte_at(off + (long)k);
        }
        size_t done = 0;
        while (done < n) {
            ssize_t w = write(fd, data + done, n - done);
            if (w <= 0) {
                why = w < 0 ? errno : EIO;
                close(fd);
                return -1;
            }
            done += (size_t)w;
        }
    }
    return close(fd);
}

/* How many bytes of the open file are not as they should be: its own byte
 * up to KEPT, and zeros from there to its end, but MARK at AT when AT is
 * not negative.  The file is KEPT bytes long, or one byte past AT.  -1 when
 * its length is not that. */
static long count_wrong(int fd, long kept, long at, uint8_t mark) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return -1;
    }
    long len = at >= 0 ? at + 1 : kept;
    if ((long)st.st_size != len) {
        return -1;
    }
    long wrong = 0;
    for (long off = 0; off < len; off += CHUNK) {
        size_t n = (size_t)(len - off) < CHUNK ? (size_t)(len - off) : CHUNK;
        size_t done = 0;
        while (done < n) {
            ssize_t r = pread(fd, got + done, n - done, off + (long)done);
            if (r <= 0) {
                return -1;
            }
            done += (size_t)r;
        }
        for (size_t k = 0; k < n; k++) {
            long i = off + (long)k;
            uint8_t want = i < kept ? byte_at(i) : (i == at ? mark : 0);
            wrong += got[k] != want;
        }
    }
    return wrong;
}

/* Direct blocks only: three pages, cut to 100 bytes */
static void direct_blocks(void) {
    unlink(DIRECT);
    ok("a file of three pages is made", make_file(DIRECT, 3) == 0);
    int fd = open(DIRECT, O_RDWR);
    ok("cut to 100 bytes", fd >= 0 && ftruncate(fd, 100) == 0);
    int ro = open(DIRECT, O_RDONLY);
    ssize_t n = ro >= 0 ? read(ro, data, 2 * PAGE) : -1;
    ok("another descriptor reads 100 bytes, and no more", n == 100);
    int whole = 1;
    for (int i = 0; i < 100; i++) {
        whole = whole && data[i] == byte_at(i);
    }
    ok("the 100 are the file's", whole);
    long at = 3 * PAGE + 10;
    ok("a byte is written three pages further on", pwrite(fd, "X", 1, at) == 1);
    long w = count_wrong(fd, 100, at, 'X');
    if (w) {
        printf("[cut] of the file cut to 100 bytes and made %ld, %ld are not as they should be\n", at + 1, w);
    }
    ok("in between all is zeros", w == 0);

    /* Mapped now that the file is long again, as a process that maps it
     * after the cut sees it */
    uint8_t *m = mmap(NULL, 3 * PAGE, PROT_READ, MAP_SHARED, fd, 0);
    int zeros = 0;
    whole = 0;
    if (m != MAP_FAILED) {
        whole = zeros = 1;
        for (int i = 0; i < 100; i++) {
            whole = whole && m[i] == byte_at(i);
        }
        for (long i = 100; i < 3 * PAGE; i++) {
            zeros = zeros && m[i] == 0;
        }
        munmap(m, 3 * PAGE);
    }
    ok("a mapping of the first three pages has the 100 bytes, and zeros after them", whole);
    ok("and the two pages let go by the cut are all zeros", zeros);
    close(fd);
    close(ro);

    /* its pages went at the close: what is read now is the disk's */
    ro = open(DIRECT, O_RDONLY);
    w = ro >= 0 ? count_wrong(ro, 100, at, 'X') : -1;
    if (w) {
        printf("[cut] after its pages left the cache, %ld bytes are not as they should be\n", w);
    }
    ok("and the disk has zeros in between", w == 0);
    close(ro);

    fd = open(DIRECT, O_RDWR);
    ok("cut to 200 bytes", fd >= 0 && ftruncate(fd, 200) == 0);
    ok("and one byte written at the 250th", pwrite(fd, "Y", 1, 250) == 1);
    w = count_wrong(fd, 100, 250, 'Y');
    if (w) {
        printf("[cut] between the 100th byte and the 250th, in one block, %ld bytes are not zeros\n", w);
    }
    ok("the hole between them, in one block, reads zeros", w == 0);
    ok("cut to nothing", ftruncate(fd, 0) == 0);
    ok("and one byte written at the 5000th", pwrite(fd, "Z", 1, 5000) == 1);
    ok("all before it reads zeros", count_wrong(fd, 0, 5000, 'Z') == 0);
    close(fd);
    unlink(DIRECT);
}

/* Past the twelfth block: twenty pages, cut to thirteen pages and 50 bytes.
 * The file stays on the disk: e2fsck looks at what it counts, and the next
 * boot reads it again. */
static void single_indirect(void) {
    unlink(LEFT);
    ok("a file of twenty pages is made", make_file(LEFT, IND_PAGES) == 0);
    int fd = open(LEFT, O_RDWR);
    long at = 13 * PAGE + 50;
    ok("cut to thirteen pages and 50 bytes", fd >= 0 && ftruncate(fd, at) == 0);
    ok("what is left is the file's, to its 50 bytes", count_wrong(fd, at, -1, 0) == 0);
    ok("and nothing comes after its 50 bytes", pread(fd, data, PAGE, at) == 0);
    ok("a byte is written at the twentieth page", pwrite(fd, "X", 1, IND_PAGES * PAGE) == 1);
    long w = count_wrong(fd, at, IND_PAGES * PAGE, 'X');
    if (w) {
        printf("[cut] of the file of twenty pages cut to thirteen, %ld bytes are not as they should be\n", w);
    }
    ok("the six pages let go read zeros", w == 0);

    /* Mapped now that the file is long again: the page the cut ended in, and
     * one of those it let go */
    uint8_t *m = mmap(NULL, 2 * PAGE, PROT_READ, MAP_SHARED, fd, 13 * PAGE);
    int whole = 0, zeros = 0;
    if (m != MAP_FAILED) {
        whole = zeros = 1;
        for (int i = 0; i < 50; i++) {
            whole = whole && m[i] == byte_at(13 * PAGE + i);
        }
        for (long i = 50; i < 2 * PAGE; i++) {
            zeros = zeros && m[i] == 0;
        }
        munmap(m, 2 * PAGE);
    }
    ok("a mapping of the page the cut ended in has its 50 bytes, and zeros after them", whole);
    ok("and the page after it, let go by the cut, is all zeros", zeros);
    close(fd);
}

/* Past the (12 + 1024)th block, where the double indirect blocks begin */
static void double_indirect(void) {
    unlink(DIND);
    ok("a file of 1100 pages is made", make_file(DIND, DIND_PAGES) == 0);
    int fd = open(DIND, O_RDWR);
    long at = 1050 * PAGE + 7;
    ok("cut to 1050 pages and 7 bytes", fd >= 0 && ftruncate(fd, at) == 0);
    ok("what is left is the file's, to its 7 bytes", count_wrong(fd, at, -1, 0) == 0);
    ok("cut to 1000 pages", ftruncate(fd, 1000 * PAGE) == 0);
    ok("a byte is written at the 1100th page", pwrite(fd, "X", 1, DIND_PAGES * PAGE) == 1);
    ok("the hundred pages let go read zeros", count_wrong(fd, 1000 * PAGE, DIND_PAGES * PAGE, 'X') == 0);
    close(fd);
    unlink(DIND);
}

/* Two files of 2000 pages: more than the disk has room for, unless the cut
 * of the first gives its blocks back */
static void room(void) {
    unlink(ROOM_A);
    unlink(ROOM_B);
    ok("a file of 2000 pages is made", make_file(ROOM_A, ROOM_PAGES) == 0);
    int fd = open(ROOM_A, O_RDWR);
    ok("cut to 100 pages", fd >= 0 && ftruncate(fd, 100 * PAGE) == 0);
    close(fd);
    why = 0;
    if (make_file(ROOM_B, ROOM_PAGES) != 0) {
        printf("[cut] the second file of 2000 pages could not be made: %s\n", strerror(why));
    }
    ok("another file of 2000 pages fits after it", why == 0);
    fd = open(ROOM_B, O_RDONLY);
    ok("and is whole", fd >= 0 && count_wrong(fd, ROOM_PAGES * PAGE, -1, 0) == 0);
    close(fd);
    unlink(ROOM_A);
    unlink(ROOM_B);
}

/* With "left": what the first run left, as the disk has it after another
 * boot */
static int left(void) {
    int fd = open(LEFT, O_RDONLY);
    long w = fd >= 0 ? count_wrong(fd, 13 * PAGE + 50, IND_PAGES * PAGE, 'X') : -1;
    if (w != 0) {
        printf("[cut] FAIL: after another boot the file cut to a length is not as it was left (%ld)\n", w);
        return 1;
    }
    printf("[cut] PASS: the file cut to a length is as it was left, from the disk\n");
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1 && strcmp(argv[1], "left") == 0) {
        return left();
    }
    direct_blocks();
    single_indirect();
    double_indirect();
    room();
    if (fails) {
        printf("[cut] FAIL: %d of %d cases\n", fails, cases);
        return 1;
    }
    printf("[cut] PASS: %d cases\n", cases);
    return 0;
}
"""



# Pages of zeros the file never held, read through a mapping.  Built by gcc,
# one piece, put at /disk/filltest and run in Boot 2.
FILL_C = r"""
/* Zeros that were never the file's, read through a mapping.
 *
 * A mapping's fault looks at the file's size, then asks the page cache for
 * the page.  With a cut of the file in between, the cache filled the page
 * from the file as it was now, found nothing on it, and put a page of zeros
 * in the cache as the file's page: the fault mapped it with the size it had
 * read before the cut, and a later fault, finding it in the cache, mapped it
 * too.  And a write that fills a hole put its page in the cache as zeros
 * before its bytes went in.  Here a writer cuts a file to nothing and writes
 * it whole again, four pages each carrying a mark, and a reader maps the file
 * the moment it is whole and reads its pages a moment later, that moment
 * sweeping over the writer's cycle.  A page may be taken from under the
 * reader's mapping (SIGBUS: the file was cut): what may not be read is a page
 * the file never held. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define D "/disk/fill"
#define FILE D "/file"
#define FLAG "/tmp/filltest.flag"
#define PAGE 4096
#define NPAGES 4
#define TRIES 3000
#define WAIT_STEP_US 20
#define WAIT_STEPS 150
#define MAGIC 0x46494C4CU /* FILL */

static uint8_t copy[PAGE];
static volatile uint64_t *w;
static int fails, cases;

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

/* Up to a minute for a word to hold WANT: 0 when it never does */
static int wait_word(volatile uint64_t *f, uint64_t want) {
    double until = now_us() + 60e6;
    while (*f != want) {
        if (now_us() > until) {
            return 0;
        }
    }
    return 1;
}

static void wait_us(double us) {
    double until = now_us() + us;
    while (now_us() < until) {
    }
}

static int ok(const char *what, int cond) {
    cases++;
    if (!cond) {
        printf("[fill] FAIL: %s\n", what);
        fails++;
    }
    return cond;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Page P of the file, written the VTH time: its three numbers in the first
 * sixteen bytes, and a byte for every place after them from all three */
static void make_page(uint8_t *pg, int p, int v) {
    put32(pg, MAGIC);
    put32(pg + 4, (uint32_t)p);
    put32(pg + 8, (uint32_t)v);
    put32(pg + 12, 0);
    for (int k = 16; k < PAGE; k++) {
        pg[k] = (uint8_t)('a' + (p * 7 + v * 3 + k) % 26);
    }
}

/* Whether a page read carries the file's mark: its magic and its number */
static int marked(const uint8_t *pg, int p) {
    return get32(pg) == MAGIC && get32(pg + 4) == (uint32_t)p;
}

/* Whether a marked page is whole: every byte of it its header's */
static int whole(const uint8_t *pg, int p) {
    uint8_t want[PAGE];
    make_page(want, p, (int)get32(pg + 8));
    return memcmp(pg, want, PAGE) == 0;
}

static sigjmp_buf away;

static void on_away(int sig) {
    (void)sig;
    siglongjmp(away, 1);
}

/* A page of a mapping copied out: 1 when the page was taken from under it */
static int copy_mapped(const uint8_t *from) {
    if (sigsetjmp(away, 1) == 0) {
        memcpy(copy, from, PAGE);
        return 0;
    }
    return 1;
}

/* The writer: the file cut to nothing and written again, until told to
 * stop.  Each of its writes is one page. */
static void writer(void) {
    static uint8_t page[PAGE];
    int version = 0;
    for (;;) {
        int fd = open(FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            w[5] = errno;
            _exit(1);
        }
        for (int p = 0; p < NPAGES; p++) {
            make_page(page, p, version);
            if (write(fd, page, PAGE) != PAGE) {
                w[5] = errno ? errno : EIO;
                _exit(1);
            }
        }
        close(fd);
        w[1] = (uint64_t)++version;
        if (w[0] == 2) {
            _exit(0);
        }
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir(D, 0755);
    unlink(FILE);
    static uint8_t zero[PAGE];
    int sfd = open(FLAG, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (sfd < 0 || write(sfd, zero, PAGE) != PAGE) {
        printf("[fill] FAIL: no %s: %s\n", FLAG, strerror(errno));
        return 1;
    }
    /* words: 0 the step, 1 the versions the writer has written, 2 the tries
     * that mapped a whole file, 3 the pages read, 4 the pages taken from
     * under a mapping, 5 what a write that could not go on said */
    w = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (w == MAP_FAILED) {
        printf("[fill] FAIL: no shared %s: %s\n", FLAG, strerror(errno));
        return 1;
    }
    close(sfd);

    signal(SIGBUS, on_away);
    signal(SIGSEGV, on_away);
    pid_t wpid = fork();
    if (wpid == 0) {
        writer();
    }
    int writing = wpid > 0 && wait_word(&w[1], 1);

    long read = 0, taken = 0, nomark = 0, torn = 0, mapped = 0;
    long first = -1;
    int tries = 0;
    for (int i = 0; i < TRIES && nomark < 20; i++) {
        tries++;
        int fd = open(FILE, O_RDONLY);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) != 0) {
            close(fd);
            wait_us(20);
            continue;
        }
        /* the mapping is made the moment the file is whole */
        if (st.st_size != NPAGES * PAGE) {
            close(fd);
            continue;
        }
        const uint8_t *m = mmap(NULL, NPAGES * PAGE, PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (m == MAP_FAILED) {
            continue;
        }
        mapped++;
        /* a moment, sweeping over the writer's cycle, and then the pages */
        wait_us((double)((i * 7) % WAIT_STEPS) * WAIT_STEP_US);
        for (int p = 0; p < NPAGES; p++) {
            if (copy_mapped(m + (size_t)p * PAGE)) {
                taken++;
                continue;
            }
            read++;
            if (!marked(copy, p)) {
                if (first < 0) {
                    first = i;
                }
                if (nomark < 4) {
                    /* what the first few read as: all zeros was what they read */
                    int zeros = 1;
                    for (int k = 0; k < PAGE; k++) {
                        zeros = zeros && copy[k] == 0;
                    }
                    printf("[fill] try %d, page %d: %s, its first words", i, p,
                           zeros ? "all zeros" : "not zeros");
                    for (int k = 0; k < 16; k += 4) {
                        printf(" %08lx", (unsigned long)get32(copy + k));
                    }
                    printf("\n");
                }
                nomark++;
            } else if (!whole(copy, p)) {
                torn++;
            }
        }
        munmap((void *)m, NPAGES * PAGE);
    }
    w[0] = 2;
    int st = -1;
    int ended = wpid > 0 && waitpid(wpid, &st, 0) == wpid && WIFEXITED(st) && WEXITSTATUS(st) == 0;

    printf("[fill] %d tries: %ld mappings of the whole file, %ld pages read through them, "
           "%ld taken from under them, %ld the file never held, %ld torn; the writer wrote %lu versions\n",
           tries, mapped, read, taken, nomark, torn, (unsigned long)w[1]);
    if (nomark) {
        printf("[fill] the first page the file never held was read at try %ld of %d\n", first, tries);
    }
    ok("the writer wrote the file again and again", writing && w[1] > 10);
    ok("the writer ended well", ended && w[5] == 0);
    ok("pages were read through mappings of the whole file", mapped >= 100 && read >= 100);
    ok("no page read through a mapping was without the file's mark", nomark == 0);
    ok("and no page was torn", torn == 0);

    w[0] = 3;
    munmap((void *)w, PAGE);
    unlink(FLAG);
    unlink(FILE);
    rmdir(D);
    if (fails) {
        printf("[fill] FAIL: %d of %d cases\n", fails, cases);
        return 1;
    }
    printf("[fill] PASS: %d cases\n", cases);
    return 0;
}
"""


def build_one(workdir, name, source):
    """A program in one piece (no C library to put on the disk), from its
    source in this file: where it is.  None where the build container has no
    compiler for this machine's kind."""
    if dt.compiler() is None:
        return None
    src = os.path.join(workdir, name + ".c")
    exe = os.path.join(workdir, name)
    with open(src, "w") as f:
        f.write(source)
    code, out, err = dt.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", "-static",
                             "-no-pie", src, "-o", exe])
    assert code == 0, f"failed to compile {name}:\n{out}{err}"
    return exe


# A boot takes a second at the most on a host that is free to run the machine.  A host
# under load makes all the guest does slower by as much: the case of a file cut
# to a length takes 24 s on a free host, and had not ended in 120 s while the
# host was at a load of 136.  Each boot measures how long it took, and what
# every wait of that boot is given grows with it, to thirty times at the most.
# A load that comes after the boot is not seen: the two longest cases are
# given 300 s for that, twelve times what they take on a free host.
BOOT_FREE_S = 1.0
SLOWEST = 30.0
boot_slow = 1.0  # what the last boot measured, and what the next one starts with


class QemuDiskSession:
    def __init__(self, kernel_elf: str, disk_img: str, ncpus: int = 0) -> None:
        if ncpus <= 0:
            ncpus = qemu_hang.default_cpus()
        self.kernel_elf = kernel_elf
        self.started = time.monotonic()
        self.slow = boot_slow
        self.up = False
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", "128M",
            "-smp", str(ncpus),
            "-nic", "none",
            "-nographic",
            "-monitor", "none",
            *qemu_hang.gdb_args(self.gdb_port),
            "-kernel", kernel_elf,
            "-drive", f"file={disk_img},if=none,format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
        ]
        self.proc = subprocess.Popen(
            cmd,
            stdin=slave_fd,
            stdout=slave_fd,
            stderr=slave_fd,
            close_fds=True,
        )
        os.close(slave_fd)
        self.transcript = []

    def read_until(self, marker: str, timeout: float = 15.0) -> str:
        global boot_slow
        timeout *= self.slow
        buf = ""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.0, deadline - time.monotonic())
            rlist, _, _ = select.select([self.master_fd], [], [], min(remaining, 0.2))
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 4096)
                except OSError:
                    break
                if not chunk:
                    break
                text = chunk.decode("utf-8", errors="replace")
                buf += text
                self.transcript.append(text)
                if marker in buf:
                    if marker == "malix:/# " and not self.up:
                        self.up = True
                        self.slow = min(max((time.monotonic() - self.started) / BOOT_FREE_S, 1.0),
                                        SLOWEST)
                        boot_slow = max(boot_slow, self.slow)
                        if self.slow > 1.5:
                            print(f"[ext2-test] this boot took {time.monotonic() - self.started:.1f} s "
                                  f"against {BOOT_FREE_S:.1f} s on a free host: what each wait is "
                                  f"given here is {self.slow:.1f} times what it is there")
                    return buf
            elif self.proc.poll() is not None:
                break
        raise RuntimeError(qemu_hang.format_timeout(
            f"Timed out waiting for {marker!r}.\n--- Captured chunk ---\n{buf}\n"
            f"--- Full transcript ---\n{''.join(self.transcript)}",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def send(self, line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.001)

    def run_cmd(self, cmd: str, expect: list[str], prompt: str = "malix:/# ",
                timeout: float = 15.0) -> str:
        self.send(cmd)
        out = self.read_until(prompt, timeout=timeout)
        for needle in expect:
            if needle not in out:
                raise AssertionError(
                    f"Command {cmd!r}: expected {needle!r} in output:\n{out}"
                )
        return out

    def wait_exit(self, timeout: float = 10.0) -> int:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rc = self.proc.poll()
            if rc is not None:
                return rc
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 4096)
                    if chunk:
                        self.transcript.append(chunk.decode("utf-8", errors="replace"))
                except OSError:
                    pass
        msg = qemu_hang.format_timeout(
            "QEMU did not exit after poweroff",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        )
        self.proc.kill()
        raise RuntimeError(msg)

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        os.close(self.master_fd)


def parse_free_pages(free_output: str) -> int:
    m = re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", free_output)
    if not m:
        raise AssertionError(f"Could not parse Pages(4K) from free output:\n{free_output}")
    return int(m.group(3))


def parse_ls_size(ls_output: str, filename: str) -> int:
    m = re.search(rf"-\s+(\d+)\s+{re.escape(filename)}\b", ls_output)
    if not m:
        raise AssertionError(f"Could not find file {filename!r} in ls output:\n{ls_output}")
    return int(m.group(1))


def create_fresh_disk(disk_img: str) -> None:
    os.makedirs(os.path.dirname(disk_img) or ".", exist_ok=True)
    subprocess.run(
        ["dd", "if=/dev/zero", f"of={disk_img}", "bs=1M", "count=16", "status=none"],
        check=True,
    )
    subprocess.run(
        ["mke2fs", "-t", "ext2", "-b", "4096", "-F", "-q", disk_img],
        check=True,
    )


def main() -> int:
    if len(sys.argv) < 2 or len(sys.argv) > 3:
        print(f"usage: {sys.argv[0]} <build/malix.elf> [build/disk.img]", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]
    disk_img = sys.argv[2] if len(sys.argv) == 3 else "build/disk.img"

    if not os.path.exists(kernel_elf):
        print(f"error: kernel binary not found: {kernel_elf}", file=sys.stderr)
        return 2

    print(f"[ext2-test] Creating fresh 16 MiB ext2 disk image: {disk_img}")
    create_fresh_disk(disk_img)

    workdir = tempfile.mkdtemp(prefix="malix-ext2-programs-")
    staged = {}
    for name, source, what in (
        ("holeblock", HOLEBLOCK_C, "a hole's page mapped while the hole is written"),
        ("renametest", RENAME_C, "the cases of rename"),
        ("appendtest", APPEND_C, "appends to one file from descriptors opened before"),
        ("heldtest", HELD_C, "a file let go of its name while it is held"),
        ("cuttest", CUT_C, "a file cut to a length and made longer again"),
        ("filltest", FILL_C, "zeros the file never held, read through a mapping"),
    ):
        staged[name] = build_one(workdir, name, source)
        if staged[name] is not None:
            subprocess.run(["debugfs", "-w", "-R", f"write {staged[name]} /{name}", disk_img],
                           check=True, capture_output=True, text=True)
            print(f"[ext2-test] {name} ({what}) is on the disk")
        else:
            print(f"[ext2-test] no compiler for this machine's kind in the build container: "
                  f"{what} is not looked at")

    # --- BOOT 1: Create directories, text files, >64 KiB indirect-block file, copy & exec ELF ---
    print("[ext2-test] Boot 1: mounting ext2, writing files, executing ELF from /disk...")
    sess1 = QemuDiskSession(kernel_elf, disk_img)
    try:
        boot1 = sess1.read_until("malix:/# ", timeout=15.0)
        assert "[virtio]" in boot1, f"Missing [virtio] message in Boot 1:\n{boot1}"
        assert "[virtio-blk] ready:" in boot1, f"Missing [virtio-blk] ready in Boot 1:\n{boot1}"
        assert "[ext2] mounted" in boot1, f"Missing [ext2] mounted in Boot 1:\n{boot1}"
        print("[pass] Boot 1: virtio-blk discovered & ext2 mounted at /disk")

        free_out = sess1.run_cmd("free", ["Mem:", "Pages(4K):", "Disk:"])
        free_b1_before = parse_free_pages(free_out)
        reads0 = dt.disk_counts(free_out)[0]
        sess1.run_cmd("ls /disk", ["lost+found/"])
        ls_reads = dt.disk_counts(sess1.run_cmd("free", ["Disk:"]))[0] - reads0
        sess1.run_cmd("mkdir /disk/notes", [])
        sess1.run_cmd("echo persistent_hello > /disk/notes/hi.txt", [])
        sess1.run_cmd("echo line2 >> /disk/notes/hi.txt", [])
        reads0 = dt.disk_counts(sess1.run_cmd("free", ["Disk:"]))[0]
        sess1.run_cmd("cat /disk/notes/hi.txt", ["persistent_hello", "line2"])
        cat_first = dt.disk_counts(sess1.run_cmd("free", ["Disk:"]))[0] - reads0
        reads0 = dt.disk_counts(sess1.run_cmd("free", ["Disk:"]))[0]
        sess1.run_cmd("cat /disk/notes/hi.txt", ["persistent_hello", "line2"])
        cat_again = dt.disk_counts(sess1.run_cmd("free", ["Disk:"]))[0] - reads0
        # The metadata of the disk is kept in memory: an `ls` reads the blocks
        # of it not seen before, and a `cat` the block of its file alone
        assert ls_reads <= 4, (
            f"`ls /disk` read the disk {ls_reads} times, where the blocks of it "
            f"not seen before are four")
        assert cat_first <= 1 and cat_again == 0, (
            f"`cat /disk/notes/hi.txt` read the disk {cat_first} times, and "
            f"{cat_again} times right after, where the block of the file is one "
            f"and is kept after the first")
        print(f"[pass] reads of the disk: `ls /disk` {ls_reads}; `cat /disk/notes/hi.txt` "
              f"{cat_first} the first time and {cat_again} right after")
        # Exercise O_TRUNC on an existing ext2 file
        sess1.run_cmd("echo temp_overwrite > /disk/notes/trunc.txt", [])
        sess1.run_cmd("echo truncated_ok > /disk/notes/trunc.txt", [])
        trunc_out = sess1.run_cmd("cat /disk/notes/trunc.txt", ["truncated_ok"])
        assert "temp_overwrite" not in trunc_out, f"O_TRUNC failed:\n{trunc_out}"
        sess1.run_cmd("rm /disk/notes/trunc.txt", [])
        print("[pass] Boot 1: mkdir, >, >>, O_TRUNC, cat on /disk/notes")

        # Copy /bin/sh to /disk/sh_copy and build a > 64 KiB file exercising single-indirect blocks
        sess1.run_cmd("cat /bin/sh > /disk/sh_copy", [], timeout=20.0)
        sess1.run_cmd(
            "cat /bin/sh /bin/sh /bin/vi /bin/t1test /bin/ls /bin/ps > /disk/big.bin",
            [],
            timeout=30.0,
        )
        ls_b1 = sess1.run_cmd("ls /disk", ["notes/", "sh_copy", "big.bin", "lost+found/"])
        sh_size = parse_ls_size(ls_b1, "sh_copy")
        big_size = parse_ls_size(ls_b1, "big.bin")
        assert big_size > 65536, f"Expected /disk/big.bin > 64 KiB to test indirect blocks, got {big_size}"
        print(f"[pass] Boot 1: /disk/sh_copy ({sh_size} B) and /disk/big.bin ({big_size} B, indirect blocks)")

        # Execute ELF directly from ext2!  Twice: the pages a program of the
        # disk read are kept, and the second run reads nothing of the disk
        reads0 = dt.disk_counts(sess1.run_cmd("free", ["Disk:"]))[0]
        run_reads = []
        for _ in range(2):
            sess1.run_cmd("/disk/sh_copy", [])
            sess1.run_cmd("echo exec_from_ext2_boot1_ok", ["exec_from_ext2_boot1_ok"])
            sess1.run_cmd("exit", [])
            reads1 = dt.disk_counts(sess1.run_cmd("free", ["Disk:"]))[0]
            run_reads.append(reads1 - reads0)
            reads0 = reads1
        assert run_reads[1] == 0, (
            f"/disk/sh_copy read the disk {run_reads[0]} times in its first run and "
            f"{run_reads[1]} in its second, where the second finds its pages kept")
        print(f"[pass] Boot 1: executed /disk/sh_copy directly from ext2, twice: "
              f"{run_reads[0]} reads of the disk the first time and {run_reads[1]} the second")

        # Verify cd & pwd inside ext2
        sess1.run_cmd("cd /disk/notes", [], prompt="malix:/disk/notes# ")
        sess1.run_cmd("pwd", ["/disk/notes"], prompt="malix:/disk/notes# ")
        sess1.run_cmd("cat hi.txt", ["persistent_hello", "line2"], prompt="malix:/disk/notes# ")
        sess1.run_cmd("cd /", [], prompt="malix:/# ")

        # MAP_SHARED file mmap + msync: dirty page-cache pages must reach the
        # disk before poweroff (writeback path)
        sess1.run_cmd("t2test diskmap", ["[t2test] PASS diskmap_written"], timeout=30.0)
        print("[pass] Boot 1: MAP_SHARED mmap write + msync flushed to disk")

        free_b1_after = parse_free_pages(sess1.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_b1_before == free_b1_after, (
            f"Boot 1 page leak: before={free_b1_before}, after={free_b1_after}"
        )
        print(f"[pass] Boot 1: zero page leaks ({free_b1_after} free pages)")

        sess1.send("poweroff")
        rc1 = sess1.wait_exit(timeout=10.0)
        assert rc1 == 0, f"Boot 1 poweroff returned {rc1}"
        print("[pass] Boot 1: clean poweroff")
    finally:
        sess1.close()

    # Verify live files + dirs + indirect blocks pass e2fsck -fn between Boot 1 and Boot 2
    print(f"[ext2-test] Running e2fsck -fn {disk_img} (after Boot 1, with live files/dirs/indirect blocks)...")
    fsck1 = subprocess.run(["e2fsck", "-fn", disk_img], capture_output=True, text=True)
    if fsck1.stdout:
        print(fsck1.stdout.rstrip())
    if fsck1.stderr:
        print(fsck1.stderr.rstrip(), file=sys.stderr)
    assert fsck1.returncode == 0, f"e2fsck after Boot 1 failed with exit code {fsck1.returncode}"
    print("[pass] Boot 1 e2fsck -fn clean (live files, dirs, indirect blocks)")

    # --- BOOT 2: Fresh QEMU boot (-smp 4) verifying persistence, concurrent
    # ext2 truncate/unlink vs cold mmap demand paging, exec, rm, leak check ---
    print("[ext2-test] Boot 2: fresh QEMU boot (-smp 4) verifying persistence and SMP locking...")
    sess2 = QemuDiskSession(kernel_elf, disk_img)
    try:
        boot2 = sess2.read_until("malix:/# ", timeout=15.0)
        assert "[virtio]" in boot2, f"Missing [virtio] message in Boot 2:\n{boot2}"
        assert "[ext2] mounted" in boot2, f"Missing [ext2] mounted in Boot 2:\n{boot2}"
        print("[pass] Boot 2: virtio-blk & ext2 remounted (4 CPUs)")

        free_b2_before = parse_free_pages(sess2.run_cmd("free", ["Mem:", "Pages(4K):"]))

        sess2.run_cmd("cat /disk/notes/hi.txt", ["persistent_hello", "line2"])
        ls_b2 = sess2.run_cmd("ls /disk", ["notes/", "sh_copy", "big.bin"])
        assert parse_ls_size(ls_b2, "sh_copy") == sh_size, "sh_copy size mismatch after reboot"
        assert parse_ls_size(ls_b2, "big.bin") == big_size, "big.bin size mismatch after reboot"
        print("[pass] Boot 2: /disk/notes/hi.txt, /disk/sh_copy, /disk/big.bin persisted intact!")

        # Concurrent ext2 O_TRUNC/unlink vs cold mmap demand-page fills of
        # /disk/big.bin on 4 CPUs (must not AB-BA deadlock pc_lock/ext2_io_lock)
        sess2.run_cmd("t2test disksmp", ["[t2test] PASS disksmp"], timeout=30.0)
        print("[pass] Boot 2: concurrent ext2 truncate/unlink vs cold mmap fills on 4 CPUs")

        # A hole beyond a file's twelfth block, its page mapped while the hole
        # is written (writer, mapper and a busy page cache on 4 CPUs): the
        # mapping reads zeros or the write, never the bytes a file deleted
        # before left in the block the write was given.  On the kernel before
        # the fix, 20 of 150 looks read a whole page of them.
        if staged["holeblock"] is not None:
            sess2.run_cmd("/disk/holeblock", ["[holeblock] PASS"], timeout=90.0)
            print("[pass] Boot 2: a hole's page mapped while the hole is written shows no earlier file's bytes")

        # rename(2) on the disk's filesystem: a new name, another directory,
        # over a file, under an open descriptor, renameat with two directories,
        # a directory over an empty one and under another parent, what is
        # refused and with which error, forty names each way.
        # On the kernel before, the same program on three CPUs failed 47 of
        # 69 cases, each rename with "Function not implemented".
        if staged["renametest"] is not None:
            sess2.run_cmd("/disk/renametest", ["[rename] PASS"], timeout=60.0)
            print("[pass] Boot 2: rename on the disk's filesystem")

        # Appending to one file from descriptors that were opened before the
        # file grew or was cut (three processes on four CPUs).  On the
        # kernel before, 8 of the 14 cases failed each of three runs: of 600
        # records the three wrote at once, 239, 249 and 244 were written
        # over; an append after another descriptor's write landed over the
        # write; and one after a cut left a hole as long as the file had
        # been.
        if staged["appendtest"] is not None:
            sess2.run_cmd("/disk/appendtest", ["[append] PASS"], timeout=60.0)
            print("[pass] Boot 2: an append lands at the end of the file as it is now")

        # A file let go of its name while a process holds it: unlinked, and
        # renamed over, with forty files made in between (four CPUs).  On
        # the kernel before, BEFORE_HELD.
        if staged["heldtest"] is not None:
            sess2.run_cmd("/disk/heldtest", ["[held] PASS"], timeout=90.0)
            print("[pass] Boot 2: a file let go of its name while it is held reads on whole")

        # A file cut to a length and made longer again (direct blocks, past
        # the twelfth block, past the double indirect blocks, and for room).
        # On the kernel before the change, 9 of the 33 cases failed, the same
        # nine in two runs: what lay past a cut read as it had before it (8192
        # bytes of a small file, 24576 of one past the twelfth block, the
        # hundred pages of one past the double indirect blocks, and 12188 from
        # the disk once the pages had left the cache), and a second file of
        # 2000 pages did not fit after one was cut to 100 pages.
        if staged["cuttest"] is not None:
            sess2.run_cmd("/disk/cuttest", ["[cut] PASS"], timeout=300.0)
            print("[pass] Boot 2: a file cut to a length loses what lay beyond it")

        # Zeros the file never held, read through a mapping made when the file
        # was whole.  On the kernel before, in three runs, 20 pages without the
        # file's mark in 97, 155 and 113 mappings of the whole file, the first
        # read at the second or the third try, all zeros: a mapping's fault
        # filled a page after a cut, and the cache kept its zeros as the file's
        # page.
        if staged["filltest"] is not None:
            sess2.run_cmd("/disk/filltest", ["[fill] PASS"], timeout=300.0)
            print("[pass] Boot 2: a mapping reads no page of zeros the file never held")

        # Verify MAP_SHARED mmap-written data survived the reboot (writeback)
        sess2.run_cmd("t2test diskverify", ["[t2test] PASS diskmap_verified"], timeout=30.0)
        sess2.run_cmd("rm /disk/mmap_persist.bin", [])
        print("[pass] Boot 2: mmap+msync data persisted across reboot")

        # Execute persisted ELF binary from ext2, twice: the first run reads
        # it from the disk, and the second finds its pages kept
        reads0 = dt.disk_counts(sess2.run_cmd("free", ["Disk:"]))[0]
        run_reads = []
        for _ in range(2):
            sess2.run_cmd("/disk/sh_copy", [])
            sess2.run_cmd("echo exec_from_ext2_boot2_ok", ["exec_from_ext2_boot2_ok"])
            sess2.run_cmd("exit", [])
            reads1 = dt.disk_counts(sess2.run_cmd("free", ["Disk:"]))[0]
            run_reads.append(reads1 - reads0)
            reads0 = reads1
        assert run_reads[1] == 0, (
            f"/disk/sh_copy read the disk {run_reads[0]} times in its first run after the "
            f"boot and {run_reads[1]} in its second, where the second finds its pages kept")
        print(f"[pass] Boot 2: persisted /disk/sh_copy executed cleanly, twice: "
              f"{run_reads[0]} reads of the disk the first time and {run_reads[1]} the second")

        # Verify non-empty dir removal is rejected, then clean up all files & dir
        sess2.run_cmd("rm /disk/notes", ["cannot remove"])
        sess2.run_cmd("rm /disk/notes/hi.txt", [])
        sess2.run_cmd("rm /disk/notes", [])
        sess2.run_cmd("rm /disk/sh_copy", [])
        sess2.run_cmd("rm /disk/big.bin", [])

        ls_clean = sess2.run_cmd("ls /disk", ["lost+found/"])
        for gone in ("notes", "sh_copy", "big.bin"):
            assert gone not in ls_clean, f"Expected {gone!r} removed from /disk:\n{ls_clean}"
        print("[pass] Boot 2: non-empty dir guard + rm cleanup verified")

        free_b2_after = parse_free_pages(sess2.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_b2_before == free_b2_after, (
            f"Boot 2 page leak: before={free_b2_before}, after={free_b2_after}"
        )
        print(f"[pass] Boot 2: zero page leaks ({free_b2_after} free pages)")

        sess2.send("poweroff")
        rc2 = sess2.wait_exit(timeout=10.0)
        assert rc2 == 0, f"Boot 2 poweroff returned {rc2}"
        print("[pass] Boot 2: clean poweroff")
    finally:
        sess2.close()

    # --- BOOT 3: a deleted file and a removed directory held for good, and
    # the machine stopped with them held; and a file that was cut to a length,
    # read from the disk again.  The disk after it must be as when every
    # descriptor was closed first: e2fsck, below, says. ---
    if staged["heldtest"] is not None:
        print("[ext2-test] Boot 3: the machine stops with a deleted file and a removed directory held...")
        sess3 = QemuDiskSession(kernel_elf, disk_img)
        try:
            boot3 = sess3.read_until("malix:/# ", timeout=15.0)
            assert "[ext2] mounted" in boot3, f"Missing [ext2] mounted in Boot 3:\n{boot3}"
            if staged["cuttest"] is not None:
                sess3.run_cmd("/disk/cuttest left", ["[cut] PASS: the file cut to a length"], timeout=30.0)
                # On the kernel before the change, 28622 bytes of it were not.
                print("[pass] Boot 3: the file cut to a length is as it was left, from the disk")
            sess3.run_cmd("/disk/heldtest keep", ["[held] PASS: held for good"], timeout=30.0)
            print("[pass] Boot 3: a deleted file and a removed directory are held by a process")
            sess3.send("poweroff")
            rc3 = sess3.wait_exit(timeout=10.0)
            assert rc3 == 0, f"Boot 3 poweroff returned {rc3}"
            print("[pass] Boot 3: clean poweroff")
        finally:
            sess3.close()

    # --- Host e2fsck verification ---
    print(f"[ext2-test] Running e2fsck -fn {disk_img}...")
    fsck = subprocess.run(
        ["e2fsck", "-fn", disk_img],
        capture_output=True,
        text=True,
    )
    if fsck.stdout:
        print(fsck.stdout.rstrip())
    if fsck.stderr:
        print(fsck.stderr.rstrip(), file=sys.stderr)
    assert fsck.returncode == 0, f"e2fsck failed with exit code {fsck.returncode}"
    print("[pass] e2fsck -fn clean (exit code 0)")
    shutil.rmtree(workdir, ignore_errors=True)

    print("\nAll Malix ext2 persistence & fsck tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
