#!/usr/bin/env python3
"""The interval timers of a process: setitimer, getitimer and their signals.

setitimer was not answered by the kernel.  git sets the real timer of its
process to go off every second, for the line of its progress to move while it
works, and took the silence and went on.  Here a program of the build
container's gcc, linked statically, goes on a disk with Debian's toolchain and
runs on Malix.  It sets each of the three timers, asks getitimer what it set,
and counts the signals that come:

  1.  The real timer: set to half a second and again every fifth of a second,
      getitimer tells 0.500000 and 0.200000; three SIGALRM come in a second of
      sleep; set to zero, with what was there told back, and none comes after.
  2.  The virtual timer: it counts the ticks the process runs, and a busy
      third of a second at fifty milliseconds brings some; the same timer
      brings none to a process that sleeps.
  3.  The profiling timer, the same way.
  4.  A timer that is not one of the three is EINVAL, and a time Linux takes
      not; a child is killed by a timer with nothing to take SIGALRM; and a
      child starts with no timer, its parent's going off beside it.

Runs inside the build container:  make test-itimer
  or directly:  python3 scripts/test_itimer.py <build/malix.elf>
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
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t alarms_n, vtalrms, profs;

static void count(int sig) {
    if (sig == SIGALRM) alarms_n++;
    else if (sig == SIGVTALRM) vtalrms++;
    else if (sig == SIGPROF) profs++;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* asleep for S seconds, whole: a signal whose handler runs does not end the
 * sleep, as sleep does and nanosleep alone does */
static void sleep_whole(double s) {
    struct timespec left = { .tv_sec = (time_t)s, .tv_nsec = (long)((s - (double)(time_t)s) * 1e9) };
    while (nanosleep(&left, &left) == -1 && errno == EINTR) {
        continue;
    }
}

/* busy for S seconds: the process runs the whole time */
static void run_for(double s) {
    double end = now_s() + s;
    volatile unsigned long x = 0;
    while (now_s() < end) {
        x++;
    }
}

static void take(int sig) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = count;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, NULL);
}

static struct itimerval of(double value, double interval) {
    struct itimerval it;
    memset(&it, 0, sizeof it);
    it.it_value.tv_sec = (time_t)value;
    it.it_value.tv_usec = (suseconds_t)((value - (double)(time_t)value) * 1e6);
    it.it_interval.tv_sec = (time_t)interval;
    it.it_interval.tv_usec = (suseconds_t)((interval - (double)(time_t)interval) * 1e6);
    return it;
}

static void say(const char *what, struct itimerval *it) {
    printf("%s: %ld.%06ld every %ld.%06ld\n", what,
           (long)it->it_value.tv_sec, (long)it->it_value.tv_usec,
           (long)it->it_interval.tv_sec, (long)it->it_interval.tv_usec);
}

int main(void) {
    struct itimerval it, old, off;
    memset(&off, 0, sizeof off);
    take(SIGALRM);
    take(SIGVTALRM);
    take(SIGPROF);

    /* --- the real timer */
    getitimer(ITIMER_REAL, &it);
    say("real before any", &it);
    it = of(0.5, 0.2);
    printf("setitimer real: %d\n", setitimer(ITIMER_REAL, &it, NULL) == 0);
    getitimer(ITIMER_REAL, &it);
    say("real after set", &it);
    sleep_whole(1.0);
    printf("real alarms in 1 s: %d\n", (int)alarms_n);
    int rc = setitimer(ITIMER_REAL, &off, &old);
    printf("setitimer off: %d, old value left %ld usec\n", rc == 0, (long)old.it_value.tv_usec);
    int before = alarms_n;
    sleep_whole(0.3);
    printf("real alarms after off: %d\n", (int)alarms_n - before);

    /* --- the virtual timer: counts the ticks the process runs */
    it = of(0.05, 0.05);
    printf("setitimer virtual: %d\n", setitimer(ITIMER_VIRTUAL, &it, NULL) == 0);
    run_for(0.3);
    printf("virtual running: %d\n", (int)vtalrms);
    vtalrms = 0;
    sleep_whole(0.2);
    printf("virtual sleeping: %d\n", (int)vtalrms);
    setitimer(ITIMER_VIRTUAL, &off, NULL);

    /* --- the profiling timer, the same way */
    it = of(0.05, 0.05);
    printf("setitimer profiling: %d\n", setitimer(ITIMER_PROF, &it, NULL) == 0);
    run_for(0.3);
    printf("profiling running: %d\n", (int)profs);
    setitimer(ITIMER_PROF, &off, NULL);

    /* --- what is refused */
    it = of(0.1, 0);
    errno = 0;
    printf("bad which: %d\n", setitimer(3, &it, NULL) == -1 && errno == EINVAL);
    it.it_value.tv_usec = 2000000;
    errno = 0;
    printf("bad time: %d\n", setitimer(ITIMER_REAL, &it, NULL) == -1 && errno == EINVAL);

    /* --- with nothing to take it, SIGALRM kills, as a signal does by default */
    pid_t pid = fork();
    if (pid == 0) {
        it = of(0.05, 0);
        signal(SIGALRM, SIG_DFL);
        setitimer(ITIMER_REAL, &it, NULL);
        sleep_whole(1.0);
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    printf("default: child ended by signal %d, %s\n", WTERMSIG(st), WIFSIGNALED(st) ? "signalled" : "not signalled");

    /* --- a child starts with no timer: its parent's goes off beside it */
    it = of(0.05, 0.05);
    setitimer(ITIMER_REAL, &it, NULL);
    pid = fork();
    if (pid == 0) {
        alarms_n = 0;                   /* what the parent counted is not the child's */
        sleep_whole(0.2);
        printf("child alarms: %d\n", (int)alarms_n);
        _exit(0);
    }
    before = alarms_n;
    sleep_whole(0.25);
    setitimer(ITIMER_REAL, &off, NULL);
    waitpid(pid, &st, 0);
    printf("parent alarms: %d\n", (int)alarms_n - before);
    return 0;
}
"""

TIME_LINE = re.compile(r"^(.+): (\d+)\.(\d{6}) every (\d+)\.(\d{6})$")


def said(out: str) -> str:
    """what the shell printed of a command: without its echo and the prompt after"""
    if "\r\n" in out:
        out = out.split("\r\n", 1)[1]
    return out.rsplit("malix:/# ", 1)[0].strip()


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

    parts = dt.compiler()
    assert parts is not None, "the build image has no toolchain of this machine's own"
    work = tempfile.mkdtemp(prefix="malix-itimer-")
    sess = None
    try:
        # the program, built by the container's gcc, static: it needs no library on the disk
        src = os.path.join(work, "itimer.c")
        with open(src, "w") as f:
            f.write(TEST_C.lstrip("\n"))
        prog = os.path.join(work, "itimer")
        rc, out, err = dt.run(["gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-static",
                               "-o", prog, src])
        assert rc == 0, f"gcc did not build the program:\n{out}{err}"
        disk = os.path.join(work, "disk.img")
        dt.make_disk(disk, parts, tree=[(prog, "w/itimer")])
        sess = dt.QemuDiskSession(elf, disk)
        boot = sess.read_until("malix:/# ", 30.0)
        check("[ext2] mounted /disk" in boot and "[KERNEL PANIC]" not in boot,
              "boot: the disk is mounted", boot[-1500:])

        out = said(sess.run("/disk/w/itimer", timeout=120.0))
        lines = dict((k.strip(), v.strip()) for k, v in
                     (l.split(":", 1) for l in out.splitlines() if ":" in l))
        print(out, flush=True)

        def time_of(what):
            m = TIME_LINE.match(what + ": " + lines.get(what, ""))
            return (int(m.group(2)), int(m.group(3)), int(m.group(4)), int(m.group(5))) if m else None

        def number(what):
            m = re.search(r"(\d+)", lines.get(what, ""))
            return int(m.group(1)) if m else -1

        check(time_of("real before any") == (0, 0, 0, 0), "before any is set, getitimer tells no real timer", lines)
        check(lines.get("setitimer real") == "1", "setitimer sets the real timer: half a second, and again every fifth", lines)
        check(time_of("real after set") == (0, 500000, 0, 200000), "getitimer tells 0.500000 to go, every 0.200000", lines)
        check(2 <= number("real alarms in 1 s") <= 4,
              "and three SIGALRM come in a second of sleep, at 0.5, 0.7 and 0.9 s", lines)
        left = re.search(r"old value left (\d+) usec", lines.get("setitimer off", ""))
        check(lines.get("setitimer off", "").startswith("1,") and left is not None
              and 0 <= int(left.group(1)) <= 200000,
              "set to zero, the time that was left is told back: a fifth of a second at the most", lines)
        check(number("real alarms after off") == 0, "and no alarm comes after", lines)
        check(lines.get("setitimer virtual") == "1" and 2 <= number("virtual running") <= 9,
              "the virtual timer counts the ticks the process runs: some at fifty milliseconds in a third of a second running", lines)
        check(number("virtual sleeping") == 0, "and none while the process sleeps", lines)
        check(lines.get("setitimer profiling") == "1" and 2 <= number("profiling running") <= 12,
              "the profiling timer the same way", lines)
        check(lines.get("bad which") == "1" and lines.get("bad time") == "1",
              "a timer that is not one of the three, and a time Linux takes not, are EINVAL", lines)
        check(lines.get("default") == "child ended by signal 14, signalled",
              "with nothing to take it, SIGALRM ends the process, as a signal does by default", lines)
        check(number("child alarms") == 0 and number("parent alarms") >= 2,
              "a child starts with no timer: its parent's goes off beside it, and reaches it not", lines)

        sess.check_kernel_log("the interval timers")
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
    print("\nThe interval timers of a process: all tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
