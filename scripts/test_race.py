#!/usr/bin/env python3
"""Races on four CPUs, for Malix.

One program, eight processes of it at once on a disk's filesystem, and a
GNU make -j4 building a small project over all of it.  Each process holds
to what POSIX promises whatever the others do, so that a line that fails
here is the kernel's and not the test's:

  0  truncates each of 64 files and writes it again, whole, a new version
     every time
  1  reads those files while that is done to them, by pread a page at a
     time and by mmap: every byte read must be the page's own, and a page
     read again must not be a version older than the one read before
  2  writes a file and renames it over `hot`, a different content each
     time, and makes and removes files of its own
  3  opens `hot` the while (it must always be there, and be one of the two
     contents whole) and lists the directory: every entry must be a file of
     the test, and one it opens must hold what its name says
  4  appends checked records to one file, with O_APPEND
  5  the same, to the same file: every record must come out whole, and
     each of them must have landed
  6  forks, and execs the program again, in a storm, and reaps every child
     out of a sigsuspend woken by SIGCHLD
  7  two processes: one sends numbered records over a socketpair and a
     pipe while the other pselects for them with its mask swapped, and
     each signals the other as fast as it goes: what arrives must be
     whole, in order, and every wait that a signal cut must have put the
     mask back
     with it, GNU make -j4 builds the project again and again until the
     eight are done

After the eight are gone the program looks at what is left: the appended
file holds what the two wrote into it, the directory holds `hot` and the
appended file and nothing else, and each of the 64 files is whole.  On the
host the disk image is read back with debugfs and checked the same way, and
e2fsck must find nothing to do.

The reports of the nine go over one pipe to the parent of the eight, a
line at a time: they are writes of less than PIPE_BUF, and must not
interleave.  It prints them as they come, with five lines of its own, and
says PASS or FAIL: fourteen [pass] lines when all of it holds.  The host
counts those, and adds eight of its own, of what it reads back from the
disk with debugfs and e2fsck: twenty-two when all of it holds.

Every line of it holds on Linux: the program is run there first, with
its directories on the host's own filesystem, and a line that fails on
Malix is the kernel's.  The eight take 41 s in the guest on an idle
machine, and two to three times that on a busy one.

On the kernel as it was when the suite was written, three things failed
here, and each has a case of its own in `make test-ext2` now: appends
that wrote over one another (two processes lost 26048 of the 51200
bytes they appended, in a run), a file let go of its name that read as
the next file's (the lister read 0 bytes of a 4096-byte file), and a
page that read back as zeros after a flush took it before its write
had a block on the disk (in 3 of 12 runs).

Runs inside the build container:  make test-race
  or directly:  python3 scripts/test_race.py <build/malix.elf> [--cpus N] [--scale N]

To look into one of them in the machine (the shell of Malix does not know
a variable set for one command, so dash gives them):
    /disk/bin/sh -c 'RACE_ONLY=1,7 exec /disk/bin/racetest'
runs the reader and the pair only, and RACE_VERBOSE=1 has the pair say
where it is.
"""

import argparse
import functools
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

DISK_MB = 64
COLD_FILES = 64
COLD_BYTES = 16384
PAGE = 4096
PAYLOAD = PAGE - 16
REC_SZ = 64
JOBS = 48
# what the program appends and sends at scale 1, as its C has it
COUNTS = {"append": 400}
# the [pass] lines the program prints at any scale: one per worker (the
# pair is two), and five of the parent's own: what GNU make did, that no
# report came interleaved with another, and the three of what is left
GUEST_PASSES = 9 + 5

JOB_MAKEFILE = """\
SHELL := /disk/bin/sh
JOBS := %s

all: $(JOBS)

j%%:
\t@/disk/bin/sleep 0.1
\t@echo $(RUN)-$@ > /tmp/race-job-$(RUN)-$@
""" % " ".join("j%02d" % (i + 1) for i in range(JOBS))

# GNU make -j4 of the project, again and again until the eight are done and
# the stop file is there; then how many builds, how many failed, and how
# many files the builds made, which is the jobs of each build, in a file
# (on the console a line of another process could land inside this one).
# What a make that failed said goes in a file too, that of the first one
# kept: the program says it where it says that one failed
RUN_SH = """\
#!/disk/bin/sh
makes=0
fails=0
while [ ! -f /tmp/race-stop ]; do
    /disk/usr/bin/make -C /disk/jobtest -j4 RUN=$makes > /tmp/race-make.log 2>&1
    rc=$?
    if [ "$rc" = 0 ]; then makes=$((makes + 1)); else
        fails=$((fails + 1))
        [ -f /tmp/race-mkfail.log ] || /bin/cat /tmp/race-make.log > /tmp/race-mkfail.log
    fi
done
n=0
for f in /tmp/race-job-*; do [ -f "$f" ] && n=$((n + 1)); done
echo "MKMAKES=$makes MKFAIL=$fails MKFILES=$n" > /tmp/race-mk
"""

RACETEST_C = r"""
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef RACE_DIR
#define RACE_DIR "/disk/race"
#endif
#ifndef COLD_DIR
#define COLD_DIR "/disk/cold"
#endif
#ifndef DISK_SH
#define DISK_SH "/disk/bin/sh"
#endif
#define RUN_SH     RACE_DIR "/run.sh"
#define STOP_FILE  "/tmp/race-stop"
#define MK_FILE    "/tmp/race-mk"
/* what the first make that failed said, as its loop kept it */
#define MKFAIL_FILE "/tmp/race-mkfail.log"
/* the jobs of the project, as scripts/test_race.py writes its Makefile */
#define MK_JOBS    48

#define COLD_FILES  64
#define COLD_PAGES  4
#define PAGE        4096
#define PAYLOAD     (PAGE - 16)
#define HOT_SZ      4096
#define W2_SZ       512
#define REC_SZ      64
#define SOCK_REC    256
#define PIPE_REC    1024
#define WORKERS     8
/* how long the eight, and make after them, may take: ten minutes, that a
 * machine on a busy host is not mistaken for one that stopped (150 s was:
 * the eight took 143 s on a busy host, and the limit cut them off) */
#define LIMIT_S     600.0

/* What each does at scale 1; the static buffers are sized for the most */
#define COUNT_ROUNDS 12
#define COUNT_READ   1500
#define COUNT_META   400
#define COUNT_LIST   600
#define COUNT_APPEND 400
#define COUNT_FORK   120
#define COUNT_SOCK   1200
#define COUNT_PIPE   200
#define COUNT_MAX    4

#define COLD_MAGIC  0x50584D4CU /* "LMXP" */
#define W2_MAGIC    0x57324C4DU
#define SOCK_MAGIC  0x4B434F53U
#define PIPE_MAGIC  0x45504950U

extern char **environ;

static int res_w = -1;      /* the result pipe, to the parent */
static int self_wid = 9;
static int fails;           /* of this process */
static int pass_lines, fail_lines;  /* the parent's count of the reports */
static int n_rounds, n_read, n_meta, n_list, n_append, n_fork, n_sock, n_pipe;
static const char *self_path = "racetest";
static double t_start;     /* of the parent: how long things took */
static int verbose;        /* RACE_VERBOSE=1: the pair says where it is */
static int appenders = 1;  /* the two that append ran (RACE_ONLY may leave them out) */

/* RACE_ONLY=1,2: the workers to run; the others leave at once */
static int only_has(const char *list, int wid) {
    for (const char *s = list; s && *s; ) {
        if (atoi(s) == wid) {
            return 1;
        }
        s = strchr(s, ',');
        if (s) {
            s++;
        }
    }
    return 0;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static uint32_t fnv(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 16777619u;
    }
    return h;
}

static void fill_pattern(uint8_t *dst, size_t n, uint32_t seed) {
    uint32_t x = seed ? seed : 1u;
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        dst[i] = (uint8_t)x;
    }
}

static uint32_t gray(uint32_t v) {
    return v ^ (v >> 1);
}

static uint32_t ungray(uint32_t g) {
    g ^= g >> 16;
    g ^= g >> 8;
    g ^= g >> 4;
    g ^= g >> 2;
    g ^= g >> 1;
    return g;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* --- The reports --- */

/* A line to the parent, in one write: a kind, the number of the process,
 * a tab and the words. */
static void say(char kind, const char *fmt, ...) {
    char msg[480];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (n < 0) {
        n = 0;
    } else if (n > (int)sizeof msg - 2) {
        n = (int)sizeof msg - 2;
    }
    msg[n++] = '\n';
    msg[n] = '\0';
    if (self_wid == 9) {
        /* the parent has no pipe to write to: it prints, and its errors are
         * counted once, by the caller that notes them */
        printf("[%s] w9: %s", kind == 'P' ? "pass" : "fail", msg);
        return;
    }
    char frame[512];
    frame[0] = kind;
    frame[1] = (char)('0' + self_wid);
    frame[2] = '\t';
    memcpy(frame + 3, msg, (size_t)n);
    if (write(res_w, frame, (size_t)n + 3) != n + 3) {
        fails++;
    }
    if (kind == 'F') {
        fails++;
    }
}

/* An error: the first few are told, and the count is kept for the end. */
static int notes;
static int note(int *nerr, const char *fmt, ...) {
    (*nerr)++;
    if (notes++ < 4) {
        va_list ap;
        va_start(ap, fmt);
        char msg[400];
        vsnprintf(msg, sizeof msg, fmt, ap);
        va_end(ap);
        say('F', "%s", msg);
    }
    return -1;
}

/* --- What the files hold --- */

static uint8_t cold_payload[COLD_FILES * COLD_PAGES * PAYLOAD];

static size_t payload_of(int f, int p) {
    return ((size_t)f * COLD_PAGES + (size_t)p) * PAYLOAD;
}

static void init_patterns(void) {
    for (int f = 0; f < COLD_FILES; f++) {
        for (int p = 0; p < COLD_PAGES; p++) {
            fill_pattern(cold_payload + payload_of(f, p), PAYLOAD,
                         0x9E3779B9u ^ (uint32_t)f * 2654435761u ^ (uint32_t)p * 40503u);
        }
    }
}

static uint32_t g_version = 1;

static void cold_page(uint8_t *pg, int f, int p) {
    put32(pg + 0, COLD_MAGIC);
    put32(pg + 4, gray(g_version++));
    put32(pg + 8, ((uint32_t)f << 8) | (uint32_t)p);
    put32(pg + 12, 0);
    memcpy(pg + 16, cold_payload + payload_of(f, p), PAYLOAD);
}

/* n bytes of page P of file F came back: all of them must be the page's.
 * The version read is *VER, when the header is in what came.  The version
 * is kept in Gray's code, where one number and the next differ in one bit:
 * a read that caught the header half written has one or the other. */
static int cold_page_ok(const uint8_t *pg, int f, int p, size_t n, uint32_t *ver) {
    if (n >= 16) {
        if (get32(pg + 0) != COLD_MAGIC) {
            return -1;
        }
        if (get32(pg + 8) != (((uint32_t)f << 8) | (uint32_t)p)) {
            return -2;
        }
        *ver = ungray(get32(pg + 4));
    }
    size_t pay = n > 16 ? n - 16 : 0;
    if (pay && memcmp(pg + 16, cold_payload + payload_of(f, p), pay) != 0) {
        return -3;
    }
    return 0;
}

static void w2_content(uint8_t *buf, uint32_t seq) {
    put32(buf + 0, W2_MAGIC);
    put32(buf + 4, seq);
    put32(buf + 8, fnv(buf, 8));
    fill_pattern(buf + 12, W2_SZ - 12, seq ^ 0x12345678u);
}

static void hot_content(uint8_t *buf, int which) {
    memcpy(buf, which ? "MLXHOT/1" : "MLXHOT/0", 8);
    memcpy(buf + 8, cold_payload + payload_of(which, 0), HOT_SZ - 8);
}

static void make_rec(char *rec, int wid, int seq) {
    memset(rec, '.', REC_SZ);
    snprintf(rec, 57, "w%d.%07d malix-race append record 0123456789abcdef", wid, seq);
    snprintf(rec + 56, 9, "%08x", fnv(rec, 56));
}

/* A whole record of the appended file: whose it is, and its number */
static int rec_ok(const char *rec, int *wid, int *seq) {
    char sum[9];
    memcpy(sum, rec + 56, 8);
    sum[8] = '\0';
    char want[9];
    snprintf(want, sizeof want, "%08x", fnv(rec, 56));
    if (strcmp(sum, want) != 0) {
        return 0;
    }
    char text[REC_SZ + 1];
    memcpy(text, rec, REC_SZ);
    text[REC_SZ] = '\0';
    unsigned w, s;
    if (sscanf(text, "w%u.%7u", &w, &s) != 2) {
        return 0;
    }
    *wid = (int)w;
    *seq = (int)s;
    return 1;
}

static void sock_rec(uint8_t *rec, uint32_t seq) {
    put32(rec + 0, SOCK_MAGIC);
    put32(rec + 4, seq);
    fill_pattern(rec + 12, SOCK_REC - 12, seq * 2654435761u + 77u);
    put32(rec + 8, fnv(rec + 12, SOCK_REC - 12));
}

static void pipe_rec(uint8_t *rec, uint32_t seq) {
    put32(rec + 0, PIPE_MAGIC);
    put32(rec + 4, seq);
    fill_pattern(rec + 12, PIPE_REC - 12, seq * 40503u + 31u);
    put32(rec + 8, fnv(rec + 12, PIPE_REC - 12));
}

static int stream_rec_ok(const uint8_t *rec, uint32_t magic, size_t sz, uint32_t seq) {
    uint8_t want[PIPE_REC];
    if (sz > sizeof want) {
        return 0;
    }
    if (magic == SOCK_MAGIC) {
        sock_rec(want, seq);
    } else {
        pipe_rec(want, seq);
    }
    return memcmp(rec, want, sz) == 0;
}

/* --- Writing and reading whole --- */

static ssize_t write_all(int fd, const void *buf, size_t n) {
    const uint8_t *s = (const uint8_t *)buf;
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(fd, s + done, n - done);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (w == 0) {
            break;
        }
        done += (size_t)w;
    }
    return (ssize_t)done;
}

/* Up to N bytes, and no more than the file has */
static ssize_t read_fill(int fd, void *buf, size_t n) {
    uint8_t *d = (uint8_t *)buf;
    size_t done = 0;
    while (done < n) {
        ssize_t r = read(fd, d + done, n - done);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (r == 0) {
            break;
        }
        done += (size_t)r;
    }
    return (ssize_t)done;
}

static void cold_path(char *out, size_t cap, int f) {
    snprintf(out, cap, COLD_DIR "/f%02d", f);
}

/* --- 0: the files truncated and written again --- */

static int worker_churn(void) {
    int nerr = 0;
    static uint8_t pg[PAGE];
    char path[96];
    unsigned rounds = 0;
    for (; rounds < (unsigned)n_rounds; rounds++) {
        for (int f = 0; f < COLD_FILES; f++) {
            cold_path(path, sizeof path, f);
            int fd = open(path, O_WRONLY | O_TRUNC);
            if (fd < 0) {
                note(&nerr, "open %s to truncate it: %s", path, strerror(errno));
                continue;
            }
            for (int p = 0; p < COLD_PAGES; p++) {
                cold_page(pg, f, p);
                if (write_all(fd, pg, PAGE) != PAGE) {
                    note(&nerr, "write %s page %d: %s", path, p, strerror(errno));
                }
            }
            close(fd);
        }
    }
    say(nerr ? 'F' : 'P', "%u rounds of truncating and writing %d files of %d pages (%d errors)",
        rounds, COLD_FILES, COLD_PAGES, nerr);
    return nerr;
}

/* --- 1: the same files read the while --- */

static sigjmp_buf gone_jmp;
static void on_gone(int sig) {
    (void)sig;
    siglongjmp(gone_jmp, 1);
}

/* A page of a mapping copied out, in a frame of its own: 1 when the page
 * was taken from under it (SIGBUS, or on Malix whatever says so) */
static int copy_mapped_page(const uint8_t *from, uint8_t *to) {
    volatile int went = 0;
    if (sigsetjmp(gone_jmp, 1) == 0) {
        memcpy(to, from, PAGE);
    } else {
        went = 1;
    }
    return went;
}

static int worker_read(void) {
    int nerr = 0, visits = 0, faulted = 0, mapped = 0;
    unsigned short seen[COLD_FILES][COLD_PAGES];
    memset(seen, 0, sizeof seen);
    static uint8_t pg[PAGE], copy[PAGE];
    char path[96];

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_gone;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);

    for (int i = 0; i < n_read; i++) {
        int f = i % COLD_FILES;
        cold_path(path, sizeof path, f);
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            note(&nerr, "open %s: %s", path, strerror(errno));
            continue;
        }
        for (int p = 0; p < COLD_PAGES; p++) {
            ssize_t n = pread(fd, pg, PAGE, (off_t)p * PAGE);
            if (n < 0) {
                note(&nerr, "pread %s page %d: %s", path, p, strerror(errno));
                continue;
            }
            uint32_t ver = 0;
            int r = cold_page_ok(pg, f, p, (size_t)n, &ver);
            if (r == -1 || r == -2) {
                note(&nerr, "pread %s page %d: a page that is not its (header)", path, p);
            } else if (r == -3) {
                note(&nerr, "pread %s page %d: bytes that were never written to it", path, p);
            } else if (n == PAGE) {
                if (ver < seen[f][p]) {
                    note(&nerr, "pread %s page %d: version %u after version %u was read",
                         path, p, ver, seen[f][p]);
                }
                seen[f][p] = (unsigned short)ver;
            }
        }
        void *m = mmap(NULL, COLD_PAGES * PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m != MAP_FAILED) {
            mapped++;
            for (int p = 0; p < COLD_PAGES; p++) {
                if (copy_mapped_page((const uint8_t *)m + (size_t)p * PAGE, copy)) {
                    /* a page truncated from under the mapping: Linux says SIGBUS */
                    faulted++;
                    continue;
                }
                uint32_t ver;
                int r = cold_page_ok(copy, f, p, PAGE, &ver);
                if (r != 0) {
                    note(&nerr, "mmap %s page %d: %s", path, p,
                         r == -1 ? "a page with no mark of the file's in it" :
                         r == -2 ? "the page of another file" : "bytes that were never written to it");
                }
            }
            munmap(m, (size_t)COLD_PAGES * PAGE);
        }
        close(fd);
        visits++;
    }
    say(nerr ? 'F' : 'P', "%d files read while truncated and rewritten, %d mapped, %d pages taken from under a mapping (%d errors)",
        visits, mapped, faulted, nerr);
    return nerr;
}

/* --- 2: rename over `hot`, and files made and removed --- */

static int worker_meta(void) {
    int nerr = 0;
    static uint8_t x[HOT_SZ], y[HOT_SZ], w2[W2_SZ];
    hot_content(x, 0);
    hot_content(y, 1);
    char name[96], old[96];
    unsigned i = 0;
    for (; i < (unsigned)n_meta; i++) {
        int fd = open(RACE_DIR "/tmpA", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            note(&nerr, "make tmpA: %s", strerror(errno));
            continue;
        }
        if (write_all(fd, (i & 1) ? y : x, HOT_SZ) != HOT_SZ) {
            note(&nerr, "write tmpA: %s", strerror(errno));
        }
        close(fd);
        if (rename(RACE_DIR "/tmpA", RACE_DIR "/hot") != 0) {
            note(&nerr, "rename tmpA over hot: %s", strerror(errno));
        }
        snprintf(name, sizeof name, RACE_DIR "/w2-%07u", i);
        fd = open(name, O_WRONLY | O_CREAT | O_TRUNC | O_EXCL, 0644);
        if (fd < 0) {
            note(&nerr, "make %s: %s", name, strerror(errno));
            continue;
        }
        w2_content(w2, i);
        if (write_all(fd, w2, W2_SZ) != W2_SZ) {
            note(&nerr, "write %s: %s", name, strerror(errno));
        }
        close(fd);
        if (i >= 8) {
            snprintf(old, sizeof old, RACE_DIR "/w2-%07u", i - 8);
            if (unlink(old) != 0) {
                note(&nerr, "unlink %s: %s", old, strerror(errno));
            }
        }
    }
    /* and the last eight, that were left for the lister */
    for (; i < (unsigned)n_meta + 8 && i >= 8; i++) {
        snprintf(old, sizeof old, RACE_DIR "/w2-%07u", i - 8);
        if (unlink(old) != 0) {
            note(&nerr, "unlink %s: %s", old, strerror(errno));
        }
    }
    say(nerr ? 'F' : 'P', "%u files written and renamed over hot, %u made and removed (%d errors)",
        (unsigned)n_meta, (unsigned)n_meta, nerr);
    return nerr;
}

/* --- 3: `hot` opened, and the directory listed --- */

static int list_once(int *nerr, int *listed, int *opened) {
    DIR *d = opendir(RACE_DIR);
    if (!d) {
        return note(nerr, "opendir %s: %s", RACE_DIR, strerror(errno));
    }
    struct dirent *e;
    static uint8_t buf[W2_SZ], want[W2_SZ];
    char path[128];
    while ((e = readdir(d)) != NULL) {
        const char *name = e->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        (*listed)++;
        if (strcmp(name, "hot") == 0 || strcmp(name, "app.log") == 0 ||
            strcmp(name, "tmpA") == 0 || strcmp(name, "run.sh") == 0) {
            continue;
        }
        unsigned seq;
        if (strlen(name) != 10 || sscanf(name, "w2-%7u", &seq) != 1) {
            note(nerr, "an entry of the directory that is no file of the test: '%s'", name);
            continue;
        }
        snprintf(path, sizeof path, RACE_DIR "/%s", name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            if (errno != ENOENT) {
                note(nerr, "open %s: %s", path, strerror(errno));
            }
            continue;
        }
        ssize_t n = read_fill(fd, buf, W2_SZ);
        close(fd);
        if (n < 0) {
            note(nerr, "read %s: %s", path, strerror(errno));
            continue;
        }
        (*opened)++;
        w2_content(want, seq);
        if (n > 0 && memcmp(buf, want, (size_t)n) != 0) {
            size_t k = 0;
            while (k < (size_t)n && buf[k] == want[k]) {
                k++;
            }
            note(nerr, "%s holds bytes that are not the ones written to it: %d bytes read, "
                 "the first other at %d, there %02x and not %02x",
                 path, (int)n, (int)k, buf[k], want[k]);
        }
    }
    closedir(d);
    return 0;
}

static int worker_lister(void) {
    int nerr = 0, listed = 0, opened = 0, listings = 0;
    unsigned hots = 0, absent = 0;
    static uint8_t buf[HOT_SZ], x[HOT_SZ], y[HOT_SZ];
    hot_content(x, 0);
    hot_content(y, 1);
    for (int i = 0; i < n_list; i++) {
        int fd = open(RACE_DIR "/hot", O_RDONLY);
        if (fd < 0) {
            if (hots > 0) {
                /* it was there: a rename over a name leaves the name there */
                absent++;
                note(&nerr, "hot cannot be opened while it is renamed over: %s", strerror(errno));
            }
        } else {
            ssize_t n = read_fill(fd, buf, HOT_SZ);
            close(fd);
            if (n != HOT_SZ) {
                note(&nerr, "hot read %d bytes, not %d", (int)n, HOT_SZ);
            } else if (memcmp(buf, x, HOT_SZ) != 0 && memcmp(buf, y, HOT_SZ) != 0) {
                note(&nerr, "hot holds bytes that were never written to it");
            }
            hots++;
        }
        if ((i & 1) == 0) {
            list_once(&nerr, &listed, &opened);
            listings++;
        }
    }
    say(nerr ? 'F' : 'P', "hot opened %u times while renamed over, %d listings of %d entries, %d opened (%d errors)",
        hots, listings, listed, opened, nerr);
    (void)absent;
    return nerr;
}

/* --- 4 and 5: appended to, together --- */

static int worker_append(int wid) {
    int nerr = 0;
    char rec[REC_SZ];
    int fd = open(RACE_DIR "/app.log", O_WRONLY | O_APPEND);
    if (fd < 0) {
        note(&nerr, "open app.log to append: %s", strerror(errno));
        say('F', "appender %d could not open the file", wid);
        return nerr;
    }
    for (int i = 0; i < n_append; i++) {
        make_rec(rec, wid, i);
        if (write_all(fd, rec, REC_SZ) != REC_SZ) {
            note(&nerr, "append %d of w%d: %s", i, wid, strerror(errno));
        }
    }
    close(fd);
    say(nerr ? 'F' : 'P', "w%d appended %d records of %d bytes, each in one write (%d errors)",
        wid, n_append, REC_SZ, nerr);
    return nerr;
}

/* --- 6: fork and exec in a storm --- */

static volatile sig_atomic_t chld_calls;
static void on_chld(int sig) {
    (void)sig;
    chld_calls++;
}

static int worker_fork(void) {
    int nerr = 0;
    sigset_t chld, empty;
    sigemptyset(&chld);
    sigaddset(&chld, SIGCHLD);
    sigemptyset(&empty);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_chld;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_NOCLDSTOP;
    if (sigaction(SIGCHLD, &sa, NULL) != 0) {
        note(&nerr, "sigaction SIGCHLD: %s", strerror(errno));
    }
    sigprocmask(SIG_BLOCK, &chld, NULL);

    unsigned want[256], got[256];
    memset(want, 0, sizeof want);
    memset(got, 0, sizeof got);
    int forked = 0, execs = 0, waits = 0, status;
    pid_t r;

    for (int i = 0; i < n_fork; i++) {
        int code = (i * 7 + 3) % 251 + 1;
        want[code]++;
        pid_t pid = fork();
        if (pid < 0) {
            note(&nerr, "fork %d: %s", i, strerror(errno));
            want[code]--;
            break;
        }
        if (pid == 0) {
            close(res_w);
            if ((i & 1) == 0) {
                char arg[12];
                snprintf(arg, sizeof arg, "%d", code);
                char *av[] = { (char *)self_path, (char *)"exec-child", arg, NULL };
                execve(self_path, av, environ);
                _exit(99);
            }
            _exit(code);
        }
        forked++;
        if (i & 1) {
            /* asleep until SIGCHLD comes, as make's job server is */
            errno = 0;
            sigsuspend(&empty);
            waits++;
            if (errno != EINTR) {
                note(&nerr, "sigsuspend: %s", strerror(errno));
            }
        }
        while ((r = waitpid(-1, &status, WNOHANG)) > 0) {
            if (!WIFEXITED(status)) {
                note(&nerr, "child %d ended by signal %d", (int)r, WIFSIGNALED(status) ? WTERMSIG(status) : 0);
            } else {
                got[WEXITSTATUS(status)]++;
            }
        }
        execs += (i & 1) == 0;
    }
    errno = 0;
    while ((r = waitpid(-1, &status, 0)) > 0) {
        if (!WIFEXITED(status)) {
            note(&nerr, "child %d ended by signal %d", (int)r, WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        } else {
            got[WEXITSTATUS(status)]++;
        }
        errno = 0;
    }
    if (errno != ECHILD) {
        note(&nerr, "waitpid at the end: %s", strerror(errno));
    }
    int reaped = 0;
    for (int c = 0; c < 256; c++) {
        if (got[c] != want[c]) {
            note(&nerr, "children that left with %d: %u, and %u were made to", c, (unsigned)got[c], (unsigned)want[c]);
        }
        reaped += got[c];
    }
    if (chld_calls > forked) {
        note(&nerr, "SIGCHLD handled %d times for %d children", (int)chld_calls, forked);
    }
    say(nerr ? 'F' : 'P', "%d children forked (%d exec'd the program again), %d reaped with their status, %d woken out of sigsuspend, SIGCHLD handled %d times (%d errors)",
        forked, execs, reaped, waits, (int)chld_calls, nerr);
    return nerr;
}

/* --- 7: a pair, on a socket and a pipe, signalling each other --- */

static volatile sig_atomic_t usr1_calls, usr2_seen, hup_seen;
static void on_usr1(int sig) {
    (void)sig;
    usr1_calls++;
}
static void on_usr2(int sig) {
    (void)sig;
    usr2_seen = 1;
}
static void on_hup(int sig) {
    (void)sig;
    hup_seen = 1;
}

static int pair_side(int sv, int pp, pid_t peer, int sender) {
    int nerr = 0;
    sigset_t empty, block, cur;
    sigemptyset(&empty);
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    /* the handlers of the three signals are the pair's, set before the fork */
    static uint8_t rec[PIPE_REC];
    static uint8_t sb[(COUNT_MAX * COUNT_SOCK + 1) * SOCK_REC];
    static uint8_t pb[COUNT_MAX * COUNT_PIPE * PIPE_REC];
    if (sender) {
        int signals = 0, pipes = 0;
        for (int i = 0; i < n_sock; i++) {
            sock_rec(rec, (uint32_t)i);
            if (write_all(sv, rec, SOCK_REC) != SOCK_REC) {
                note(&nerr, "send record %d: %s", i, strerror(errno));
                break;
            }
            if (i % (COUNT_SOCK / COUNT_PIPE) == 0 && pipes < n_pipe) {
                pipe_rec(rec, (uint32_t)pipes);
                if (write_all(pp, rec, PIPE_REC) != PIPE_REC) {
                    note(&nerr, "write pipe record %d: %s", pipes, strerror(errno));
                }
                pipes++;
            }
            if (i % 3 == 0) {
                if (kill(peer, SIGUSR1) != 0) {
                    if (errno != ESRCH) {
                        note(&nerr, "kill: %s", strerror(errno));
                    }
                    break;
                }
                signals++;
            }
            if ((i & 15) == 0) {
                usleep(300);
            }
            if (verbose && i % 200 == 0) {
                printf("[time] the sender at record %d of %d, %.1f s\n", i, n_sock, now() - t_start);
            }
        }
        sock_rec(rec, (uint32_t)n_sock); /* the last record: the end */
        if (write_all(sv, rec, SOCK_REC) != SOCK_REC) {
            note(&nerr, "send the end: %s", strerror(errno));
        }
        kill(peer, SIGUSR2);
        while (!hup_seen) {
            sigsuspend(&empty);
        }
        say(nerr ? 'F' : 'P', "the sender: %d records over the socket, %d over the pipe, %d SIGUSR1 sent, %d caught",
            n_sock + 1, pipes, signals, (int)usr1_calls);
        return nerr;
    }

    /* the receiver */
    sigprocmask(SIG_BLOCK, &block, NULL);
    size_t want_s = (size_t)(n_sock + 1) * SOCK_REC, want_p = (size_t)n_pipe * PIPE_REC;
    size_t have_s = 0, have_p = 0;
    int cut = 0, ready = 0, mask_bad = 0, signals = 0, told = 0;
    int maxfd = (sv > pp ? sv : pp) + 1;
    while (have_s < want_s || have_p < want_p) {
        fd_set rf;
        FD_ZERO(&rf);
        if (have_s < want_s) {
            FD_SET(sv, &rf);
        }
        if (have_p < want_p) {
            FD_SET(pp, &rf);
        }
        errno = 0;
        int r = pselect(maxfd, &rf, NULL, NULL, NULL, &empty);
        if (r < 0) {
            if (errno == EINTR) {
                cut++;
                sigprocmask(SIG_SETMASK, NULL, &cur);
                if (sigismember(&cur, SIGUSR1) != 1) {
                    mask_bad++;
                }
                if (signals < n_sock / 3 && (cut & 3) == 0) {
                    kill(peer, SIGUSR1);
                    signals++;
                }
                continue;
            }
            note(&nerr, "pselect: %s", strerror(errno));
            break;
        }
        ready++;
        if (have_p < want_p && FD_ISSET(pp, &rf)) {
            ssize_t n = read(pp, pb + have_p, want_p - have_p);
            if (n <= 0) {
                note(&nerr, "read the pipe: %s", n < 0 ? strerror(errno) : "closed before the end");
                break;
            }
            have_p += (size_t)n;
        }
        if (have_s < want_s && FD_ISSET(sv, &rf)) {
            ssize_t n = read(sv, sb + have_s, want_s - have_s);
            if (n <= 0) {
                note(&nerr, "read the socket: %s", n < 0 ? strerror(errno) : "closed before the end");
                break;
            }
            have_s += (size_t)n;
        }
        if (verbose && (int)(have_s / SOCK_REC) >= told + 200) {
            told = (int)(have_s / SOCK_REC);
            printf("[time] the receiver at record %d of %d, %.1f s, %d waits cut\n", told, n_sock + 1,
                   now() - t_start, cut);
        }
    }
    int whole = 1;
    if (have_s == want_s) {
        for (int i = 0; i <= n_sock; i++) {
            if (!stream_rec_ok(sb + (size_t)i * SOCK_REC, SOCK_MAGIC, SOCK_REC, (uint32_t)i)) {
                note(&nerr, "socket record %d is not what was sent, in its place", i);
                whole = 0;
                break;
            }
        }
    }
    if (have_p == want_p) {
        for (int i = 0; i < n_pipe; i++) {
            if (!stream_rec_ok(pb + (size_t)i * PIPE_REC, PIPE_MAGIC, PIPE_REC, (uint32_t)i)) {
                note(&nerr, "pipe record %d is not what was written, in its place", i);
                whole = 0;
                break;
            }
        }
    }
    if (mask_bad) {
        note(&nerr, "%d times the mask was not put back after pselect", mask_bad);
    }
    if (usr1_calls < 1) {
        note(&nerr, "no SIGUSR1 of the sender was handled");
    }
    while (!usr2_seen) {
        sigsuspend(&empty);
    }
    kill(peer, SIGHUP);
    say(nerr ? 'F' : 'P', "the receiver: %d records of the socket and %d of the pipe, whole and in order; %d waits cut by a signal of %d, %d SIGUSR1 sent back",
        n_sock + 1, n_pipe, cut, ready, signals);
    (void)whole;
    return nerr;
}

static int worker_pair(void) {
    int sv[2], pp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0 || pipe(pp) != 0) {
        int nerr = 0;
        note(&nerr, "socketpair or pipe: %s", strerror(errno));
        say('F', "no socketpair and pipe (%d errors)", nerr);
        return nerr;
    }
    /* The two signal each other from their first moments.  Each has its
     * handlers before either starts: a SIGUSR1 that reached the receiver
     * before its handler was in place ended it, as the signal's default is,
     * and the sender then waited for it for good. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    sa.sa_handler = on_usr2;
    sigaction(SIGUSR2, &sa, NULL);
    sa.sa_handler = on_hup;
    sigaction(SIGHUP, &sa, NULL);

    pid_t me = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        int nerr = 0;
        note(&nerr, "fork: %s", strerror(errno));
        say('F', "the pair could not be made (%d errors)", nerr);
        return nerr;
    }
    if (pid == 0) {
        close(sv[0]);
        close(pp[0]);
        int nerr = pair_side(sv[1], pp[1], me, 1);
        _exit(nerr ? 1 : 0);
    }
    close(sv[1]);
    close(pp[1]);
    int nerr = pair_side(sv[0], pp[0], pid, 0);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        note(&nerr, "the sender ended with %d", WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status));
    }
    return nerr;
}

static int worker(int wid) {
    switch (wid) {
    case 0:
        return worker_churn();
    case 1:
        return worker_read();
    case 2:
        return worker_meta();
    case 3:
        return worker_lister();
    case 4:
        return worker_append(0);
    case 5:
        return worker_append(1);
    case 6:
        return worker_fork();
    default:
        return worker_pair();
    }
}

/* --- What is left, when the eight are gone --- */

/* What the two that appended left: every record whole, and each once */
static void app_log_state(int *nerr) {
    int fd = open(RACE_DIR "/app.log", O_RDONLY);
    if (fd < 0) {
        note(nerr, "open app.log: %s", strerror(errno));
        return;
    }
    static uint8_t app[2 * COUNT_MAX * COUNT_APPEND * REC_SZ + 8];
    ssize_t n = read_fill(fd, app, sizeof app);
    close(fd);
    if (n != 2 * n_append * REC_SZ) {
        note(nerr, "app.log is %d bytes: %d appends of %d bytes should be %d", (int)n, 2 * n_append, REC_SZ,
             2 * n_append * REC_SZ);
    } else {
        static int have[2][COUNT_MAX * COUNT_APPEND];
        memset(have, 0, sizeof have);
        int torn = 0;
        for (int i = 0; i < 2 * n_append; i++) {
            int w, s;
            if (!rec_ok((const char *)app + (size_t)i * REC_SZ, &w, &s)) {
                if (torn++ < 4) {
                    note(nerr, "app.log record %d is torn: two writes in one record", i);
                }
            } else if (w < 2 && s < n_append) {
                have[w][s]++;
            } else {
                note(nerr, "app.log record %d is of w%d number %d, which was never written", i, w, s);
            }
        }
        int landed = 0;
        for (int w = 0; w < 2; w++) {
            for (int s = 0; s < n_append; s++) {
                if (have[w][s] != 1) {
                    if (torn++ < 4) {
                        note(nerr, "append w%d number %d is in the file %d times", w, s, have[w][s]);
                    }
                } else {
                    landed++;
                }
            }
        }
        if (torn == 0) {
            say('P', "app.log: %d appends of two processes, each whole and each once, %d bytes", landed, (int)n);
        }
    }
}

static int final_state(int *nerr) {
    /* the file of the two that append is looked at when they ran */
    if (appenders) {
        app_log_state(nerr);
    }

    DIR *d = opendir(RACE_DIR);
    if (!d) {
        return note(nerr, "opendir %s: %s", RACE_DIR, strerror(errno));
    }
    struct dirent *e;
    int others = 0;
    static uint8_t buf[HOT_SZ], x[HOT_SZ], y[HOT_SZ];
    hot_content(x, 0);
    hot_content(y, 1);
    int hot_ok = 0, hot_seen = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        if (strcmp(e->d_name, "app.log") == 0 || strcmp(e->d_name, "run.sh") == 0) {
            continue;
        }
        if (strcmp(e->d_name, "hot") == 0) {
            hot_seen = 1;
            int hfd = open(RACE_DIR "/hot", O_RDONLY);
            if (hfd >= 0) {
                ssize_t hn = read_fill(hfd, buf, HOT_SZ);
                close(hfd);
                hot_ok = hn == HOT_SZ && (memcmp(buf, x, HOT_SZ) == 0 || memcmp(buf, y, HOT_SZ) == 0);
            }
            continue;
        }
        if (others++ < 4) {
            note(nerr, "left in the directory: '%s', which the test removed or renamed away", e->d_name);
        }
    }
    closedir(d);
    if (others > 4) {
        note(nerr, "and %d more entries left in the directory", others - 4);
    }
    if (hot_seen && hot_ok && others == 0) {
        say('P', "the directory holds hot, whole, and app.log, and nothing else");
    }

    d = opendir(COLD_DIR);
    if (!d) {
        return note(nerr, "opendir %s: %s", COLD_DIR, strerror(errno));
    }
    int names = 0, badname = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        int f = -1;
        char tail;
        if (sscanf(e->d_name, "f%2d%c", &f, &tail) != 1 || f < 0 || f >= COLD_FILES) {
            badname++;
        }
        names++;
    }
    closedir(d);
    int whole = 0;
    static uint8_t pg[COLD_PAGES * PAGE];
    char path[96];
    for (int f = 0; f < COLD_FILES && badname == 0 && names == COLD_FILES; f++) {
        cold_path(path, sizeof path, f);
        int cfd = open(path, O_RDONLY);
        if (cfd < 0) {
            note(nerr, "open %s: %s", path, strerror(errno));
            break;
        }
        ssize_t cn = read_fill(cfd, pg, sizeof pg);
        close(cfd);
        int ok = cn == COLD_PAGES * PAGE;
        for (int p = 0; ok && p < COLD_PAGES; p++) {
            uint32_t ver;
            ok = cold_page_ok(pg + (size_t)p * PAGE, f, p, PAGE, &ver) == 0;
        }
        whole += ok;
    }
    if (whole == COLD_FILES && names == COLD_FILES && badname == 0) {
        say('P', "the %d files of the cold directory are all there, each whole with its own pages", COLD_FILES);
    } else if (names == COLD_FILES && badname == 0) {
        note(nerr, "%d of %d files of the cold directory are whole", whole, COLD_FILES);
    }
    return 0;
}

/* --- The parent --- */

int main(int argc, char **argv) {
    if (argc >= 3 && strcmp(argv[1], "exec-child") == 0) {
        _exit(atoi(argv[2]) & 0xff);
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    self_path = argc > 0 ? argv[0] : "racetest";
    int scale = argc > 1 ? atoi(argv[1]) : 1;
    if (scale < 1) {
        scale = 1;
    }
    if (scale > COUNT_MAX) {
        scale = COUNT_MAX;
    }
    n_rounds = COUNT_ROUNDS * scale;
    n_read = COUNT_READ * scale;
    n_meta = COUNT_META * scale;
    n_list = COUNT_LIST * scale;
    n_append = COUNT_APPEND * scale;
    n_fork = COUNT_FORK * scale;
    n_sock = COUNT_SOCK * scale;
    n_pipe = COUNT_PIPE * scale;
    t_start = now();
    verbose = getenv("RACE_VERBOSE") != NULL;
    const char *only = getenv("RACE_ONLY");
    appenders = !only || (only_has(only, 4) && only_has(only, 5));
    init_patterns();

    /* the files the workers share are whole before any of them starts */
    static uint8_t pg[PAGE];
    char path[96];
    for (int f = 0; f < COLD_FILES; f++) {
        cold_path(path, sizeof path, f);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            printf("[fail] the program cannot write %s: %s\n", path, strerror(errno));
            return 2;
        }
        for (int p = 0; p < COLD_PAGES; p++) {
            cold_page(pg, f, p);
            if (write_all(fd, pg, PAGE) != PAGE) {
                printf("[fail] the program cannot fill %s\n", path);
                return 2;
            }
        }
        close(fd);
    }
    unlink(STOP_FILE);
    unlink(MK_FILE);
    int fd = open(RACE_DIR "/app.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        printf("[fail] the program cannot make app.log: %s\n", strerror(errno));
        return 2;
    }
    close(fd);

    int res[2];
    if (pipe(res) != 0) {
        printf("[fail] no result pipe: %s\n", strerror(errno));
        return 2;
    }
    res_w = res[1];
    pid_t pids[WORKERS + 1];
    int i;
    for (i = 0; i < WORKERS; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            close(res[0]);
            self_wid = i;
            int f = only && !only_has(only, i) ? 0 : worker(i);
            _exit(f ? 1 : 0);
        }
        if (pids[i] < 0) {
            printf("[fail] fork of worker %d: %s\n", i, strerror(errno));
            pids[i] = 0;
            break;
        }
    }
#ifndef RACE_NO_MAKE
    pids[WORKERS] = fork();
    if (pids[WORKERS] == 0) {
        /* not the workers' pipe: held here, its end would not come with
         * theirs, and make is to stop when they are gone */
        close(res[0]);
        close(res[1]);
        char *av[] = { DISK_SH, RUN_SH, NULL };
        execve(DISK_SH, av, environ);
        _exit(96);
    }
#else
    pids[WORKERS] = 0;
#endif
    close(res[1]);
    if (pids[WORKERS] < 0) {
        printf("[fail] fork of make: %s\n", strerror(errno));
        pids[WORKERS] = 0;
    }

    /* The reports, as they come; the children, as they end; and the clock. */
    int nerr = 0;
    int done[WORKERS + 1];
    int status[WORKERS + 1];
    memset(done, 0, sizeof done);
    int left = 0;
    for (i = 0; i <= WORKERS; i++) {
        left += pids[i] > 0;
    }
    double deadline = now() + LIMIT_S;
    char buf[4096], line[600];
    size_t lin = 0;
    int pipe_open = 1, interleaved = 0, stop_made = 0;
    pid_t r;
    while (left > 0 || pipe_open) {
        fd_set rf;
        FD_ZERO(&rf);
        if (pipe_open) {
            FD_SET(res[0], &rf);
        }
        struct timeval tv = {1, 0};
        int s = select(res[0] + 1, &rf, NULL, NULL, &tv);
        if (s > 0 && FD_ISSET(res[0], &rf)) {
            ssize_t n = read(res[0], buf, sizeof buf);
            if (n <= 0) {
                pipe_open = 0;
            } else {
                for (ssize_t k = 0; k < n; k++) {
                    if (buf[k] != '\n') {
                        if (lin < sizeof line - 1) {
                            line[lin++] = buf[k];
                        }
                        continue;
                    }
                    line[lin] = '\0';
                    lin = 0;
                    if ((line[0] != 'P' && line[0] != 'F') || line[1] < '0' || line[1] > '9' || line[2] != '\t') {
                        if (interleaved++ < 2) {
                            printf("[fail] w9: a report came interleaved with another on the pipe\n");
                        }
                        if (interleaved == 1) {
                            nerr++;
                        }
                        continue;
                    }
                    if (line[0] == 'P' && line[1] != '9') {
                        pass_lines++;
                    } else if (line[0] == 'F' && line[1] != '9') {
                        fail_lines++;
                    }
                    printf("[%s] w%c: %s\n", line[0] == 'P' ? "pass" : "fail", line[1], line + 3);
                }
            }
        }
        while (left > 0 && (r = waitpid(-1, &status[0], WNOHANG)) > 0) {
            int st = status[0];
            for (i = 0; i <= WORKERS; i++) {
                if (pids[i] == r && !done[i]) {
                    done[i] = 1;
                    status[i] = st;
                    left--;
                    break;
                }
            }
        }
        if (!stop_made) {
            /* The eight gone and their pipe at its end: make stops with
             * them, and its last build has the time the eight had. */
            int workers_left = 0;
            for (i = 0; i < WORKERS; i++) {
                workers_left += pids[i] > 0 && !done[i];
            }
            if (workers_left == 0 && !pipe_open) {
                fd = open(STOP_FILE, O_WRONLY | O_CREAT, 0644);
                if (fd >= 0) {
                    close(fd);
                }
                stop_made = 1;
                deadline = now() + LIMIT_S;
            }
        }
        if (now() > deadline) {
            char still[64];
            still[0] = '\0';
            for (i = 0; i <= WORKERS; i++) {
                if (pids[i] > 0 && !done[i]) {
                    kill(pids[i], SIGKILL);
                    snprintf(still + strlen(still), sizeof still - strlen(still), " %s%d",
                             i < WORKERS ? "w" : "make", i < WORKERS ? i : 0);
                }
            }
            note(&nerr, "the eight did not end in %.0f s: still running were%s", LIMIT_S,
                 still[0] ? still : " none");
            break;
        }
    }
    if (!stop_made) {
        /* the limit came: make stops now too */
        fd = open(STOP_FILE, O_WRONLY | O_CREAT, 0644);
        if (fd >= 0) {
            close(fd);
        }
    }
    for (i = 0; i <= WORKERS; i++) {
        if (pids[i] > 0) {
            while (waitpid(pids[i], &status[i], 0) < 0 && errno == EINTR) {
            }
        }
    }
    for (i = 0; i <= WORKERS; i++) {
        if (pids[i] <= 0) {
            continue;
        }
        if (!WIFEXITED(status[i])) {
            note(&nerr, "%s ended by signal %d", i < WORKERS ? "a worker" : "make",
                 WIFSIGNALED(status[i]) ? WTERMSIG(status[i]) : 0);
        } else if (WEXITSTATUS(status[i]) != 0) {
            note(&nerr, "%s ended with %d", i < WORKERS ? "a worker" : "make", WEXITSTATUS(status[i]));
        }
    }
#ifndef RACE_NO_MAKE
    /* What GNU make did, from the file its loop wrote when it stopped */
    int makes = -1, mfails = -1, mfiles = -1;
    FILE *mf = fopen(MK_FILE, "r");
    if (!mf || fscanf(mf, "MKMAKES=%d MKFAIL=%d MKFILES=%d", &makes, &mfails, &mfiles) != 3) {
        note(&nerr, "GNU make's loop left no count of what it did");
    }
    if (mf) {
        fclose(mf);
    }
    if (makes >= 0) {
        if (mfails == 0 && makes >= 1 && mfiles == MK_JOBS * makes) {
            say('P', "GNU make -j4 built the project of %d jobs %d times under all of it, and failed none",
                MK_JOBS, makes);
        } else {
            say('F', "GNU make -j4 built the project of %d jobs %d times, failed %d times, and made %d files, not %d",
                MK_JOBS, makes, mfails, mfiles, MK_JOBS * makes);
            if (mfails > 0) {
                /* what the first of them said: the first lines of it, and
                 * how many lines more there were */
                FILE *fl = fopen(MKFAIL_FILE, "r");
                if (!fl) {
                    printf("    the words of the make that failed were not kept\n");
                } else {
                    char line[256];
                    int shown = 0, more = 0;
                    while (fgets(line, sizeof line, fl)) {
                        if (shown == 12) {
                            more++;
                        } else {
                            size_t len = strlen(line);
                            if (len + 1 < sizeof line && (len == 0 || line[len - 1] != '\n')) {
                                line[len++] = '\n';
                                line[len] = '\0';
                            }
                            printf("    make said: %s", line);
                            shown++;
                        }
                    }
                    fclose(fl);
                    if (shown == 0) {
                        printf("    make said nothing\n");
                    } else if (more) {
                        printf("    ... and %d lines more of it\n", more);
                    }
                }
            }
        }
    }
#endif
    if (interleaved == 0) {
        say('P', "%d reports over one pipe, none interleaved with another", pass_lines + fail_lines);
    }
    final_state(&nerr);
    fails += nerr;
    printf("== %s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
"""


def build_disk(disk_path: str, exe: str) -> None:
    """A 64 MiB ext2 disk: the program, dash, sleep, GNU make and libc, the
    project make builds, the empty file the two append to, and a cold
    directory the program fills before any of the eight starts."""
    with tempfile.TemporaryDirectory(prefix="malix-racedisk-") as root:
        for d in ("bin", "usr/bin", "lib/aarch64-linux-gnu", "jobtest", "race", "cold"):
            os.makedirs(os.path.join(root, d), exist_ok=True)
        shutil.copy2(exe, os.path.join(root, "bin/racetest"))
        shutil.copy2("/bin/dash", os.path.join(root, "bin/sh"))
        shutil.copy2("/bin/sleep", os.path.join(root, "bin/sleep"))
        shutil.copy2("/usr/bin/make", os.path.join(root, "usr/bin/make"))
        libc = os.path.realpath("/lib/aarch64-linux-gnu/libc.so.6")
        shutil.copy2(libc, os.path.join(root, "lib/aarch64-linux-gnu/libc.so.6"))
        staged = []
        mk = os.path.join(root, "jobtest/Makefile")
        with open(mk, "w") as f:
            f.write(JOB_MAKEFILE)
        staged.append(mk)
        run = os.path.join(root, "race/run.sh")
        with open(run, "w") as f:
            f.write(RUN_SH)
        os.chmod(run, 0o755)
        staged.append(run)
        open(os.path.join(root, "race/app.log"), "w").close()
        # as at the epoch, as an image carries its files
        for p in staged + [os.path.join(root, "race/app.log")]:
            os.utime(p, (0, 0))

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


# --- What the host reads back from the disk ---

def fnv(b: bytes) -> int:
    """the FNV-1a of the program's records"""
    h = 0x811C9DC5
    for x in b:
        h = ((h ^ x) * 0x01000193) & 0xFFFFFFFF
    return h


def pattern(n: int, seed: int) -> bytes:
    """the xorshift32 stream the program fills its pages with"""
    out = bytearray(n)
    x = seed & 0xFFFFFFFF or 1
    for i in range(n):
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        out[i] = x & 0xFF
    return bytes(out)


@functools.lru_cache(maxsize=None)
def payload(f: int, p: int) -> bytes:
    return pattern(PAYLOAD, 0x9E3779B9 ^ ((f * 2654435761) & 0xFFFFFFFF) ^ ((p * 40503) & 0xFFFFFFFF))


def cold_page_ok(pg: bytes, f: int, p: int) -> bool:
    if len(pg) < 16 or pg[0:4] != b"LMXP":
        return False
    if int.from_bytes(pg[8:12], "little") != ((f << 8) | p):
        return False
    return pg[16:] == payload(f, p)[:len(pg) - 16]


def hot_content(which: int) -> bytes:
    pl = payload(which, 0) + payload(which, 1)
    return (b"MLXHOT/%d" % which) + pl[:PAGE - 8]


def record_ok(rec: bytes):
    """(who appended it, its number) for a whole record, None for none"""
    if rec[56:64] != b"%08x" % fnv(rec[:56]):
        return None
    m = re.match(rb"w(\d+)\.(\d{7})", rec)
    return (int(m.group(1)), int(m.group(2))) if m else None


def debugfs(img: str, cmd: str) -> str:
    r = subprocess.run(["debugfs", "-R", cmd, img], capture_output=True, text=True, timeout=300)
    return r.stdout + r.stderr


def read_back(path: str):
    """a file debugfs read from the disk, or None when it is not there"""
    try:
        with open(path, "rb") as f:
            return f.read()
    except OSError:
        return None


def witness_table(log: str) -> list:
    """What the lock-order witness says where the machine is switched off
    (make build-lockorder): how long each lock was held at its longest.
    Nothing, on the image itself."""
    # the serial line ends each of these lines with CR CR LF
    lines = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", log).replace("\r", "\n").splitlines()
    for i, line in enumerate(lines):
        if "[lockorder] summary" in line:
            table = [line.strip()]
            for after in lines[i + 1:]:
                if not after.strip():
                    continue
                if " us, " not in after or " times, " not in after:
                    break
                table.append(after.strip())
            return table
    return []


def check_disk(img: str, n_append: int) -> list:
    """What is on the disk after the machine is off, read without the
    kernel: the same four things the program looked at."""
    out = []
    r = subprocess.run(["e2fsck", "-fn", img], capture_output=True, text=True, timeout=300)
    out.append((r.returncode == 0, f"e2fsck -fn of the disk after all of it (exit {r.returncode})",
                (r.stdout + r.stderr)[-600:]))

    with tempfile.TemporaryDirectory(prefix="malix-race-read-") as dest:
        for d in ("race", "cold"):
            debugfs(img, f"rdump /{d} {dest}")
        race = os.path.join(dest, "race")
        cold = os.path.join(dest, "cold")
        if not (os.path.isdir(race) and os.path.isdir(cold)):
            out.append((False, "the disk's race and cold directories can be read back",
                        "debugfs rdump made: " + ", ".join(sorted(os.listdir(dest)))))
            return out

        names = sorted(os.listdir(race))
        out.append((names == ["app.log", "hot", "run.sh"],
                    "the race directory holds app.log, hot and run.sh, and nothing else",
                    ", ".join(names)))

        app = read_back(os.path.join(race, "app.log"))
        if app is None or len(app) != 2 * n_append * REC_SZ:
            out.append((False, f"app.log on the disk is {2 * n_append} records",
                        "it is not there" if app is None else
                        f"{len(app)} bytes, {len(app) // REC_SZ} records"))
        else:
            seen = set()
            torn = 0
            for i in range(2 * n_append):
                got = record_ok(app[i * REC_SZ:(i + 1) * REC_SZ])
                if got is None or got in seen:
                    torn += 1
                else:
                    seen.add(got)
            out.append((torn == 0 and len(seen) == 2 * n_append,
                        f"app.log on the disk: {len(seen)} appends of two processes, each whole and each once",
                        f"{torn} torn or come twice"))

        hot = read_back(os.path.join(race, "hot"))
        out.append((hot in (hot_content(0), hot_content(1)),
                    "hot on the disk is one of its two contents, whole",
                    "it is not there" if hot is None else f"{len(hot)} bytes"))

        names = sorted(os.listdir(cold))
        whole = 0
        for f in range(COLD_FILES):
            path = os.path.join(cold, "f%02d" % f)
            data = read_back(path)
            if data is None:
                data = b""
            ok = len(data) == COLD_BYTES
            for p in range(COLD_BYTES // PAGE):
                ok = ok and cold_page_ok(data[p * PAGE:(p + 1) * PAGE], f, p)
            whole += ok
        out.append((names == ["f%02d" % f for f in range(COLD_FILES)] and whole == COLD_FILES,
                    f"the {COLD_FILES} files of the cold directory on the disk are all there, each whole with its own pages",
                    f"{whole} whole of {len(names)}"))
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("kernel_elf")
    ap.add_argument("--cpus", type=int, default=None,
                    help="guest CPUs (default: MALIX_CPUS, or 4)")
    ap.add_argument("--scale", type=int, default=1, help="what each does, as a multiple of 1")
    args = ap.parse_args()
    kernel_elf = os.path.abspath(args.kernel_elf)
    if dt.compiler() is None:
        print("test-race: the build container has no native gcc/libc6-dev "
              "(cross-architecture container); nothing to test")
        return 0
    cpus = args.cpus or qemu_hang.default_cpus(4)
    scale = max(1, min(args.scale, 4))

    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message + ("" if cond else "  " + str(detail)[-1500:]),
              flush=True)
        if not cond:
            failures += 1

    workdir = tempfile.mkdtemp(prefix="malix-test-race-")
    try:
        src = os.path.join(workdir, "racetest.c")
        exe = os.path.join(workdir, "racetest")
        disk = os.path.join(workdir, "race.img")
        with open(src, "w") as f:
            f.write(RACETEST_C)
        code, out, err = dt.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", src, "-o", exe])
        assert code == 0, f"failed to compile racetest:\n{out}{err}"
        build_disk(disk, exe)

        vm = QemuSession(kernel_elf, disk, ncpus=cpus)
        guest_seconds = 0.0
        try:
            boot = vm.read_until("malix:/# ", timeout=30.0)
            assert "[ext2]" in boot, boot
            if cpus > 1:
                assert f"[smp]  {cpus} CPUs online" in boot, f"not {cpus} CPUs online:\n{boot[-1500:]}"
            print(f"[pass] boot with the race disk, {cpus} CPUs")

            t0 = time.monotonic()
            out = vm.run(f"/disk/bin/racetest {scale}", timeout=900.0)
            guest_seconds = time.monotonic() - t0
            clean = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", out).replace("\r", "\n")
            guest_pass = guest_fail = 0
            others = []
            command = f"/disk/bin/racetest {scale}"
            for line in clean.splitlines():
                s = line.strip()
                if s.startswith("[pass] ") or s.startswith("[fail] "):
                    print(("  " if s.startswith("[pass] ") else "") + s[:400], flush=True)
                    guest_pass += s.startswith("[pass] ")
                    guest_fail += s.startswith("[fail] ")
                elif "== PASS" in s or "== FAIL" in s or s.startswith("[time] "):
                    print("  " + s, flush=True)
                elif s and command not in s:
                    others.append(s)
            held = "== PASS (0 failures)" in clean and guest_pass == GUEST_PASSES and guest_fail == 0
            check(held, "eight processes under a GNU make -j4, and every one of them held",
                  f"{guest_pass} lines said pass and {guest_fail} said fail; "
                  f"the program says pass {GUEST_PASSES} times when all of it holds")
            if not held:
                # what the machine said around the first line that said fail:
                # the kernel's own lines of it come before the program's
                lines = clean.splitlines()
                first = next((i for i, s in enumerate(lines) if "[fail]" in s), len(lines) - 40)
                print(f"  --- the machine's lines, the 15 before the first that said fail and 35 after ---")
                for s in lines[max(0, first - 15):first + 35]:
                    print("  " + s[:300], flush=True)
            print(f"[time] the eight took {guest_seconds:.1f} s in the guest")

            vm.poweroff()
            log = vm.said()
            assert "unhandled syscall" not in log, (
                f"unhandled Linux syscall:\n" + "\n".join(l for l in log.splitlines() if "unhandled syscall" in l)[-2000:])
            assert "PANIC" not in log, log[-2000:]
            print("[pass] clean poweroff with no unhandled syscalls")
            table = witness_table(log)
            if table:
                print("[time] how long each lock was held at its longest, under all of it")
                for line in table:
                    print("  " + line, flush=True)
        finally:
            vm.close()

        for ok, message, detail in check_disk(disk, COUNTS["append"] * scale):
            check(ok, message, detail)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"test-race: {failures} check(s) failed")
    else:
        print("test-race: all checks passed!")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
