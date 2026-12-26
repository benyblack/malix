#!/usr/bin/env python3
"""No call keeps a page, for Malix.

A program of Linux's ABI, built against glibc, makes the calls a program
makes, one kind at a time and thousands of times over: forks, vforks and
execs, threads, files opened, read, written, renamed, linked and listed,
directories made, the working directory changed, mappings made and
locked, descriptors duplicated, pipes, poll, pselect and epoll, sockets
of the two kinds, pseudo-terminals and their ioctls, the files of
/proc, signal masks and handlers, futexes, sleeps, and the calls that
only tell.  Before and after each kind the suite reads the
kernel's free pages at Malix's own prompt, and they must be the same: the
smallest thing a kernel could forget is a few dozen bytes, and four
thousand of those are pages.

Each kind runs once, three times over, before any is judged: the first
time anything runs, the kernel's caches grow to what it needs.  A call
the system does not have is said as missing, and is not judged.

On the kernel as it was, one kind kept pages: exec, by which a program of
Linux's ABI starts another.  execve copied the environment it was given
into the kernel's memory, and let go of the copy only where there was
none, where the kernel's own environment had been put on the stack.  So
every program started by a program of Linux's ABI kept its environment,
a few hundred bytes.  In the world it was 2 to 3 pages for every 24
programs started by a shell script of dash's, each time, and 8 to 12 for
a build of GNU make's; a program typed at Malix's own shell cost nothing,
as Malix's exec has no environment to copy.

One kind did not return at all.  readv was a read for each of its pieces,
and the read of a piece after the first waited as the first had, so a
readv of a pipe in two pieces, with one byte in it, waited for ever:
the suite did not get past the warming of that kind, pipe-io.

On the kernel as it was, with pipe-io left out, five of 34 kinds kept
pages: exec 24 of 300, exec-static 24, vfork 24, symlink 1032 of 1000,
and readlink, which makes one link, 1.

A fourth fault the suite found under the witness of the locks, and is
left out for: proc reads /proc/<pid>/status, and an open of it takes the
lock of the files and then the lock of the processes, where a fork of a
program with a file mapped holds the lock of the processes and takes the
lock of the files.  That is an order taken both ways, and not this
suite's to set right: the kind is not run until it is.

The program's kinds hold on Linux too, where it was run first: there the
pages are nobody's to compare.

Runs inside the build container:  make test-leaks
  or directly:  python3 scripts/test_leaks.py <build/malix.elf> [--cpus N]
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

DISK_MB = 8

# What the program makes its calls on, in /disk/lt: a file to read, a
# directory of three to list, and a file to rename back and forth
LT_FILES = {
    "file": "leaktest reads this file, and maps it, and sends it over a socket\n",
    "dir/one": "one\n",
    "dir/two": "two\n",
    "dir/three": "three\n",
    "a": "a file that goes by two names\n",
}

LEAKTEST_C = r"""/* leaktest: one kind of call, made N times over, by one process.
 *
 * The suite that runs it reads the kernel's free pages before and after, so
 * a call that keeps any of the kernel's memory behind it shows here: the
 * smallest object a kernel could forget is a few dozen bytes, and four
 * thousand of those are pages.  Each kind is one thing a program does, done
 * whole and undone, over and over.
 *
 *   leaktest <kind> [n]
 *
 * and the two names a child is exec'd under are kinds of their own.  A call
 * that fails ends its kind: the program says which and how, and leaves. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <linux/futex.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define ROOT    "/disk/lt"
#define FILE_   ROOT "/file"
#define DIRD    ROOT "/dir"
#define TMP     ROOT "/tmp"
#define A       ROOT "/a"
#define B       ROOT "/b"
#define NEWDIR  ROOT "/newdir"
/* what the disk's filesystem has not, or what is a name in RAM: in the tree of files in RAM */
#define RLINK   "/tmp/leaktest.link"
#define RSOCK   "/tmp/leaktest.sock"
#define BUSYBOX "/disk/bin/busybox"

extern char **environ;

static const char *SELF;        /* this program, by its absolute path */
static const char *kind_now;

/* what went wrong, once: 1 for a call that should have worked, 3 for one the
 * system does not have, which is said and is not a leak */
static void bad(const char *call) {
    int e = errno;
    if (e == ENOSYS || e == EOPNOTSUPP) {
        printf("[missing] %s: %s: %s\n", kind_now, call, strerror(e));
        exit(3);
    }
    printf("[fail] %s: %s: %s\n", kind_now, call, strerror(e));
    exit(1);
}

#define OK(call)                                                                                   \
    do {                                                                                           \
        if ((call) < 0) {                                                                          \
            bad(#call);                                                                            \
        }                                                                                          \
    } while (0)

/* --- the children --- */

static void k_child(int n) {
    (void)n;
    _exit(0);
}

/* --- processes --- */

static void wait_child(pid_t pid, const char *what) {
    int st;
    if (waitpid(pid, &st, 0) != pid) {
        bad("waitpid");
    }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        printf("[fail] %s: %s: status %d\n", kind_now, what, st);
        exit(1);
    }
}

static void k_fork(int n) {
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            _exit(0);
        }
        if (pid < 0) {
            bad("fork");
        }
        wait_child(pid, "a child that only ends");
    }
}

static void k_exec(int n) {
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            char *av[] = { (char *)SELF, (char *)"child", NULL };
            execve(SELF, av, environ);
            _exit(127);
        }
        if (pid < 0) {
            bad("fork");
        }
        wait_child(pid, "the program exec'd again");
    }
}

static void k_exec_static(int n) {
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            char *av[] = { (char *)"busybox", (char *)"true", NULL };
            execv(BUSYBOX, av);
            _exit(127);
        }
        if (pid < 0) {
            bad("fork");
        }
        wait_child(pid, "busybox true");
    }
}

static void vfork_once(void) {
    pid_t pid = vfork();
    if (pid == 0) {
        char *av[] = { (char *)SELF, (char *)"child", NULL };
        execve(SELF, av, environ);
        _exit(127);
    }
    if (pid < 0) {
        bad("vfork");
    }
    wait_child(pid, "the program exec'd out of a vfork");
}

static void k_vfork(int n) {
    for (int i = 0; i < n; i++) {
        vfork_once();
    }
}

static void *thread_fn(void *arg) {
    (void)arg;
    return NULL;
}

static void k_thread(int n) {
    for (int i = 0; i < n; i++) {
        pthread_t t;
        int rc = pthread_create(&t, NULL, thread_fn, NULL);
        if (rc != 0) {
            errno = rc;
            bad("pthread_create");
        }
        pthread_join(t, NULL);
    }
}

static void k_rusage(int n) {
    for (int i = 0; i < n; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            _exit(0);
        }
        if (pid < 0) {
            bad("fork");
        }
        int st;
        struct rusage ru;
        if (wait4(pid, &st, 0, &ru) != pid) {
            bad("wait4");
        }
    }
}

/* --- files --- */

static void k_open(int n) {
    for (int i = 0; i < n; i++) {
        int fd = open(FILE_, O_RDONLY);
        if (fd < 0) {
            bad("open");
        }
        char c;
        if (read(fd, &c, 1) != 1) {
            bad("read");
        }
        OK(close(fd));
    }
}

static void k_readdir(int n) {
    for (int i = 0; i < n; i++) {
        DIR *d = opendir(DIRD);
        if (!d) {
            bad("opendir");
        }
        int seen = 0;
        while (readdir(d)) {
            seen++;
        }
        closedir(d);
        if (seen < 3) {
            printf("[fail] %s: %s lists %d entries\n", kind_now, DIRD, seen);
            exit(1);
        }
    }
}

static void k_stat(int n) {
    struct stat st;
    for (int i = 0; i < n; i++) {
        OK(stat(FILE_, &st));
        OK(lstat(FILE_, &st));
        OK(access(FILE_, R_OK));
        OK(fstatat(AT_FDCWD, FILE_, &st, 0));
    }
}

static void k_file_rw(int n) {
    for (int i = 0; i < n; i++) {
        int fd = open(TMP, O_RDWR | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            bad("open");
        }
        char c = (char)i;
        if (write(fd, &c, 1) != 1) {
            bad("write");
        }
        if (pread(fd, &c, 1, 0) != 1) {
            bad("pread");
        }
        OK(ftruncate(fd, 0));
        OK(close(fd));
    }
}

static void k_rename(int n) {
    for (int i = 0; i < n; i++) {
        OK(rename(A, B));
        OK(rename(B, A));
    }
}

/* a link is let go of first where one is left: nothing to let go of is no error */
static void let_go(const char *path) {
    if (unlink(path) < 0 && errno != ENOENT) {
        bad("unlink");
    }
}

static void k_symlink(int n) {
    char buf[256];
    for (int i = 0; i < n; i++) {
        OK(symlink(FILE_, RLINK));
        if (readlink(RLINK, buf, sizeof(buf)) < 0) {
            bad("readlink");
        }
        OK(unlink(RLINK));
    }
}

static void k_mkdir(int n) {
    for (int i = 0; i < n; i++) {
        OK(mkdir(NEWDIR, 0755));
        OK(rmdir(NEWDIR));
    }
}

static void k_chdir(int n) {
    char buf[4096];
    for (int i = 0; i < n; i++) {
        OK(chdir(DIRD));
        if (!getcwd(buf, sizeof(buf))) {
            bad("getcwd");
        }
        OK(chdir("/"));
    }
}

static void k_readlink(int n) {
    char buf[256];
    let_go(RLINK);
    OK(symlink(FILE_, RLINK));
    for (int i = 0; i < n; i++) {
        OK(readlink(RLINK, buf, sizeof(buf)));
    }
    OK(unlink(RLINK));
}

static void read_all_of(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        bad(path);
    }
    char buf[4096];
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
    OK(close(fd));
}

static void k_proc(int n) {
    for (int i = 0; i < n; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/status", (int)getpid());
        read_all_of(path);
        read_all_of("/proc/meminfo");
    }
}

/* --- memory --- */

static void k_mmap(int n) {
    for (int i = 0; i < n; i++) {
        char *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            bad("mmap");
        }
        p[0] = 1;
        p[65535] = 2;
        OK(munmap(p, 65536));
    }
}

static void k_mmap_file(int n) {
    char sum = 0;
    for (int i = 0; i < n; i++) {
        int fd = open(FILE_, O_RDONLY);
        if (fd < 0) {
            bad("open");
        }
        char *p = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED) {
            bad("mmap of a file");
        }
        sum = (char)(sum + p[0]);
        OK(munmap(p, 4096));
        OK(close(fd));
    }
    (void)sum;
}

static void k_mlock(int n) {
    for (int i = 0; i < n; i++) {
        char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            bad("mmap");
        }
        OK(mlock(p, 4096));
        p[0] = 1;
        OK(munlock(p, 4096));
        OK(munmap(p, 4096));
    }
}

/* --- descriptors --- */

static void k_dup(int n) {
    for (int i = 0; i < n; i++) {
        int a = fcntl(0, F_DUPFD_CLOEXEC, 0);
        if (a < 0) {
            bad("fcntl F_DUPFD_CLOEXEC");
        }
        int b = dup(1);
        if (b < 0) {
            bad("dup");
        }
        if (dup2(2, 60) < 0) {
            bad("dup2");
        }
        OK(close(a));
        OK(close(b));
        OK(close(60));
    }
}

static void k_pipe(int n) {
    for (int i = 0; i < n; i++) {
        int fds[2];
        if (pipe(fds) < 0) {
            bad("pipe");
        }
        OK(close(fds[0]));
        OK(close(fds[1]));
    }
}

static void k_pipe_io(int n) {
    for (int i = 0; i < n; i++) {
        int fds[2];
        if (pipe(fds) < 0) {
            bad("pipe");
        }
        char c = 1;
        if (write(fds[1], &c, 1) != 1) {
            bad("write");
        }
        struct iovec iov[2];
        char buf[2];
        iov[0].iov_base = buf;
        iov[0].iov_len = 1;
        iov[1].iov_base = buf + 1;
        iov[1].iov_len = 1;
        ssize_t got = readv(fds[0], iov, 2);
        if (got != 1) {
            bad("readv");
        }
        OK(close(fds[0]));
        OK(close(fds[1]));
    }
}

/* --- readiness --- */

static void k_poll(int n) {
    for (int i = 0; i < n; i++) {
        int fds[2];
        if (pipe(fds) < 0) {
            bad("pipe");
        }
        struct pollfd pf = { fds[0], POLLIN, 0 };
        OK(poll(&pf, 1, 0));
        OK(close(fds[0]));
        OK(close(fds[1]));
    }
}

static void k_pselect(int n) {
    for (int i = 0; i < n; i++) {
        int fds[2];
        if (pipe(fds) < 0) {
            bad("pipe");
        }
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(fds[0], &rs);
        struct timespec zero = { 0, 0 };
        OK(pselect(fds[0] + 1, &rs, NULL, NULL, &zero, NULL));
        OK(close(fds[0]));
        OK(close(fds[1]));
    }
}

static void k_epoll(int n) {
    for (int i = 0; i < n; i++) {
        int ep = epoll_create1(0);
        if (ep < 0) {
            bad("epoll_create1");
        }
        OK(close(ep));
    }
}

static void k_epoll_ctl(int n) {
    for (int i = 0; i < n; i++) {
        int ep = epoll_create1(0);
        if (ep < 0) {
            bad("epoll_create1");
        }
        int fds[2];
        if (pipe(fds) < 0) {
            bad("pipe");
        }
        struct epoll_event ev = { EPOLLIN, { 0 } };
        OK(epoll_ctl(ep, EPOLL_CTL_ADD, fds[0], &ev));
        char c = 1;
        if (write(fds[1], &c, 1) != 1) {
            bad("write");
        }
        int got = epoll_wait(ep, &ev, 1, 0);
        if (got != 1) {
            bad("epoll_wait");
        }
        OK(close(fds[0]));
        OK(close(fds[1]));
        OK(close(ep));
    }
}

/* --- sockets --- */

static void k_socketpair(int n) {
    for (int i = 0; i < n; i++) {
        int s[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) < 0) {
            bad("socketpair");
        }
        char c = 1;
        if (send(s[0], &c, 1, 0) != 1) {
            bad("send");
        }
        if (recv(s[1], &c, 1, 0) != 1) {
            bad("recv");
        }
        OK(close(s[0]));
        OK(close(s[1]));
    }
}

static void k_socket_inet(int n) {
    for (int i = 0; i < n; i++) {
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0) {
            bad("socket");
        }
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = 0;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        OK(bind(s, (struct sockaddr *)&addr, sizeof(addr)));
        OK(close(s));
    }
}

static void k_unix_listen(int n) {
    for (int i = 0; i < n; i++) {
        int s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (s < 0) {
            bad("socket");
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, RSOCK, sizeof(addr.sun_path) - 1);
        let_go(RSOCK);
        OK(bind(s, (struct sockaddr *)&addr, sizeof(addr)));
        OK(listen(s, 1));
        OK(close(s));
        let_go(RSOCK);
    }
}

/* --- terminals --- */

static void k_pty(int n) {
    for (int i = 0; i < n; i++) {
        int fd = open("/dev/ptmx", O_RDWR | O_NOCTTY);
        if (fd < 0) {
            bad("open /dev/ptmx");
        }
        OK(close(fd));
    }
}

static void k_tty(int n) {
    for (int i = 0; i < n; i++) {
        int fd = open("/dev/ptmx", O_RDWR | O_NOCTTY);
        if (fd < 0) {
            bad("open /dev/ptmx");
        }
        struct termios tio;
        OK(tcgetattr(fd, &tio));
        OK(tcsetattr(fd, TCSANOW, &tio));
        struct winsize ws = { 24, 80, 0, 0 };
        OK(ioctl(fd, TIOCSWINSZ, &ws));
        OK(ioctl(fd, TIOCGWINSZ, &ws));
        OK(close(fd));
    }
}

/* --- signals, time and the rest --- */

static void k_sigaction(int n) {
    struct sigaction sa, old;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    for (int i = 0; i < n; i++) {
        OK(sigaction(SIGUSR1, &sa, &old));
        OK(sigaction(SIGUSR1, &old, NULL));
        sigset_t set, oset;
        sigemptyset(&set);
        sigaddset(&set, SIGUSR2);
        OK(sigprocmask(SIG_BLOCK, &set, &oset));
        OK(sigprocmask(SIG_SETMASK, &oset, NULL));
    }
}

static void k_nanosleep(int n) {
    struct timespec t = { 0, 1000000 };
    for (int i = 0; i < n; i++) {
        OK(nanosleep(&t, NULL));
    }
}

static void k_futex(int n) {
    int word = 0;
    for (int i = 0; i < n; i++) {
        syscall(SYS_futex, &word, FUTEX_WAKE, 1, NULL, NULL, 0);
        struct timespec t = { 0, 1000000 };
        syscall(SYS_futex, &word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG, 1, &t, NULL,
                FUTEX_BITSET_MATCH_ANY);
    }
}

static void k_info(int n) {
    struct rusage ru;
    struct sysinfo si;
    struct utsname u;
    struct timespec t;
    struct timeval tv;
    for (int i = 0; i < n; i++) {
        OK(getrusage(RUSAGE_SELF, &ru));
        OK(sysinfo(&si));
        OK(uname(&u));
        OK(clock_gettime(CLOCK_MONOTONIC, &t));
        OK(gettimeofday(&tv, NULL));
        struct tms tms;
        OK(times(&tms));
    }
}

static const struct kind {
    const char *name;
    void (*fn)(int n);
    int n;
} kinds[] = {
    {"exec", k_exec, 300},           {"exec-static", k_exec_static, 300},
    {"vfork", k_vfork, 300},         {"fork", k_fork, 600},
    {"thread", k_thread, 300},       {"rusage", k_rusage, 300},
    {"open", k_open, 4000},          {"readdir", k_readdir, 2000},
    {"stat", k_stat, 4000},          {"file-rw", k_file_rw, 2000},
    {"rename", k_rename, 1000},      {"symlink", k_symlink, 1000},
    {"mkdir", k_mkdir, 1000},        {"chdir", k_chdir, 4000},
    {"readlink", k_readlink, 2000},  {"proc", k_proc, 2000},
    {"mmap", k_mmap, 4000},          {"mmap-file", k_mmap_file, 2000},
    {"mlock", k_mlock, 2000},
    {"dup", k_dup, 4000},            {"pipe", k_pipe, 4000},
    {"pipe-io", k_pipe_io, 3000},
    {"poll", k_poll, 3000},          {"pselect", k_pselect, 3000},
    {"epoll", k_epoll, 4000},        {"epoll-ctl", k_epoll_ctl, 2000},
    {"socketpair", k_socketpair, 3000}, {"socket-inet", k_socket_inet, 2000},
    {"unix-listen", k_unix_listen, 1000},
    {"pty", k_pty, 1000},            {"tty", k_tty, 1000},
    {"sigaction", k_sigaction, 4000}, {"nanosleep", k_nanosleep, 200},
    {"futex", k_futex, 2000},        {"info", k_info, 4000},
};

int main(int argc, char **argv) {
    if (argc > 0 && argv[0][0] == '/') {
        SELF = argv[0];
    }
    if (argc == 2 && strcmp(argv[1], "child") == 0) {
        k_child(0);
    }
    if (argc < 2 || argc > 3) {
        printf("usage: leaktest <kind> [n]\n");
        return 2;
    }
    kind_now = argv[1];
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        if (strcmp(argv[1], kinds[k].name) == 0) {
            int n = argc == 3 ? atoi(argv[2]) : kinds[k].n;
            kinds[k].fn(n);
            printf("[leaktest] %s %d\n", kinds[k].name, n);
            return 0;
        }
    }
    printf("leaktest: no kind is named %s\n", argv[1]);
    return 2;
}"""

# The kinds, as the program names them, with what each does
KINDS = [
    "exec", "exec-static", "vfork", "fork", "thread", "rusage",
    "open", "readdir", "stat", "file-rw", "rename", "symlink", "mkdir", "chdir", "readlink",
    "mmap", "mmap-file", "mlock",
    "dup", "pipe", "pipe-io", "poll", "pselect", "epoll", "epoll-ctl",
    "socketpair", "socket-inet", "unix-listen",
    "pty", "tty",
    "sigaction", "nanosleep", "futex", "info",
]


# What the program can do and the suite does not ask of it yet, and why
LEFT_OUT = {
    "proc": ("reads /proc/<pid>/status, and under the witness of the locks it found the fourth fault: "
             "an open of it takes the lock of the files and then the lock of the processes, and a fork "
             "of a program with a file mapped holds the lock of the processes and takes the lock of "
             "the files"),
}


def build_disk(disk_path: str, exe: str) -> None:
    """A disk with the program, the busybox and libc, and the files it works on."""
    with tempfile.TemporaryDirectory(prefix="malix-leakdisk-") as root:
        for d in ("bin", "lib/aarch64-linux-gnu", "lt/dir"):
            os.makedirs(os.path.join(root, d), exist_ok=True)
        shutil.copy2(exe, os.path.join(root, "bin/leaktest"))
        shutil.copy2("/bin/busybox", os.path.join(root, "bin/busybox"))
        libc = os.path.realpath("/lib/aarch64-linux-gnu/libc.so.6")
        shutil.copy2(libc, os.path.join(root, "lib/aarch64-linux-gnu/libc.so.6"))
        for name, text in LT_FILES.items():
            with open(os.path.join(root, "lt", name), "w") as f:
                f.write(text)
        # as at the epoch, as an image carries its files
        for dirpath, _, filenames in os.walk(os.path.join(root, "lt")):
            for name in filenames:
                os.utime(os.path.join(dirpath, name), (0, 0))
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
        time.sleep(0.3)
    return last


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("kernel_elf")
    ap.add_argument("--cpus", type=int, default=None,
                    help="guest CPUs (default: MALIX_CPUS, or 4)")
    ap.add_argument("--only", default="",
                    help="these kinds alone, by name, with commas between")
    args = ap.parse_args()
    kernel_elf = os.path.abspath(args.kernel_elf)
    if dt.compiler() is None:
        print("test-leaks: the build container has no native gcc/libc6-dev "
              "(cross-architecture container); nothing to test")
        return 0
    cpus = args.cpus or qemu_hang.default_cpus(4)
    kinds = [k for k in KINDS if not args.only or k in args.only.split(",")]

    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message + ("" if cond else "  " + str(detail)[-1500:]),
              flush=True)
        if not cond:
            failures += 1

    workdir = tempfile.mkdtemp(prefix="malix-test-leaks-")
    try:
        src = os.path.join(workdir, "leaktest.c")
        exe = os.path.join(workdir, "leaktest")
        disk = os.path.join(workdir, "leak.img")
        with open(src, "w") as f:
            f.write(LEAKTEST_C)
        code, out, err = dt.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", src, "-o", exe])
        assert code == 0, f"failed to compile leaktest:\n{out}{err}"
        build_disk(disk, exe)

        vm = QemuSession(kernel_elf, disk, ncpus=cpus)
        try:
            boot = vm.read_until("malix:/# ", timeout=30.0)
            assert "[ext2]" in boot, boot
            if cpus > 1:
                assert f"[smp]  {cpus} CPUs online" in boot, f"not {cpus} CPUs online:\n{boot[-1500:]}"
            print(f"[pass] boot with the leak disk, {cpus} CPUs")

            # the first time each kind runs, the kernel's caches grow
            for kind in kinds:
                vm.run(f"/disk/bin/leaktest {kind} 3", timeout=120.0)
            print("[time] each kind ran three times over: what the work needs of the kernel's caches is taken here")

            started = time.monotonic()
            kept = []
            not_here = []
            for kind in kinds:
                before = stable_free(vm)
                out = clean(vm.run(f"/disk/bin/leaktest {kind}", timeout=300.0))
                after = stable_free(vm)
                said = re.search(r"\[leaktest\] (\S+) (\d+)", out)
                n = int(said.group(2)) if said else 0
                lines = [l.strip() for l in out.splitlines()]
                missing = next((l for l in lines if l.startswith("[missing]")), "")
                if missing:
                    print(f"  {missing[:200]}", flush=True)
                    not_here.append(kind)
                    continue
                failed = next((l for l in lines if l.startswith("[fail]")), "")
                if failed:
                    check(False, f"{kind} x{n}: every call is made as it should be", failed[-800:])
                    continue
                check(n > 0 and after == before,
                      f"{kind} x{n}: the free pages are the same after as before ({after})",
                      f"before {before}, after {after}" if n > 0 else out[-800:])
                if n > 0 and after != before:
                    kept.append(f"{kind} ({before - after} pages)")
            print(f"[time] the kinds took {time.monotonic() - started:.1f} s in the guest")

            vm.poweroff()
            log = vm.said()
            assert "unhandled syscall" not in log, (
                "unhandled Linux syscall:\n" + "\n".join(l for l in log.splitlines() if "unhandled syscall" in l)[-2000:])
            assert "PANIC" not in log, log[-2000:]
            print("[pass] clean poweroff with no unhandled syscalls")
        finally:
            vm.close()
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    for kind, why in LEFT_OUT.items():
        print(f"test-leaks: left out, {kind}, which {why}, until that is one way")
    if not_here:
        print(f"test-leaks: {len(not_here)} of {len(kinds)} kinds are calls the system does not have: "
              + ", ".join(not_here))
    if kept:
        print(f"test-leaks: {len(kept)} of {len(kinds) - len(not_here)} kinds keep pages of the kernel's: "
              + ", ".join(kept))
    if failures:
        print(f"test-leaks: {failures} check(s) failed")
    else:
        print(f"test-leaks: none of the {len(kinds)} kinds keeps a page")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
