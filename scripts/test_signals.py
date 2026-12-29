#!/usr/bin/env python3
"""Linux signal masks and waits on Malix, and GNU make's -j job server.

Compiles a small C program against Debian's glibc on the build host and stages
it on a minimal ext2 disk beside GNU make, dash, sleep and libc.so.6.  On a
booted Malix (once on 1 CPU, once on 4 CPUs), the program checks:

  1. rt_sigprocmask / rt_sigaction sa_mask / rt_sigpending bit alignment
     (Linux sigset_t keeps signal 1 in bit 0, the kernel keeps signal n in
     bit n)
  2. Blocked signals stay pending without firing; nanosleep and usleep sleep
     their full time when a blocked signal arrives
  3. pselect with a mask swap: child gone before the wait (with timeout and
     with zero timeout), ready fd with a pending signal, child exiting during
     the wait (finite timeout and no timeout), mask restored after the wait
  4. ppoll and epoll_pwait with a mask swap and no timeout
  5. sigsuspend woken by a child's exit, including a tight fork/exit loop
  6. kill/unblock delivery and a stopped child waking pselect via SIGCHLD
  7. GNU make -j4 with 12 overlapping jobs exercising the pipe job server
  8. what wait tells of how a child ended
  9. a call a signal cuts short: -EINTR under a handler without SA_RESTART,
     taken again under one with it, taken again when a stopped process is
     continued; pselect still fails with EINTR under SA_RESTART
 10. the group of the caller: kill(0, sig) reaches every process of it, the
     caller among them, and a process that stops itself as vim does (the
     signal taken in a handler that unblocks it and raises it again) is
     stopped and continued; a stop is the whole group's, so a thread of it
     asleep with every signal blocked is stopped with it and its wait goes
     on when the group is continued

Runs inside the build container:  make test-signals
  or directly:  python3 scripts/test_signals.py <build/malix.elf>
"""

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

import debian_toolchain as dt
import qemu_hang


SIGTEST_C = r"""
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t chld_calls;
static volatile sig_atomic_t usr1_calls;
static volatile sig_atomic_t handler_saw_chld;
static volatile sig_atomic_t handler_saw_usr1;
static volatile double handler_at;

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void on_chld(int sig) {
    sigset_t m;
    (void)sig;
    handler_at = now();
    sigprocmask(SIG_SETMASK, NULL, &m);
    handler_saw_chld = sigismember(&m, SIGCHLD) == 1;
    handler_saw_usr1 = sigismember(&m, SIGUSR1) == 1;
    chld_calls++;
}

static void on_usr1(int sig) {
    (void)sig;
    usr1_calls++;
}

/* The way vim stops itself: a handler for SIGTSTP that, once told to,
 * unblocks the signal (a handler runs with its own signal blocked), makes
 * the disposition the default and raises the signal again from inside the
 * handler, so that the default act, the stop, is done there and then */
static volatile sig_atomic_t in_suspend;
static volatile sig_atomic_t cont_calls;
static volatile sig_atomic_t tstp_blocked;

static void on_cont(int sig) {
    (void)sig;
    if (in_suspend)
        cont_calls++;
}

/* A thread as glibc's for the timers of vim: every signal blocked, waiting
 * in sigtimedwait, for as long as it takes, for a signal nothing sends but
 * this test.  Says through a pipe what the wait gave: s for that signal */
static int h[2];

static void *sleeper(void *arg) {
    (void)arg;
    sigset_t all, wait;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    sigemptyset(&wait);
    sigaddset(&wait, SIGUSR2);
    int r = sigtimedwait(&wait, NULL, NULL);
    char c = (r == SIGUSR2) ? 's' : '?';
    if (write(h[1], &c, 1) != 1)
        _exit(2);
    return NULL;
}

static void on_tstp_vim(int sig) {
    struct sigaction st, old;
    sigset_t cur, one;
    if (in_suspend) {
        sigemptyset(&one);
        sigaddset(&one, SIGTSTP);
        sigprocmask(SIG_BLOCK, NULL, &cur);
        tstp_blocked = sigismember(&cur, SIGTSTP);
        if (tstp_blocked == 1)
            sigprocmask(SIG_UNBLOCK, &one, NULL);
        memset(&st, 0, sizeof st);
        st.sa_handler = SIG_DFL;
        sigaction(SIGTSTP, &st, &old);
        raise(sig);        /* stops here, in the handler, until SIGCONT */
    }
    memset(&st, 0, sizeof st);
    st.sa_handler = on_tstp_vim;
    st.sa_flags = SA_RESTART;
    sigaction(SIGTSTP, &st, NULL);
}

static int is_blocked(int sig) {
    sigset_t m;
    if (sigprocmask(SIG_SETMASK, NULL, &m) != 0)
        return -1;
    return sigismember(&m, sig) == 1;
}

static int is_pending(int sig) {
    sigset_t m;
    if (sigpending(&m) != 0)
        return -1;
    return sigismember(&m, sig) == 1;
}

static int failures;

static void check(const char *name, int ok) {
    if (ok) {
        printf("[pass] %s\n", name);
    } else {
        failures++;
        printf("[fail] %s\n", name);
    }
    fflush(stdout);
}

int main(void) {
    sigset_t set, old, empty;
    struct sigaction sa, oldsa;
    int p[2], r, status;
    pid_t pid;
    fd_set rfds;
    struct timespec ts;
    double t0, dt_s;

    if (pipe(p) != 0) {
        perror("pipe");
        return 1;
    }

    /* 1. Mask alignment: sigprocmask and sigaction sa_mask */
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGUSR2);
    r = sigprocmask(SIG_BLOCK, &set, &old);
    check("sigprocmask blocks exact requested bits without shifting neighbours",
          r == 0 &&
          sigismember(&old, SIGCHLD) == 0 &&
          is_blocked(SIGCHLD) == 1 && is_blocked(SIGUSR1) == 1 && is_blocked(SIGUSR2) == 1 &&
          is_blocked(SIGCHLD - 1) == 0 && is_blocked(SIGCHLD + 1) == 0 &&
          is_blocked(SIGUSR1 - 1) == 0 && is_blocked(SIGUSR1 + 1) == 0);

    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    r = sigprocmask(SIG_UNBLOCK, &set, NULL);
    check("sigprocmask SIG_UNBLOCK clears only the requested signal",
          r == 0 && is_blocked(SIGUSR2) == 0 &&
          is_blocked(SIGCHLD) == 1 && is_blocked(SIGUSR1) == 1);

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_chld;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGUSR1);
    r = sigaction(SIGCHLD, &sa, NULL);
    memset(&oldsa, 0, sizeof oldsa);
    int r2 = sigaction(SIGCHLD, NULL, &oldsa);
    check("sigaction sa_mask round-trips on the exact signal bit",
          r == 0 && r2 == 0 &&
          sigismember(&oldsa.sa_mask, SIGUSR1) == 1 &&
          sigismember(&oldsa.sa_mask, SIGUSR1 - 1) == 0 &&
          sigismember(&oldsa.sa_mask, SIGUSR1 + 1) == 0);

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);

    /* Unblock SIGUSR1 now so sa_mask during SIGCHLD is genuinely observable */
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_UNBLOCK, &set, NULL);

    /* 2. Blocked SIGCHLD stays pending; sleeps are not cut short by it */
    chld_calls = 0;
    pid = fork();
    if (pid == 0)
        _exit(0);
    t0 = now();
    usleep(200000);
    dt_s = now() - t0;
    check("blocked SIGCHLD does not run its handler and stays pending",
          chld_calls == 0 && is_pending(SIGCHLD) == 1);
    check("clock_nanosleep (usleep) sleeps full duration when a blocked signal arrives",
          dt_s >= 0.18);

    /* Also test raw SYS_nanosleep (LNR_NANOSLEEP) with a blocked signal arriving */
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, NULL);
    pid_t p2 = fork();
    if (p2 == 0) {
        usleep(50000);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    ts.tv_sec = 0;
    ts.tv_nsec = 200000000;
    t0 = now();
    r = (int)syscall(SYS_nanosleep, &ts, NULL);
    dt_s = now() - t0;
    waitpid(p2, &status, 0);
    check("nanosleep sleeps full duration when a blocked signal arrives",
          r == 0 && dt_s >= 0.18 && usr1_calls == 0 && is_pending(SIGUSR1) == 1);

    /* Unblock SIGUSR1: pending signal must deliver at once */
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    check("unblocking a pending signal delivers it immediately",
          usr1_calls == 1 && is_pending(SIGUSR1) == 0);

    /* 3a. pselect with mask swap when SIGCHLD is already pending */
    sigemptyset(&empty);
    FD_ZERO(&rfds);
    FD_SET(p[0], &rfds);
    ts.tv_sec = 3;
    ts.tv_nsec = 0;
    t0 = now();
    errno = 0;
    chld_calls = 0;
    handler_saw_chld = 0;
    handler_saw_usr1 = 0;
    r = pselect(p[0] + 1, &rfds, NULL, NULL, &ts, &empty);
    dt_s = now() - t0;
    check("pselect returns EINTR immediately for an already-pending signal",
          r == -1 && errno == EINTR && dt_s < 0.5 && chld_calls == 1);
    check("handler runs with signal and sa_mask blocked, and sigreturn restores pre-wait mask",
          handler_saw_chld == 1 && handler_saw_usr1 == 1 &&
          is_blocked(SIGCHLD) == 1 && is_blocked(SIGUSR1) == 0);
    waitpid(pid, &status, 0);

    /* 3b. pselect with zero timeout and pending signal */
    chld_calls = 0;
    pid = fork();
    if (pid == 0)
        _exit(0);
    usleep(100000);
    FD_ZERO(&rfds);
    FD_SET(p[0], &rfds);
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    errno = 0;
    r = pselect(p[0] + 1, &rfds, NULL, NULL, &ts, &empty);
    check("pselect with zero timeout delivers a pending signal under swapped mask",
          r == -1 && errno == EINTR && chld_calls == 1 && is_blocked(SIGCHLD) == 1);
    waitpid(pid, &status, 0);

    /* 3c. pselect with a ready fd and pending signal: reports fd, leaves signal pending */
    chld_calls = 0;
    pid = fork();
    if (pid == 0)
        _exit(0);
    usleep(100000);
    char b = 'x';
    if (write(p[1], &b, 1) != 1)
        return 1;
    FD_ZERO(&rfds);
    FD_SET(p[0], &rfds);
    ts.tv_sec = 1;
    ts.tv_nsec = 0;
    r = pselect(p[0] + 1, &rfds, NULL, NULL, &ts, &empty);
    check("pselect with a ready fd returns ready count and restores mask",
          r == 1 && FD_ISSET(p[0], &rfds) && chld_calls == 0 &&
          is_blocked(SIGCHLD) == 1 && is_pending(SIGCHLD) == 1);
    if (read(p[0], &b, 1) != 1)
        return 1;
    /* Drain that pending SIGCHLD via pselect */
    FD_ZERO(&rfds);
    FD_SET(p[0], &rfds);
    ts.tv_sec = 1;
    ts.tv_nsec = 0;
    r = pselect(p[0] + 1, &rfds, NULL, NULL, &ts, &empty);
    waitpid(pid, &status, 0);

    /* 3d. pselect woken mid-wait by child exit (finite timeout) */
    chld_calls = 0;
    pid = fork();
    if (pid == 0) {
        usleep(200000);
        _exit(0);
    }
    FD_ZERO(&rfds);
    FD_SET(p[0], &rfds);
    ts.tv_sec = 5;
    ts.tv_nsec = 0;
    t0 = now();
    errno = 0;
    r = pselect(p[0] + 1, &rfds, NULL, NULL, &ts, &empty);
    dt_s = now() - t0;
    check("pselect with finite timeout wakes promptly on child exit",
          r == -1 && errno == EINTR && chld_calls == 1 &&
          dt_s >= 0.15 && dt_s < 1.5 && is_blocked(SIGCHLD) == 1);
    waitpid(pid, &status, 0);

    /* 3e. pselect with no timeout (GNU make job server path) */
    chld_calls = 0;
    pid = fork();
    if (pid == 0) {
        usleep(200000);
        _exit(0);
    }
    FD_ZERO(&rfds);
    FD_SET(p[0], &rfds);
    t0 = now();
    errno = 0;
    r = pselect(p[0] + 1, &rfds, NULL, NULL, NULL, &empty);
    dt_s = now() - t0;
    check("pselect with no timeout wakes promptly on child exit",
          r == -1 && errno == EINTR && chld_calls == 1 &&
          dt_s >= 0.15 && dt_s < 1.5 && is_blocked(SIGCHLD) == 1);
    waitpid(pid, &status, 0);

    /* 4a. ppoll with mask swap and no timeout */
    chld_calls = 0;
    pid = fork();
    if (pid == 0) {
        usleep(200000);
        _exit(0);
    }
    struct pollfd pfd = { .fd = p[0], .events = POLLIN, .revents = 0 };
    t0 = now();
    errno = 0;
    r = ppoll(&pfd, 1, NULL, &empty);
    dt_s = now() - t0;
    check("ppoll with no timeout wakes promptly on child exit",
          r == -1 && errno == EINTR && chld_calls == 1 &&
          dt_s >= 0.15 && dt_s < 1.5 && is_blocked(SIGCHLD) == 1);
    waitpid(pid, &status, 0);

    /* 4b. epoll_pwait with mask swap and no timeout */
    int ep = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = p[0] };
    epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
    chld_calls = 0;
    pid = fork();
    if (pid == 0) {
        usleep(200000);
        _exit(0);
    }
    struct epoll_event out_ev;
    t0 = now();
    errno = 0;
    r = epoll_pwait(ep, &out_ev, 1, -1, &empty);
    dt_s = now() - t0;
    check("epoll_pwait with no timeout wakes promptly on child exit",
          r == -1 && errno == EINTR && chld_calls == 1 &&
          dt_s >= 0.15 && dt_s < 1.5 && is_blocked(SIGCHLD) == 1);
    waitpid(pid, &status, 0);
    close(ep);

    /* 5. sigsuspend woken by child exit, including a tight SMP race loop */
    int susp_ok = 1;
    for (int i = 0; i < 16; i++) {
        chld_calls = 0;
        pid = fork();
        if (pid == 0) {
            if (i == 0)
                usleep(150000);
            _exit(0);
        }
        errno = 0;
        r = sigsuspend(&empty);
        if (r != -1 || errno != EINTR || chld_calls != 1 || is_blocked(SIGCHLD) != 1)
            susp_ok = 0;
        waitpid(pid, &status, 0);
    }
    check("sigsuspend wakes reliably across 16 fork/exit rounds and restores mask",
          susp_ok == 1);

    /* 6. Child stop (SIGSTOP) wakes parent waiting in pselect */
    chld_calls = 0;
    pid = fork();
    if (pid == 0) {
        usleep(150000);
        raise(SIGSTOP);
        _exit(0);
    }
    FD_ZERO(&rfds);
    FD_SET(p[0], &rfds);
    t0 = now();
    errno = 0;
    r = pselect(p[0] + 1, &rfds, NULL, NULL, NULL, &empty);
    dt_s = now() - t0;
    int stop_status = 0;
    int wp = waitpid(pid, &stop_status, WUNTRACED);
    kill(pid, SIGCONT);
    waitpid(pid, &status, 0);
    check("stopped child wakes parent pselect via SIGCHLD",
          r == -1 && errno == EINTR && chld_calls == 1 &&
          dt_s >= 0.10 && dt_s < 1.5 && wp == pid && WIFSTOPPED(stop_status));

    /* 7. What wait tells of how a child ended: one made to leave with each
     * code from 0 to 255 comes back as an exit with that code (the kernel
     * once told 128 and more as a death by a signal of that number less
     * 128), and one killed by a signal as killed by it */
    int wrong = 0;
    for (int code = 0; code < 256; code++) {
        pid = fork();
        if (pid == 0)
            _exit(code);
        if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
            WEXITSTATUS(status) != code)
            wrong++;
    }
    check("a child that leaves with each code from 0 to 255 comes back as an exit with that code",
          wrong == 0);
    const int sigs[] = { SIGHUP, SIGINT, SIGKILL, SIGSEGV, SIGTERM };
    int sig_wrong = 0;
    for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
        pid = fork();
        if (pid == 0) {
            signal(sigs[i], SIG_DFL);
            raise(sigs[i]);
            _exit(99);
        }
        if (waitpid(pid, &status, 0) != pid || !WIFSIGNALED(status) ||
            WTERMSIG(status) != sigs[i])
            sig_wrong++;
    }
    check("a child killed by a signal comes back as killed by that signal",
          sig_wrong == 0);

    /* 8. A call a signal cuts short returns -EINTR, and some calls are then
     * taken again, as Linux takes them (signal(7)).  SIGCHLD has stood
     * pending behind its mask since the children of 7 left */
    FD_ZERO(&rfds);
    FD_SET(p[0], &rfds);
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
    pselect(p[0] + 1, &rfds, NULL, NULL, &ts, &empty);

    usr1_calls = 0;
    pid = fork();
    if (pid == 0) {
        usleep(150000);
        kill(getppid(), SIGUSR1);
        _exit(0);
    }
    errno = 0;
    r = (int)read(p[0], &b, 1);
    check("read cut short by a handler without SA_RESTART fails with EINTR",
          r == -1 && errno == EINTR && usr1_calls == 1);
    waitpid(pid, &status, 0);

    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    usr1_calls = 0;
    pid = fork();
    if (pid == 0) {
        usleep(150000);
        kill(getppid(), SIGUSR1);
        usleep(150000);
        b = 'r';
        if (write(p[1], &b, 1) != 1)
            _exit(2);
        _exit(0);
    }
    errno = 0;
    r = (int)read(p[0], &b, 1);
    check("read cut short by a handler with SA_RESTART is taken again, and gives what is written after",
          r == 1 && b == 'r' && usr1_calls == 1);
    waitpid(pid, &status, 0);

    /* The reader is a child of this process, not a job of the shell, so its
     * stop is told to no one else.  It says through a pipe of its own what
     * its read gave: the byte, e for EINTR, x for anything else */
    int q[2];
    if (pipe(q) != 0)
        return 1;
    pid = fork();
    if (pid == 0) {
        char c = 'x';
        errno = 0;
        r = (int)read(p[0], &b, 1);
        if (r == 1)
            c = b;
        else if (r == -1 && errno == EINTR)
            c = 'e';
        if (write(q[1], &c, 1) != 1)
            _exit(2);
        _exit(0);
    }
    usleep(150000);
    kill(pid, SIGSTOP);
    wp = waitpid(pid, &status, WUNTRACED);
    usleep(100000);
    kill(pid, SIGCONT);
    usleep(100000);
    b = 's';
    if (write(p[1], &b, 1) != 1)
        return 1;
    char c2 = 0;
    r = (int)read(q[0], &c2, 1);
    check("read cut short by a stop is taken again when the process is continued",
          wp == pid && WIFSTOPPED(status) && r == 1 && c2 == 's');
    waitpid(pid, &status, 0);

    /* The waits a handler always has fail with EINTR, SA_RESTART or not.
     * What a reader that read nothing left in the pipe is read here, until
     * the pselect finds nothing ready and takes the SIGCHLD that is pending */
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_chld;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);
    FD_ZERO(&rfds);
    FD_SET(p[0], &rfds);
    while (pselect(p[0] + 1, &rfds, NULL, NULL, &ts, &empty) == 1) {
        if (read(p[0], &b, 1) != 1)
            return 1;
        FD_ZERO(&rfds);
        FD_SET(p[0], &rfds);
    }
    chld_calls = 0;
    pid = fork();
    if (pid == 0) {
        usleep(150000);
        _exit(0);
    }
    t0 = now();
    errno = 0;
    r = pselect(p[0] + 1, &rfds, NULL, NULL, NULL, &empty);
    dt_s = now() - t0;
    check("pselect cut short by a handler with SA_RESTART still fails with EINTR",
          r == -1 && errno == EINTR && chld_calls == 1 && dt_s >= 0.10 && dt_s < 1.5);
    waitpid(pid, &status, 0);

    /* 9. The group of the caller.  kill(0, sig) goes to every process of the
     * caller's group, the caller among them.  Until it did, it found no
     * process and answered ESRCH, and vim, which stops itself with
     * kill(0, SIGTSTP), went on as if nothing had come.  The child is a
     * group of its own, stopped as vim stops; it says through a pipe what
     * came of it: whether kill(0) answered 0, whether SIGTSTP was blocked
     * in the handler, and whether the handler for SIGCONT ran */
    errno = 0;
    r = kill(0, 0);
    check("kill(0, 0) finds the group of the caller", r == 0);
    int z[2];
    if (pipe(z) != 0)
        return 1;
    pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        struct sigaction st;
        char rep[3];
        in_suspend = 1;
        memset(&st, 0, sizeof st);
        st.sa_handler = on_cont;
        sigaction(SIGCONT, &st, NULL);
        memset(&st, 0, sizeof st);
        st.sa_handler = on_tstp_vim;
        st.sa_flags = SA_RESTART;
        sigaction(SIGTSTP, &st, NULL);
        rep[0] = kill(0, SIGTSTP) == 0 ? 'k' : 'K';
        rep[1] = (char)('0' + tstp_blocked);
        rep[2] = cont_calls == 1 ? 'c' : 'n';
        if (write(z[1], rep, 3) != 3)
            _exit(2);
        _exit(0);
    }
    setpgid(pid, pid);    /* the parent's side of the race, as a shell does */
    int stop_sig = 0, rz = 0, wp2 = 0;
    wp = waitpid(pid, &status, WUNTRACED);
    if (wp == pid && WIFSTOPPED(status))
        stop_sig = WSTOPSIG(status);
    kill(pid, SIGCONT);
    char zrep[3] = {0, 0, 0};
    rz = (int)read(z[0], zrep, 3);
    wp2 = waitpid(pid, &status, 0);
    check("a process stops itself as vim does: kill(0, SIGTSTP), taken in a handler that unblocks it, "
          "sets the default and raises it again, and is told by its SIGCONT handler",
          wp == pid && stop_sig == SIGTSTP && rz == 3 &&
          zrep[0] == 'k' && zrep[1] == '1' && zrep[2] == 'c' &&
          wp2 == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    /* Every process of the group hears it: a child in a group of its own and
     * a child of that child, and the kill(0, SIGUSR1) of the first comes to
     * the second too */
    int g[2];
    if (pipe(g) != 0)
        return 1;
    pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        pid_t second = fork();
        if (second == 0) {
            usr1_calls = 0;
            pause();
            char c = usr1_calls == 1 ? 'u' : 'U';
            if (write(g[1], &c, 1) != 1)
                _exit(2);
            _exit(0);
        }
        usr1_calls = 0;
        usleep(150000);
        kill(0, SIGUSR1);
        char c = usr1_calls == 1 ? 'a' : 'A';
        if (write(g[1], &c, 1) != 1)
            _exit(2);
        waitpid(second, &status, 0);
        _exit(0);
    }
    setpgid(pid, pid);
    char heard[2] = {0, 0};
    int got = 0;
    while (got < 2 && (r = (int)read(g[0], heard + got, 2 - got)) > 0)
        got += r;
    wp = waitpid(pid, &status, 0);
    check("kill(0, SIGUSR1) comes to every process of the group, the sender among them",
          got == 2 && ((heard[0] == 'u' && heard[1] == 'a') || (heard[0] == 'a' && heard[1] == 'u')) &&
          wp == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(g[0]);
    close(g[1]);

    /* A stop is the group's, and not the thread's: with the first stopped, the
     * thread asleep with every signal blocked is stopped too, whatever its
     * mask, and the parent is told once the whole group is; and the wait of
     * the sleeper is still there when the group is continued, to be taken
     * from by a signal of its set.  Until the others were stopped with it,
     * a vim stopped with Ctrl-Z had its helper thread running on, and the
     * shell's waitpid never said the job stopped.  The wait of the sleeper
     * has no end of its own: what would tell of the group stopped is the
     * stop of the sleeper, and not its going */
    if (pipe(h) != 0)
        return 1;
    t0 = now();
    pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        struct sigaction st;
        sigset_t usr2;
        pthread_t th;
        char c;
        in_suspend = 1;
        sigemptyset(&usr2);
        sigaddset(&usr2, SIGUSR2);
        pthread_sigmask(SIG_BLOCK, &usr2, NULL);    /* the sleeper's, not this thread's */
        memset(&st, 0, sizeof st);
        st.sa_handler = on_cont;
        sigaction(SIGCONT, &st, NULL);
        memset(&st, 0, sizeof st);
        st.sa_handler = on_tstp_vim;
        st.sa_flags = SA_RESTART;
        sigaction(SIGTSTP, &st, NULL);
        if (pthread_create(&th, NULL, sleeper, NULL) != 0)
            _exit(3);
        usleep(150000);
        kill(0, SIGTSTP);        /* stops here, in the handler, the sleeper with it */
        c = cont_calls == 1 ? 'c' : 'n';
        if (write(z[1], &c, 1) != 1)
            _exit(2);
        pthread_join(th, NULL);
        _exit(0);
    }
    setpgid(pid, pid);
    int tries = 0;
    do {
        wp = waitpid(pid, &status, WUNTRACED | WNOHANG);
        usleep(10000);
    } while (wp == 0 && (tries += 10) < 3000);
    stop_sig = (wp == pid && WIFSTOPPED(status)) ? WSTOPSIG(status) : 0;
    usleep(300000);
    kill(pid, SIGCONT);
    memset(zrep, 0, sizeof zrep);
    rz = (int)read(z[0], zrep, 1);        /* the first thread back from the stop */
    kill(pid, SIGUSR2);                   /* the sleeper's wait ends, by a signal of its set */
    int rh = (int)read(h[0], &zrep[1], 1);
    wp2 = waitpid(pid, &status, 0);
    printf("[note] waitpid(WUNTRACED) told of the stop after about %d ms\n", tries);
    check("a stop is the group's: beside the thread stopped by kill(0, SIGTSTP) the thread asleep in sigtimedwait with every signal blocked is stopped too, and the parent's waitpid(WUNTRACED) says so",
          wp == pid && stop_sig == SIGTSTP && tries < 3000);
    check("and when the group is continued the sleeper's wait is there as it was: a signal of its set is what ends it",
          rz == 1 && zrep[0] == 'c' && rh == 1 && zrep[1] == 's' &&
          wp2 == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(z[0]);
    close(z[1]);
    close(h[0]);
    close(h[1]);
    printf("== %s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
"""

JOB_MAKEFILE = """\
SHELL := /disk/bin/sh
JOBS := j01 j02 j03 j04 j05 j06 j07 j08 j09 j10 j11 j12

all: $(JOBS)

j%:
\t@/disk/bin/sleep 0.15
\t@echo $@ > /tmp/job-$@
"""


def build_disk(disk_path: str, sigtest_bin: str) -> None:
    """Minimal 32 MiB ext2 disk: sigtest, GNU make, dash, sleep and libc."""
    with tempfile.TemporaryDirectory(prefix="malix-sigdisk-") as root:
        for d in ("bin", "usr/bin", "lib/aarch64-linux-gnu", "jobtest"):
            os.makedirs(os.path.join(root, d), exist_ok=True)
        shutil.copy2(sigtest_bin, os.path.join(root, "bin/sigtest"))
        os.chmod(os.path.join(root, "bin/sigtest"), 0o755)
        shutil.copy2("/bin/dash", os.path.join(root, "bin/sh"))
        shutil.copy2("/bin/sleep", os.path.join(root, "bin/sleep"))
        shutil.copy2("/usr/bin/make", os.path.join(root, "usr/bin/make"))
        libc = os.path.realpath("/lib/aarch64-linux-gnu/libc.so.6")
        shutil.copy2(libc, os.path.join(root, "lib/aarch64-linux-gnu/libc.so.6"))
        mk_path = os.path.join(root, "jobtest/Makefile")
        with open(mk_path, "w") as f:
            f.write(JOB_MAKEFILE)
        os.utime(mk_path, (0, 0))
        run_path = os.path.join(root, "jobtest/run.sh")
        with open(run_path, "w") as f:
            f.write(
                "#!/disk/bin/sh\n"
                "/disk/usr/bin/make -C /disk/jobtest -j4\n"
                "rc=$?\n"
                "n=0\n"
                "for f in /tmp/job-j*; do [ -f \"$f\" ] && n=$((n+1)); done\n"
                "echo MKRC=$rc COUNT=$n\n"
            )
        os.chmod(run_path, 0o755)
        os.utime(run_path, (0, 0))

        subprocess.run(["dd", "if=/dev/zero", f"of={disk_path}", "bs=1M",
                        "count=32", "status=none"], check=True)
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
                    chunk = os.read(self.master_fd, 8192)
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


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2
    kernel_elf = os.path.abspath(sys.argv[1])
    if dt.compiler() is None:
        print("test-signals: the build container has no native gcc/libc6-dev "
              "(cross-architecture container); nothing to test")
        return 0

    workdir = tempfile.mkdtemp(prefix="malix-test-signals-")
    try:
        src = os.path.join(workdir, "sigtest.c")
        exe = os.path.join(workdir, "sigtest")
        disk = os.path.join(workdir, "signals.img")
        with open(src, "w") as f:
            f.write(SIGTEST_C)
        code, out, err = dt.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", src, "-o", exe])
        assert code == 0, f"failed to compile sigtest:\n{out}{err}"
        build_disk(disk, exe)

        for ncpus in (1, 4):
            vm = QemuSession(kernel_elf, disk, ncpus=ncpus)
            try:
                boot = vm.read_until("malix:/# ", timeout=30.0)
                assert "[ext2]" in boot, boot
                print(f"[pass] smp={ncpus}: boot with signal test disk")

                out = vm.run("/disk/bin/sigtest", timeout=30.0)
                clean = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", out)
                for line in clean.splitlines():
                    s = line.strip()
                    if s.startswith("[pass] ") or s.startswith("[fail] "):
                        print(f"{s[:7]}smp={ncpus}: {s[7:]}")
                assert "== PASS (0 failures)" in clean, f"sigtest failed (smp={ncpus}):\n{clean}"
                assert "unhandled syscall" not in vm.said(), (
                    f"unhandled syscall during sigtest (smp={ncpus}):\n{vm.said()[-2000:]}"
                )

                t0 = time.monotonic()
                mk = vm.run("/disk/bin/sh /disk/jobtest/run.sh", timeout=20.0)
                mk_s = time.monotonic() - t0
                assert "MKRC=0 COUNT=12" in mk, f"make -j4 failed (smp={ncpus}):\n{mk}"
                print(f"[pass] smp={ncpus}: GNU make -j4 ran 12 overlapping jobs in {mk_s:.2f}s")

                vm.poweroff()
                log = vm.said()
                assert "unhandled syscall" not in log, (
                    f"unhandled Linux syscall:\n{log[-2000:]}"
                )
                assert "PANIC" not in log and "KERNEL PANIC" not in log, log[-2000:]
                print(f"[pass] smp={ncpus}: clean poweroff with no unhandled syscalls")
            finally:
                vm.close()
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    print("test-signals: all tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
