#!/usr/bin/env python3
"""The timers of POSIX, and a signal that carries something.

Debian's vim makes a timer of POSIX at the first screen it draws, and arms
it for two seconds around its work; glibc answers timer_create with a thread
of its own that waits in rt_sigtimedwait for the timer's signal.  Neither
call was answered, and no signal could carry a value: a pending signal was a
bit and nothing more.

A thread keeps notes now: a signal sent with a value by rt_sigqueueinfo, the
signal of a timer, which says which timer and how many of its expiries went
without a signal; a handler that asks for siginfo and a sigtimedwait read
them.  The timers of POSIX live in one table of the kernel, a process's own,
told by an id: created with a clock, a signal, a value and a thread where
SIGEV_THREAD_ID says so; set with a time and an interval, in the clock's own
time where TIF_ABSTIME says so; read back with the time still; their overruns
counted while the signal before is out there; gone with timer_delete and with
the process.  rt_sigtimedwait takes a signal of a set, blocked or not, and
says which and what it carries; EAGAIN at the end of its time, EINTR cut
short by another.  A program of the build container's gcc, linked statically,
goes on a small disk and runs on Malix, asking for what POSIX and Linux
promise, through the calls themselves and through glibc's own timer_create,
helper thread included:

  1.  timer_create: what is EINVAL, a clock, a signal, a way of telling, a
      thread that is not one of the process; SIGEV_NONE; the table of 64 and
      one more.
  2.  One expiry after the time named; the signal with its code SI_TIMER,
      the id of its timer, no overrun and the value; the time still before,
      while it runs and after.
  3.  An interval: three signals a 40 ms apart, in order; what disarming
      tells back.
  4.  Overruns: with the signal blocked the expiries are counted, one signal
      is queued, and the signal and timer_getoverrun say the same count,
      which a settime clears.
  5.  TIF_ABSTIME, on the monotonic clock and on the clock of the day; a
      time in the past is now.
  6.  SIGEV_THREAD_ID: the signal comes to the one thread and to no other.
  7.  glibc's own timer_create, SIGEV_SIGNAL and SIGEV_THREAD with its
      helper thread, as vim uses it.
  8.  sigqueue: two signals queued in order with their values, the sender
      told; to a thread alone; a signo that is not the signal's, a code of
      the kernel's own, and a process that is not.
  9.  rt_sigtimedwait: its time ends with EAGAIN, a pending signal is taken
      at once, and another signal cuts it short with EINTR.
  10. timer_delete, and what it makes EINVAL; a timer dies with its process.

Runs inside the build container:  make test-posixtimer
  or directly:  python3 scripts/test_posixtimer.py <build/malix.elf>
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
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TIF_ABSTIME 1

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* the name of what a call answered: ok, or the error */
static const char *ans(int rc) {
    if (rc == 0) return "ok";
    switch (errno) {
    case EAGAIN: return "EAGAIN";
    case EINTR:  return "EINTR";
    case EINVAL: return "EINVAL";
    case EPERM:  return "EPERM";
    case ESRCH:  return "ESRCH";
    case ENOMEM: return "ENOMEM";
    case ENOSYS: return "ENOSYS";
    default:     return "other";
    }
}

#define TRY(name, call) do { \
    errno = 0; \
    int r_ = (int)(call); \
    printf("%s: %s\n", name, ans(r_)); \
} while (0)

static int sys_timer_create(int clock, const struct sigevent *ev, int *id) {
    return (int)syscall(SYS_timer_create, clock, ev, id);
}
static int sys_timer_settime(int id, int flags, const struct itimerspec *nu, struct itimerspec *old) {
    return (int)syscall(SYS_timer_settime, id, flags, nu, old);
}
static int sys_timer_gettime(int id, struct itimerspec *cur) {
    return (int)syscall(SYS_timer_gettime, id, cur);
}
static int sys_timer_getoverrun(int id) {
    return (int)syscall(SYS_timer_getoverrun, id);
}
static int sys_timer_delete(int id) {
    return (int)syscall(SYS_timer_delete, id);
}
static int sys_tgsigqueueinfo(pid_t tgid, pid_t tid, int sig, siginfo_t *si) {
    return (int)syscall(SYS_rt_tgsigqueueinfo, tgid, tid, sig, si);
}

static struct itimerspec spec(long ms_value, long ms_interval) {
    struct itimerspec s;
    s.it_value.tv_sec = 0;
    s.it_value.tv_nsec = ms_value * 1000000L;
    s.it_interval.tv_sec = 0;
    s.it_interval.tv_nsec = ms_interval * 1000000L;
    return s;
}

/* a signal of SET waited for, for at most MS: how many milliseconds it took,
   and what came with it */
/* timer_settime with the times in milliseconds */
static int set_ms(int id, int flags, long value_ms, long iv_ms, struct itimerspec *old) {
    struct itimerspec nu = spec(value_ms, iv_ms);
    return sys_timer_settime(id, flags, &nu, old);
}

static siginfo_t wait_for(const sigset_t *set, long ms, int *rc, long *took) {
    siginfo_t info;
    memset(&info, 0, sizeof info);
    long t0 = now_ms();
    errno = 0;
    *rc = sigtimedwait(set, &info, ms < 0 ? NULL : & (struct timespec){ms / 1000, (ms % 1000) * 1000000L});
    *took = now_ms() - t0;
    return info;
}

static void all_but_stop(sigset_t *set) {
    sigfillset(set);
    sigdelset(set, SIGKILL);
    sigdelset(set, SIGSTOP);
}

static volatile int handler_ran;
static void on_usr1(int sig) {
    (void)sig;
    handler_ran++;
}

/* the thread a SIGEV_THREAD_ID timer comes to */
static volatile pid_t waiter_tid;
static volatile int waiter_got;
static volatile long waiter_code;
static volatile unsigned long waiter_value;
static void *waiter(void *arg) {
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    waiter_tid = (pid_t)syscall(SYS_gettid);
    for (int i = 0; i < 20 && !waiter_got; i++) {
        int rc;
        long took;
        siginfo_t info = wait_for(&set, 200, &rc, &took);
        if (rc == SIGUSR2) {
            waiter_code = info.si_code;
            waiter_value = (unsigned long)info.si_value.sival_ptr;
            waiter_got = 1;
        } else {
            printf("waiter: sigtimedwait said %d, %s\n", rc, ans(rc));
        }
    }
    return arg;
}

/* the callback of glibc's SIGEV_THREAD */
static volatile int callback_ran;
static volatile unsigned long callback_value;
static void callback(union sigval v) {
    callback_ran++;
    callback_value = (unsigned long)v.sival_ptr;
}

int main(void) {
    int marker, a, b, c;
    int id = -1, id_none = -1, id_rt = -1, idt = -1, id_new;
    struct sigevent ev;
    struct itimerspec old, cur;
    sigset_t set, usr1, usr2, alrm, blocked;
    struct sigaction sa;

    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    sigemptyset(&alrm);
    sigaddset(&alrm, SIGALRM);
    all_but_stop(&set);

    /* --- 1. creation */
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = SIGUSR1;
    ev.sigev_value.sival_ptr = &marker;
    TRY("create on the monotonic clock, SIGEV_SIGNAL SIGUSR1", sys_timer_create(CLOCK_MONOTONIC, &ev, &id));
    printf("the id: %d\n", id);
    TRY("create on a clock that is none", sys_timer_create(99, &ev, &id_new));
    ev.sigev_signo = 0;
    TRY("create with the signal 0", sys_timer_create(CLOCK_MONOTONIC, &ev, &id_new));
    ev.sigev_signo = 65;
    TRY("create with the signal 65", sys_timer_create(CLOCK_MONOTONIC, &ev, &id_new));
    ev.sigev_signo = SIGKILL;
    TRY("create with SIGKILL", sys_timer_create(CLOCK_MONOTONIC, &ev, &id_new));
    ev.sigev_signo = SIGUSR1;
    ev.sigev_notify = 5;
    TRY("create with a way of telling that is none", sys_timer_create(CLOCK_MONOTONIC, &ev, &id_new));
    ev.sigev_notify = SIGEV_THREAD_ID;
    ev._sigev_un._tid = 999999;
    TRY("create for a thread that is not one of the process", sys_timer_create(CLOCK_MONOTONIC, &ev, &id_new));
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_NONE;
    TRY("create SIGEV_NONE", sys_timer_create(CLOCK_MONOTONIC, &ev, &id_none));
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = SIGUSR1;
    ev.sigev_value.sival_ptr = &marker;
    TRY("create on the clock of the day", sys_timer_create(CLOCK_REALTIME, &ev, &id_rt));
    cur = spec(-1, -1);
    sys_timer_gettime(id, &cur);
    printf("gettime before any set: %ld %ld\n", cur.it_value.tv_nsec / 1000000L, cur.it_interval.tv_nsec / 1000000L);
    printf("getoverrun before any: %d\n", sys_timer_getoverrun(id));

    /* --- 2. one expiry */
    old = spec(-1, -1);
    TRY("set once for 60 ms", set_ms(id, 0, 60, 0, &old));
    printf("what setting told back: %ld %ld\n", old.it_value.tv_nsec / 1000000L, old.it_interval.tv_nsec / 1000000L);
    int rc;
    long took;
    siginfo_t info = wait_for(&usr1, 500, &rc, &took);
    printf("once: %d %d %d %d %d %ld\n", rc, info.si_code, info.si_timerid == id,
           info.si_overrun, info.si_value.sival_ptr == &marker, took);
    cur = spec(-1, -1);
    sys_timer_gettime(id, &cur);
    printf("gettime after it fired: %ld %ld\n", cur.it_value.tv_nsec / 1000000L, cur.it_interval.tv_nsec / 1000000L);

    /* --- 3. an interval */
    TRY("set every 40 ms", set_ms(id, 0, 40, 40, &old));
    long t0 = now_ms();
    long gaps[3];
    int good = 1;
    for (int i = 0; i < 3; i++) {
        siginfo_t inf = wait_for(&usr1, 500, &rc, &took);
        gaps[i] = now_ms();
        good = good && rc == SIGUSR1 && inf.si_code == SI_TIMER && inf.si_value.sival_ptr == &marker;
    }
    printf("interval: %d %ld %ld %ld\n", good, gaps[0] - t0, gaps[1] - gaps[0], gaps[2] - gaps[1]);
    sys_timer_gettime(id, &cur);
    printf("gettime while it runs: %ld %ld\n", cur.it_value.tv_nsec / 1000000L, cur.it_interval.tv_nsec / 1000000L);
    TRY("disarm", set_ms(id, 0, 0, 0, &old));
    printf("what disarming told back: %d %ld\n", old.it_value.tv_nsec / 1000000L <= 40000000L,
           old.it_interval.tv_nsec / 1000000L);
    wait_for(&usr1, 120, &rc, &took);
    printf("after disarm a wait of 120 ms: %s\n", ans(rc));

    /* --- 4. overruns: the signal blocked, the expiries counted */
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    sigprocmask(SIG_BLOCK, &blocked, NULL);
    TRY("set every 30 ms, the signal blocked", set_ms(id, 0, 30, 30, &old));
    long s0 = now_ms();
    struct timespec nap = {0, 110000000L};
    nanosleep(&nap, NULL);
    long slept = now_ms() - s0;
    info = wait_for(&usr1, 200, &rc, &took);
    int counted = sys_timer_getoverrun(id);
    TRY("set again", set_ms(id, 0, 0, 0, &old));
    int second_rc;
    wait_for(&usr1, 80, &second_rc, &took);
    printf("overruns: %d %d %d %s %d %ld\n", rc, info.si_code == SI_TIMER, info.si_overrun, ans(second_rc),
           counted, slept);
    printf("getoverrun after a set: %d\n", sys_timer_getoverrun(id));
    sigprocmask(SIG_UNBLOCK, &blocked, NULL);

    /* --- 5. absolute times */
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    struct itimerspec abs = { {0, 0}, {now.tv_sec, now.tv_nsec + 60000000L} };
    if (abs.it_value.tv_nsec >= 1000000000L) {
        abs.it_value.tv_sec++;
        abs.it_value.tv_nsec -= 1000000000L;
    }
    TRY("set to a time of the monotonic clock, 60 ms off", sys_timer_settime(id, TIF_ABSTIME, &abs, &old));
    info = wait_for(&usr1, 500, &rc, &took);
    printf("absolute, monotonic: %d %ld\n", rc, took);
    /* the epoch of the monotonic clock is the boot: a time gone by */
    abs.it_value.tv_sec = 0;
    abs.it_value.tv_nsec = 0;
    TRY("set to a time of the clock gone by", sys_timer_settime(id, TIF_ABSTIME, &abs, &old));
    info = wait_for(&usr1, 500, &rc, &took);
    printf("absolute in the past: %d %ld\n", rc, took);
    clock_gettime(CLOCK_REALTIME, &now);
    abs.it_value.tv_sec = now.tv_sec;
    abs.it_value.tv_nsec = now.tv_nsec + 60000000L;
    if (abs.it_value.tv_nsec >= 1000000000L) {
        abs.it_value.tv_sec++;
        abs.it_value.tv_nsec -= 1000000000L;
    }
    TRY("set the clock of the day's timer to a time 60 ms off", sys_timer_settime(id_rt, TIF_ABSTIME, &abs, &old));
    info = wait_for(&usr1, 500, &rc, &took);
    printf("absolute, the clock of the day: %d %ld\n", rc, took);

    /* --- 6. SIGEV_THREAD_ID */
    sigprocmask(SIG_BLOCK, &usr2, NULL);
    pthread_t th;
    pthread_create(&th, NULL, waiter, NULL);
    for (int i = 0; i < 200 && waiter_tid == 0; i++) {
        struct timespec t = {0, 2000000L};
        nanosleep(&t, NULL);
    }
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_THREAD_ID;
    ev.sigev_signo = SIGUSR2;
    ev.sigev_value.sival_ptr = &a;
    ev._sigev_un._tid = waiter_tid;
    TRY("create for the one thread, SIGUSR2", sys_timer_create(CLOCK_MONOTONIC, &ev, &idt));
    TRY("set it once for 40 ms", set_ms(idt, 0, 40, 0, &old));
    for (int i = 0; i < 200 && !waiter_got; i++) {
        struct timespec t = {0, 2000000L};
        nanosleep(&t, NULL);
    }
    pthread_join(th, NULL);
    printf("the thread: %d %ld %d\n", waiter_got, waiter_code, waiter_value == (unsigned long)&a);
    wait_for(&usr2, 80, &rc, &took);
    printf("the same signal to the main thread: %s\n", ans(rc));

    /* --- 7. glibc's own timer_create */
    timer_t tg = (timer_t)-1;
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = SIGALRM;
    ev.sigev_value.sival_ptr = &b;
    errno = 0;
    int g = timer_create(CLOCK_MONOTONIC, &ev, &tg);
    printf("glibc timer_create, SIGEV_SIGNAL: %s\n", ans(g));
    struct itimerspec g40 = spec(50, 0);
    errno = 0;
    g = timer_settime(tg, 0, &g40, NULL);
    printf("glibc timer_settime: %s\n", ans(g));
    info = wait_for(&alrm, 500, &rc, &took);
    printf("glibc SIGEV_SIGNAL, the signal: %d %d %d %ld\n", rc, info.si_code == SI_TIMER,
           info.si_value.sival_ptr == &b, took);
    timer_t tt = (timer_t)-1;
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_THREAD;
    ev.sigev_value.sival_ptr = &c;
    ev.sigev_notify_function = callback;
    errno = 0;
    g = timer_create(CLOCK_MONOTONIC, &ev, &tt);
    printf("glibc timer_create, SIGEV_THREAD: %s\n", ans(g));
    struct itimerspec t40 = spec(40, 0);
    errno = 0;
    g = timer_settime(tt, 0, &t40, NULL);
    printf("glibc timer_settime for it: %s\n", ans(g));
    for (int i = 0; i < 150 && !callback_ran; i++) {
        struct timespec t = {0, 2000000L};
        nanosleep(&t, NULL);
    }
    printf("the callback: %d %d\n", callback_ran, callback_value == (unsigned long)&c);
    timer_delete(tg);
    timer_delete(tt);

    /* --- 8. sigqueue: blocked first, for their default is to end the process */
    sigset_t rt, rt6;
    sigemptyset(&rt);
    sigaddset(&rt, SIGRTMIN + 5);
    sigemptyset(&rt6);
    sigaddset(&rt6, SIGRTMIN + 6);
    sigprocmask(SIG_BLOCK, &rt, NULL);
    sigprocmask(SIG_BLOCK, &rt6, NULL);
    TRY("sigqueue to the process, the first", sigqueue(getpid(), SIGRTMIN + 5, (union sigval)(void *)&a));
    TRY("sigqueue to the process, the second", sigqueue(getpid(), SIGRTMIN + 5, (union sigval)(void *)&b));
    info = wait_for(&rt, 200, &rc, &took);
    printf("the first: %d %d %d %d %d\n", rc, info.si_code == SI_QUEUE, info.si_pid == getpid(),
           info.si_uid == 0, info.si_value.sival_ptr == &a);
    info = wait_for(&rt, 200, &rc, &took);
    printf("the second: %d %d\n", rc, info.si_value.sival_ptr == &b);
    wait_for(&rt, 60, &rc, &took);
    printf("a third: %s\n", ans(rc));
    siginfo_t si;
    memset(&si, 0, sizeof si);
    si.si_signo = SIGRTMIN + 6;
    si.si_code = SI_QUEUE;
    si.si_value.sival_ptr = &c;
    TRY("tgsigqueue to its own thread", sys_tgsigqueueinfo(getpid(), (pid_t)syscall(SYS_gettid), SIGRTMIN + 6, &si));
    info = wait_for(&rt6, 200, &rc, &took);
    printf("the thread's own: %d %d\n", rc, info.si_value.sival_ptr == &c);
    memset(&si, 0, sizeof si);
    si.si_signo = SIGRTMIN + 5;
    si.si_code = SI_QUEUE;
    TRY("sigqueue with another signo in the info", syscall(SYS_rt_sigqueueinfo, getpid(), SIGRTMIN + 6, &si));
    TRY("sigqueue with a code of the kernel's own", ({
        si.si_code = SI_TIMER;
        syscall(SYS_rt_sigqueueinfo, getpid(), SIGRTMIN + 5, &si);
    }));
    TRY("sigqueue the signal 0", sigqueue(getpid(), 0, (union sigval)(void *)&c));
    TRY("sigqueue to a process that is not", sigqueue(999999, SIGRTMIN + 5, (union sigval)(void *)&c));

    /* --- 9. rt_sigtimedwait */
    wait_for(&rt6, 80, &rc, &took);
    printf("a wait of 80 ms ends: %s %ld\n", ans(rc), took);
    TRY("a signal sent with the signal blocked", ({
        sigprocmask(SIG_BLOCK, &rt, NULL);
        sigqueue(getpid(), SIGRTMIN + 5, (union sigval)(void *)&a);
    }));
    info = wait_for(&rt, 0, &rc, &took);
    printf("taken at once: %d %ld\n", rc, took);
    sigprocmask(SIG_UNBLOCK, &rt, NULL);
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    sigset_t term;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    TRY("set once for 40 ms, a signal with a handler", set_ms(id_rt, 0, 40, 0, &old));
    wait_for(&term, 500, &rc, &took);
    printf("cut short by another signal: %s %d %ld\n", ans(rc), handler_ran, took);

    /* --- 10. delete, and death */
    TRY("timer_delete", sys_timer_delete(id));
    TRY("settime of a timer deleted", set_ms(id, 0, 10, 0, &old));
    TRY("gettime of a timer deleted", sys_timer_gettime(id, &cur));
    errno = 0;
    int ov = sys_timer_getoverrun(id);
    printf("getoverrun of a timer deleted: %s\n", ans(ov));
    TRY("timer_delete twice", sys_timer_delete(id));
    sigprocmask(SIG_BLOCK, &usr1, NULL);
    pid_t child = fork();
    if (child == 0) {
        memset(&ev, 0, sizeof ev);
        ev.sigev_notify = SIGEV_SIGNAL;
        ev.sigev_signo = SIGUSR1;
        int dc;
        sys_timer_create(CLOCK_MONOTONIC, &ev, &dc);
        set_ms(dc, 0, 20, 20, &old);
        _exit(0);
    }
    int st;
    waitpid(child, &st, 0);
    wait_for(&usr1, 120, &rc, &took);
    printf("a timer of a process gone: %s\n", ans(rc));
    sigprocmask(SIG_UNBLOCK, &usr1, NULL);
    /* three of the process's timers are alive: the table takes 61 more */
    memset(&ev, 0, sizeof ev);
    ev.sigev_notify = SIGEV_SIGNAL;
    ev.sigev_signo = SIGUSR1;
    int made = 0;
    const char *full = "other";
    for (;;) {
        errno = 0;
        if (sys_timer_create(CLOCK_MONOTONIC, &ev, &id_new) == 0) {
            made++;
            continue;
        }
        full = ans(-1);
        break;
    }
    printf("the table: %d %s\n", made, full);
    /* --- SIGEV_NONE sends nothing, and its time runs */
    TRY("set the SIGEV_NONE timer for 30 ms", set_ms(id_none, 0, 30, 0, &old));
    nap.tv_nsec = 80000000L;
    nanosleep(&nap, NULL);
    wait_for(&set, 40, &rc, &took);
    printf("SIGEV_NONE: %s\n", ans(rc));
    sys_timer_gettime(id_none, &cur);
    printf("gettime of SIGEV_NONE after: %ld\n", cur.it_value.tv_nsec / 1000000L);
    printf("witness done\n");
    return 0;
}
"""

NUMS = re.compile(r"^-?\d+$")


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

    work = tempfile.mkdtemp(prefix="malix-posixtimer-")
    sess = None
    try:
        # the program, built by the container's gcc, static: it needs no library on the disk
        src = os.path.join(work, "timerw.c")
        with open(src, "w") as f:
            f.write(TEST_C.lstrip("\n"))
        prog = os.path.join(work, "timerw")
        rc, out, err = dt.run(["gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-static",
                               "-pthread", "-o", prog, src])
        assert rc == 0, f"gcc did not build the program:\n{out}{err}"
        disk = os.path.join(work, "disk.img")
        make_disk(disk, [(prog, "w/timerw")])
        sess = dt.QemuDiskSession(elf, disk)
        boot = sess.read_until("malix:/# ", 30.0)
        check("[ext2] mounted /disk" in boot and "[KERNEL PANIC]" not in boot,
              "boot: the disk is mounted", boot[-1500:])

        out = said(sess.run("/disk/w/timerw", timeout=180.0))
        # what each line says, by its name: the name runs to the last colon
        lines = dict((k.strip(), v.strip()) for k, v in
                     (l.rsplit(":", 1) for l in out.splitlines() if ": " in l))
        print(out, flush=True)

        def is_(name, want):
            return lines.get(name) == want

        def nums(name):
            """the integers a line says, or None"""
            text = lines.get(name, "")
            parts = text.split()
            if not parts or not all(NUMS.match(p) for p in parts):
                return None
            return [int(p) for p in parts]

        # --- 1
        check(is_("create on the monotonic clock, SIGEV_SIGNAL SIGUSR1", "ok") and (nums("the id") or [0])[0] > 0,
              "a timer is made on the monotonic clock, and told by an id", lines)
        check(is_("create on a clock that is none", "EINVAL") and is_("create with the signal 0", "EINVAL")
              and is_("create with the signal 65", "EINVAL") and is_("create with SIGKILL", "EINVAL")
              and is_("create with a way of telling that is none", "EINVAL")
              and is_("create for a thread that is not one of the process", "EINVAL"),
              "a clock that is none, the signal 0 or 65, SIGKILL, a way of telling that is none and a thread that is not one of the process are EINVAL", lines)
        check(is_("create SIGEV_NONE", "ok") and is_("create on the clock of the day", "ok")
              and nums("gettime before any set") == [0, 0] and is_("getoverrun before any", "0"),
              "SIGEV_NONE is made, and a timer on the clock of the day; before any set its time is none and no expiry was counted", lines)

        # --- 2
        check(is_("set once for 60 ms", "ok") and nums("what setting told back") == [0, 0],
              "a timer is set once for 60 ms, and told back as set to nothing before", lines)
        once = nums("once")
        check(once is not None and once[0] == 10 and once[1:5] == [-2, 1, 0, 1] and 50 <= once[5] <= 150,
              f"after the time SIGUSR1 is taken: its code SI_TIMER, the id of its timer, no overrun, its value, in {once[5] if once else '?'} ms", lines)
        check(nums("gettime after it fired") == [0, 0], "and the time still is none after it fired", lines)

        # --- 3
        iv = nums("interval")
        check(is_("set every 40 ms", "ok") and iv is not None and iv[0] == 1 and all(30 <= g <= 110 for g in iv[1:])
              and nums("gettime while it runs") is not None and nums("gettime while it runs")[1] == 40
              and 0 <= nums("gettime while it runs")[0] <= 40,
              f"an interval of 40 ms: three signals, each with its code and value, {iv[1:] if iv else '?'} ms apart; while it runs the time still is at most 40 ms and the interval 40", lines)
        back = nums("what disarming told back")
        check(is_("disarm", "ok") and back == [1, 40] and is_("after disarm a wait of 120 ms", "EAGAIN"),
              "disarming tells the time still and the interval back, and nothing comes after it", lines)

        # --- 4
        ovtext = lines.get("overruns", "").split()
        ov = [int(x) for x in ovtext[:3] + ovtext[4:]] if len(ovtext) == 6 and ovtext[3] == "EAGAIN" else None
        check(is_("set every 30 ms, the signal blocked", "ok") and ov is not None and ov[0] == 10 and ov[1] == 1
              and 1 <= ov[2] <= 3 and ov[2] == ov[3] and ov[2] <= ov[4] // 30
              and is_("getoverrun after a set", "0"),
              f"with the signal blocked {ov[4] if ov else '?'} ms, the expiries that went without a signal are {ov[2] if ov else '?'}: one signal is queued, saying that count, timer_getoverrun says the same, and a set clears it", lines)

        # --- 5
        ab = nums("absolute, monotonic")
        past = nums("absolute in the past")
        abr = nums("absolute, the clock of the day")
        check(is_("set to a time of the monotonic clock, 60 ms off", "ok") and ab is not None and ab[0] == 10 and 50 <= ab[1] <= 150,
              f"an absolute time of the monotonic clock, 60 ms off, fires in {ab[1] if ab else '?'} ms", lines)
        check(is_("set to a time of the clock gone by", "ok") and past is not None and past[0] == 10 and past[1] <= 25,
              f"and one in the past at once, in {past[1] if past else '?'} ms", lines)
        check(is_("set the clock of the day's timer to a time 60 ms off", "ok") and abr is not None and abr[0] == 10 and 50 <= abr[1] <= 150,
              f"the same on the clock of the day: {abr[1] if abr else '?'} ms", lines)

        # --- 6
        th = nums("the thread")
        check(is_("create for the one thread, SIGUSR2", "ok") and is_("set it once for 40 ms", "ok")
              and th == [1, -2, 1] and is_("the same signal to the main thread", "EAGAIN"),
              "SIGEV_THREAD_ID: the one thread takes SIGUSR2 with its code and value, and the main thread does not", lines)

        # --- 7
        gs = nums("glibc SIGEV_SIGNAL, the signal")
        check(is_("glibc timer_create, SIGEV_SIGNAL", "ok") and is_("glibc timer_settime", "ok")
              and gs is not None and gs[0] == 14 and gs[1:3] == [1, 1] and 40 <= gs[3] <= 150,
              f"glibc's own timer_create and timer_settime, SIGEV_SIGNAL: SIGALRM comes with its code and value in {gs[3] if gs else '?'} ms", lines)
        cb = nums("the callback")
        check(is_("glibc timer_create, SIGEV_THREAD", "ok") and is_("glibc timer_settime for it", "ok") and cb == [1, 1],
              "and SIGEV_THREAD: glibc's helper thread waits in rt_sigtimedwait for the timer and runs the callback once, with the value", lines)

        # --- 8
        first = nums("the first")
        check(is_("sigqueue to the process, the first", "ok") and is_("sigqueue to the process, the second", "ok")
              and first == [39, 1, 1, 1, 1] and nums("the second") == [39, 1] and is_("a third", "EAGAIN"),
              "sigqueue twice: both are queued and taken in order with their values, SI_QUEUE, the sender and its user told, and there is no third", lines)
        check(is_("tgsigqueue to its own thread", "ok") and nums("the thread's own") == [40, 1],
              "rt_tgsigqueueinfo to a thread of the process comes to it with its value", lines)
        check(is_("sigqueue with another signo in the info", "EINVAL") and is_("sigqueue with a code of the kernel's own", "EPERM")
              and is_("sigqueue the signal 0", "EINVAL") and is_("sigqueue to a process that is not", "ESRCH"),
              "an info of another signo is EINVAL, a code of the kernel's own EPERM, the signal 0 EINVAL, a process that is not ESRCH", lines)

        # --- 9
        wtext = lines.get("a wait of 80 ms ends", "").split()
        w = [int(wtext[1])] if len(wtext) == 2 and wtext[0] == "EAGAIN" else None
        atonce = nums("taken at once")
        cut = lines.get("cut short by another signal", "").split()
        check(w is not None and 70 <= w[0] <= 200,
              f"a wait for nothing ends with EAGAIN after {w[0] if w else '?'} ms of the 80 asked", lines)
        check(is_("a signal sent with the signal blocked", "ok") and atonce is not None and atonce[0] == 39 and atonce[1] <= 20,
              "a signal blocked, pending, is taken by sigtimedwait at once", lines)
        check(len(cut) == 3 and cut[0] == "EINTR" and cut[1] == "1" and 30 <= int(cut[2]) <= 120,
              f"another signal, with a handler, comes {cut[2] if len(cut) == 3 else '?'} ms into the wait: it is cut short with EINTR and its handler runs", lines)

        # --- 10
        check(is_("timer_delete", "ok") and is_("settime of a timer deleted", "EINVAL")
              and is_("gettime of a timer deleted", "EINVAL") and is_("getoverrun of a timer deleted", "EINVAL")
              and is_("timer_delete twice", "EINVAL"),
              "timer_delete, and after it every call of the timer is EINVAL, the delete again too", lines)
        check(is_("a timer of a process gone", "EAGAIN"), "a timer dies with its process: nothing of it comes to the parent", lines)
        check(lines.get("the table") == "61 ENOMEM",
              "the table holds 64 timers: 61 more are made beside the three alive, and then ENOMEM", lines)
        check(is_("set the SIGEV_NONE timer for 30 ms", "ok") and is_("SIGEV_NONE", "EAGAIN")
              and nums("gettime of SIGEV_NONE after") == [0],
              "SIGEV_NONE sends nothing, and its time runs all the same", lines)
        check("witness done" in out, "the witness came to its end", out[-600:])

        sess.check_kernel_log("the POSIX timers")
        print("[pass] the kernel answered every call the witness made, without a word")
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
    print("\nthe timers of POSIX on Malix: all tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
