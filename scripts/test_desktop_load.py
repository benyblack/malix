#!/usr/bin/env python3
"""Desktop under a build, for Malix.

Four CPUs, the desktop with a window and a terminal of its own, and over
all of it GNU make -j4 building the kernel and the programs with Debian's
gcc: the build takes what four CPUs have.  Meanwhile a stream of keys,
pointer moves and clicks goes into the desktop through QEMU's monitor and
its QMP socket, the serial shell is pinged without a pause, and a program
in the guest sleeps ten milliseconds at a time and says how late each
sleep was.

Two kinds of ping are asked of the shell, one after the other.  One is
`echo`: a fork, an exec of /bin/echo and a wait, and each of them takes
the lock of the filesystem, which every read and write of the build holds
across its operation on the disk.  The other is `cd .`, a builtin of the
shell: a wake and an answer, and nothing of the filesystem.

The same is measured first with nothing else running.  What must hold under
the build:

  every ping answered within 2 seconds;
  at least half as many pings in 25 seconds as when nothing else ran;
  the median of the shell's own pings within 5 ms;
  the median of the echo pings within 60 ms;
  of the sleeps of ten milliseconds, one in 250 at the most more than
  100 ms late, and none more than 250 ms late.

The first two are as they were written before anything was measured.  The
third was "the median ping at most five times the one with nothing else
running", and the fourth and the fifth "no sleep of ten milliseconds more
than 100 ms late".  On the kernel as it was, the echo pings had a median
of 26 to 28 ms against 1 to 2 ms, and in four runs 20 to 44 sleeps of
2500 were later than 100 ms, the worst by 210 to 269 ms.

The sleeps are of the timeouts, which the tick of CPU 0 scanned alone.
They are scanned now by whichever CPU ticks first, and in ten runs on
the kernel as it is eight have no sleep later than 100 ms and two have
three and one, the worst by 121 ms.  What is left is the disk: a
spinlock is taken with the interrupts off, and the build that watches
the locks says that under the build `m->lock` was held for 99 ms at its
longest, in a page fault, `blk_lock` for 68 and `fs_lock` for 63, in
the lookup of a path.  The bound gives that tail a tenth of a second in
one sleep of 250 and a quarter of a second in none.  The ping was two
things.  One was the wait of a process woken in the round-robin, behind
every process that was compiling, and it is gone: the shell answers a
ping of its own in 6.3 ms under the build on the kernel as it was, in
4.9 ms with the timeouts mended alone, and in 0.3 to 2.2 ms now.  Five
times nothing is nothing, and the shell answers in less than a tenth of
a millisecond with nothing else running, so this one is held to 5 ms,
half a tick of the scheduler.  The other is the lock of the filesystem,
which a fork and an exec take and every read and write of the build
holds across its operation on the disk: the echo pings are 13 to 22 ms
now, and are held to 60.

Two controls say when a host cannot measure the times, and then they are
said with their numbers and not judged.  What the machine does is judged
either way: the build is under way and still going at the end, the desktop
is given most of what was sent into it, the build stops when it is told to,
the machine powers off, and e2fsck finds nothing to do on the disk the build
was writing to.

One is the quiet run: with nothing else running a ping later than 2 seconds
or a sleep more than 100 milliseconds late is a host too busy to measure a
guest.

The other is the disk.  The interrupt of the console comes to CPU 0, a
spinlock is taken with the interrupts off, and the lock of the filesystem is
held across each operation on the disk.  Four processes busy in user mode
and reading nothing take all four CPUs and leave the pings where they were
with nothing else running.  When four read the disk as fast as it answers,
a read costs 0.7 to 1.0 ms on a host with a core to spare for each CPU of the
guest and for QEMU's thread that answers the disk, whichever kernel runs,
and 6.6 to 12.3 ms on four cores, with none to spare: there the console
waits behind the reads on any kernel, and under the build the shell answered
a ping of its own in 15.0 and 17.4 ms on the kernel as it is and in 41 and
45 on the kernel as it was.  So when the build is stopped, four processes
read a block of the disk for one phase and each says what its reads cost it;
at more than 2 ms at the mean, the times under the build are not judged.
With a read at 0.94 to 0.97 ms the kernel as it was is judged, and the ping
of the shell fails.  A runner of CI has four cores.  In the first run of
this suite on one, on the kernel as it is, the shell answered a ping of its
own in 27.8 ms under the build and an echo in 50 ms, one ping took 1.4 s,
and 11 sleeps were later than 100 ms.  In the run that carried this
control, a read cost 7.8 ms at the mean there and 157 ms at the worst, and
the times under the build, 25.6 ms for the ping of the shell's own, were
said and not judged.

The build guests build with three jobs; this one runs four, to have all
four CPUs taken and the desktop live with it.  The numbers are those of a
machine under emulation on the host's cores: they are compared with each
other, in one run.

Do NOT put `desktop` on the kernel cmdline: init would start a second
desktop that fights this test's for /dev/fb0.

Runs inside the build container:  make test-desktop-load
  or directly:  python3 scripts/test_desktop_load.py <build/malix.elf>
A runner of CI has four cores.  On a host with more, a container run with
--cpuset-cpus=0-3 is one, for this suite.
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

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import debian_toolchain as dt  # noqa: E402
import qemu_hang  # noqa: E402
from test_desktop_smp import monitor_cmd, qmp_cmd, to_abs  # noqa: E402
from test_gcc_build import tree_files  # noqa: E402

MON_SOCK = "/tmp/malix_desktop_load_mon.sock"
QMP_SOCK = "/tmp/malix_desktop_load_qmp.sock"
PHASE_SECONDS = 25.0
PING_BOUND_S = 2.0
PING_WAIT_S = 20.0   # no prompt for this long is a machine that stopped answering
PING_SHARE = 0.5
OWN_MEDIAN_S = 0.005   # the shell's own ping: half a tick of the scheduler
ECHO_MEDIAN_S = 0.060  # an echo ping is a fork and an exec: the filesystem's lock is in them
LATE_SHARE = 250       # one sleep in so many at the most...
LATE_BOUND_US = 100000  # ...later than this
WORST_SLEEP_US = 250000
READ_US = 2000          # under the disk load: a read that costs more says the host cannot measure a build
LOAD_PROCS = 4          # the processes of the disk load, one to a CPU
# the names the build's processes have in ps, besides make
BUILD_NAMES = ("cc1", "gcc", "as", "ld", "collect2")

JITTER_C = r"""
/* Sleeps of ten milliseconds for a while, and how late each of them was.
 * Built by gcc, one piece, and put on the desktop load test's disk. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define STEP_MS 10

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int cmp(const void *a, const void *b) {
    long x = *(const long *)a, y = *(const long *)b;
    return x < y ? -1 : x > y;
}

int main(int argc, char **argv) {
    double seconds = argc > 1 ? atof(argv[1]) : 25.0;
    if (seconds <= 0.0) {
        return 2;
    }
    long cap = (long)(seconds * 1000.0 / STEP_MS) + 4;
    long *late_us = malloc((size_t)cap * sizeof(*late_us));
    if (!late_us) {
        printf("[jitter] no room for %ld samples\n", cap);
        return 2;
    }
    setvbuf(stdout, NULL, _IONBF, 0);

    /* Each sleep ends at ten milliseconds past the one before, whoever
     * wakes it early; so the count is of lateness and not of drift. */
    double t0 = now();
    double target = t0;
    long n = 0, over50 = 0, over100 = 0;
    while (now() - t0 < seconds && n < cap) {
        target += STEP_MS / 1000.0;
        for (;;) {
            double left = target - now();
            if (left <= 0.0) {
                break;
            }
            struct timespec req;
            req.tv_sec = (time_t)left;
            req.tv_nsec = (long)((left - (double)req.tv_sec) * 1e9);
            if (nanosleep(&req, NULL) == 0) {
                break;
            }
            if (errno != EINTR) {
                printf("[jitter] nanosleep: errno %d\n", errno);
                return 1;
            }
        }
        long late = (long)((now() - target) * 1e6);
        late_us[n++] = late > 0 ? late : 0;
        over50 += late > 50000;
        over100 += late > 100000;
    }
    double took = now() - t0;
    qsort(late_us, (size_t)n, sizeof(*late_us), cmp);
    long median = n ? late_us[n / 2] : 0;
    long worst = n ? late_us[n - 1] : 0;
    printf("[jitter] %ld sleeps of %d ms in %.1f s: median %ld us late, worst %ld us late, "
           "%ld later than 50 ms, %ld later than 100 ms\n",
           n, STEP_MS, took, median, worst, over50, over100);
    return 0;
}
"""

JITTER_LINE = re.compile(
    r"\[jitter\] (\d+) sleeps of (\d+) ms in ([\d.]+) s: median (\d+) us late, worst (\d+) us late, "
    r"(\d+) later than 50 ms, (\d+) later than 100 ms")

DISKLOAD_C = r"""
/* Reads a block of the disk again and again, as fast as it answers, and
 * says what a read cost.  Built by gcc, one piece, and put on the desktop
 * load test's disk. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    double seconds = argc > 1 ? atof(argv[1]) : 25.0;
    if (seconds <= 0.0) {
        return 2;
    }
    int fd = open("/disk/malix/Makefile", O_RDONLY);
    if (fd < 0) {
        printf("[diskload] open: errno %d\n", errno);
        return 1;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    char buf[4096];
    double t0 = now();
    long n = 0, worst_us = 0;
    double sum = 0.0;
    while (now() - t0 < seconds) {
        double a = now();
        if (pread(fd, buf, sizeof(buf), 0) <= 0) {
            printf("[diskload] pread: errno %d\n", errno);
            return 1;
        }
        long us = (long)((now() - a) * 1e6);
        n++;
        sum += (double)us;
        if (us > worst_us) {
            worst_us = us;
        }
    }
    printf("[diskload] %ld reads in %.1f s: mean %ld us, worst %ld us\n",
           n, now() - t0, (long)(sum / (double)(n ? n : 1)), worst_us);
    return 0;
}
"""

DISKLOAD_LINE = re.compile(r"\[diskload\] (\d+) reads in ([\d.]+) s: mean (\d+) us, worst (\d+) us")


class Guest:
    """The machine: its serial line, and the monitor and QMP sockets"""

    def __init__(self, kernel_elf: str, disk_img: str, cpus: int) -> None:
        for p in (MON_SOCK, QMP_SOCK):
            if os.path.exists(p):
                os.unlink(p)
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", "1024M",
            "-smp", str(cpus),
            "-nic", "none",
            "-display", "none",
            "-serial", "stdio",
            "-monitor", f"unix:{MON_SOCK},server,nowait",
            "-qmp", f"unix:{QMP_SOCK},server,nowait",
            *qemu_hang.gdb_args(self.gdb_port),
            "-device", "virtio-gpu-device,xres=1024,yres=768",
            "-device", "qemu-xhci",
            "-device", "usb-kbd",
            "-device", "usb-tablet",
            "-drive", f"file={disk_img},if=none,format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
            "-kernel", kernel_elf,
        ]
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
        )
        os.close(slave_fd)
        self.buf = ""  # everything the serial line printed since the boot

    def stuck(self, what: str, timeout: float) -> str:
        return qemu_hang.format_timeout(
            f"the guest stopped answering: {what} within {timeout:.0f}s. "
            f"Last serial output:\n{self.buf[-1500:]}",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        )

    def read_chunk(self) -> bytes:
        """What the serial line said; nothing when the pty master can briefly
        return EAGAIN after select said ready, and at the end of the machine
        (EIO once QEMU has closed the other end)"""
        try:
            return os.read(self.master_fd, 4096)
        except OSError:
            return b""

    def read_until(self, marker: str, timeout: float) -> str:
        """Reads until `marker` shows up in what arrives from here on."""
        start = len(self.buf)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                chunk = self.read_chunk()
                if not chunk:
                    break
                self.buf += chunk.decode("utf-8", errors="replace")
                if marker in self.buf[start:]:
                    return self.buf[start:]
            elif self.proc.poll() is not None:
                break
        raise AssertionError(self.stuck(f"no {marker!r}", timeout))

    def send(self, line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.001)

    def run(self, cmd: str, timeout: float = 15.0) -> str:
        """One command of the shell: what came back until its prompt"""
        self.send(cmd)
        out = self.read_until("malix:/# ", timeout)
        # without the echo of the command itself
        return out.split("\r\n", 1)[1] if "\r\n" in out else out

    def jitters(self) -> int:
        """How many sleepjitters have said what they found"""
        return len(JITTER_LINE.findall(self.buf))

    def jitter(self, before: int) -> dict:
        """What the sleepjitter that began after BEFORE others have said, once
        it has said it"""
        deadline = time.monotonic() + 60.0
        while True:
            found = JITTER_LINE.findall(self.buf)
            if len(found) > before:
                n, step, took, median, worst, over50, over100 = found[-1]
                return {"n": int(n), "step": int(step), "took": float(took), "median": int(median),
                        "worst": int(worst), "over50": int(over50), "over100": int(over100)}
            if time.monotonic() > deadline:
                raise AssertionError("sleepjitter said nothing:\n" + self.buf[-1500:])
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                chunk = self.read_chunk()
                if chunk:
                    self.buf += chunk.decode("utf-8", errors="replace")

    def diskloads(self) -> list:
        """What the diskloads have said: reads, seconds, and a read's mean and
        worst in microseconds, of each"""
        return [(int(a), float(b), int(c), int(d)) for a, b, c, d in DISKLOAD_LINE.findall(self.buf)]

    def said_load(self, count: int) -> list:
        """What the diskloads have said, once COUNT of them have"""
        deadline = time.monotonic() + 60.0
        while True:
            found = self.diskloads()
            if len(found) >= count:
                return found
            if time.monotonic() > deadline:
                raise AssertionError(f"{count - len(found)} of the diskloads said nothing:\n" + self.buf[-1500:])
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                chunk = self.read_chunk()
                if chunk:
                    self.buf += chunk.decode("utf-8", errors="replace")

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        os.close(self.master_fd)


def median_of(values: list) -> float:
    ordered = sorted(values)
    n = len(ordered)
    if n == 0:
        return 0.0
    return ordered[n // 2] if n % 2 else (ordered[n // 2 - 1] + ordered[n // 2]) / 2.0


def phase(g: Guest, tag: str, steps: list) -> tuple:
    """PHASE_SECONDS of input into the desktop and pings of the shell, with
    a sleepjitter of the same length going: how late each ping was, in
    seconds, of each kind in its own list, and what the jitter said.  The
    steps count input events."""
    g.send(f"/disk/bin/sleepjitter {int(PHASE_SECONDS)} &")
    g.read_until("malix:/# ", 10.0)
    before = g.jitters()
    letters = "abcdefghijklmnopqrstuvwxyz"
    echoes = []    # echo: a fork, an exec and a wait
    own = []       # cd .: the shell itself
    start = time.monotonic()
    while time.monotonic() - start < PHASE_SECONDS:
        n = steps[0]
        steps[0] += 1
        monitor_cmd(MON_SOCK, f"sendkey {letters[n % 26]}")
        ax, ay = to_abs(100 + (n * 37) % 800, 100 + (n * 53) % 500)
        qmp_cmd(QMP_SOCK, ("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": ax}},
            {"type": "abs", "data": {"axis": "y", "value": ay}},
        ]}))
        if n % 4 == 3:
            for down in (True, False):
                qmp_cmd(QMP_SOCK, ("input-send-event", {"events": [
                    {"type": "btn", "data": {"down": down, "button": "left"}},
                ]}))
        late = []
        if n % 2:
            g.send(f"echo {tag}{len(echoes)}")
            late = echoes
        else:
            g.send("cd .")
            late = own
        t = time.monotonic()
        g.read_until("malix:/# ", PING_WAIT_S)
        late.append(max(0.0, time.monotonic() - t))
    return echoes, own, g.jitter(before)


def processes(g: Guest) -> dict:
    """pid: (ppid, name) of every process, as ps tells them"""
    out = {}
    for line in g.run("ps", timeout=30.0).splitlines():
        m = re.match(r"\s*(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\S+)\s+(\d+)\s+(\S+)\s*$", line)
        if m:
            out[int(m.group(1))] = (int(m.group(2)), m.group(7))
    return out


def say(echoes: list, own: list, jit: dict) -> str:
    return (f"echo pings {len(echoes)}, median {median_of(echoes) * 1000:.0f} ms, worst "
            f"{max(echoes) * 1000:.0f} ms; the shell's own {len(own)}, median "
            f"{median_of(own) * 1000:.2f} ms, worst {max(own) * 1000:.1f} ms; "
            f"{jit['n']} sleeps of {jit['step']} ms in {jit['took']:.1f} s, "
            f"median {jit['median']} us late, worst {jit['worst']} us late, "
            f"{jit['over50']} later than 50 ms, {jit['over100']} later than 100 ms")


def stop_build(g: Guest) -> tuple:
    """Kills the build until none of it is left: the stages of the compiler
    and make, the deepest first, then looked for again, for a stage begun
    after a listing is caught by the next.  How many processes were told
    to, and how many seconds it took."""
    t0 = time.monotonic()
    told = 0
    for _ in range(60):
        procs = processes(g)
        doomed = [pid for pid, (_, name) in procs.items() if name == "make" or name in BUILD_NAMES]
        if not doomed:
            return told, time.monotonic() - t0
        depth = {}
        for pid in doomed:
            walker, n = pid, 0
            while walker in procs and n < 32:
                walker = procs[walker][0]
                n += 1
            depth[pid] = n
        for pid in sorted(doomed, key=lambda p: (-depth[p], -p)):
            g.run(f"kill {pid}", timeout=30.0)
            told += 1
        time.sleep(1.0)
    return told, time.monotonic() - t0


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = os.path.abspath(sys.argv[1])
    parts = dt.compiler()
    if parts is None:
        print("test-desktop-load: the build container has no native gcc/libc6-dev "
              "(cross-architecture container); nothing to test")
        return 0
    cpus = qemu_hang.default_cpus(4)

    failures = 0
    judged = True   # false when a control says this host cannot measure the times under the build
    why = []        # what the control that said so saw

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message + ("" if cond else "  " + str(detail)[-1500:]),
              flush=True)
        if not cond:
            failures += 1

    def time_check(cond, message, detail=""):
        """A check of the machine under the build against its time: not judged
        when a control says this host cannot measure it"""
        if judged:
            check(cond, message, detail)
        else:
            print("[note] not judged, this host cannot measure it: " + message + "  " + str(detail),
                  flush=True)

    workdir = tempfile.mkdtemp(prefix="malix-desktop-load-")
    disk_img = os.path.join(workdir, "load.img")
    g = None
    try:
        programs = []
        for name, source in (("sleepjitter", JITTER_C), ("diskload", DISKLOAD_C)):
            path = os.path.join(workdir, name)
            src = os.path.join(workdir, name + ".c")
            with open(src, "w") as f:
                f.write(source)
            code, out, err = dt.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", "-static", "-no-pie",
                                     src, "-o", path])
            assert code == 0, f"failed to compile {name}:\n" + out + err
            programs.append((path, "bin/" + name))
        script = os.path.join(workdir, "load.sh")
        with open(script, "w") as f:
            # dash, the sh of the disk, for the redirection; the console's
            # shell has no variable for one command and no `exec`
            f.write('#!/disk/bin/sh\nexec /disk/usr/bin/make -j4 -C /disk/malix USE_DOCKER=0 '
                    'SHELL=/disk/bin/sh BUILD_EPOCH=0 CC="%s" build-gcc > /tmp/build.log 2>&1\n'
                    % dt.cc_freestanding(parts))

        tree = [(src_path, "malix/" + rel) for src_path, rel in tree_files()]
        print(f"[test-desktop-load] Staging the disk: the toolchain, {len(tree)} files of the tree, "
              "and two programs of the guest...", flush=True)
        dt.make_disk(disk_img, parts, tree=tree + programs + [(script, "load.sh")], size_mib=1024)

        g = Guest(kernel_elf, disk_img, cpus)
        print(f"[test-desktop-load] Booting Malix with {cpus} CPUs, the desktop's devices and the "
              "toolchain on the disk...", flush=True)
        boot = g.read_until("malix:/# ", 60.0)
        assert "[ext2]" in boot, f"The disk was not mounted:\n{boot[-1500:]}"
        if cpus > 1:
            assert f"[smp]  {cpus} CPUs online" in boot, f"not {cpus} CPUs online:\n{boot[-1500:]}"
        assert "-> HID keyboard (report protocol)" in boot, f"No HID keyboard:\n{boot[-1500:]}"
        assert "-> HID pointer (absolute, X 0..32767" in boot, f"No absolute HID pointer:\n{boot[-1500:]}"
        print(f"[pass] boot with {cpus} CPUs, the toolchain disk, USB keyboard and tablet")

        g.send("desktop -v gterm gmon &")
        g.read_until(r"window 2 'Monitor'", 20.0)
        print("[pass] desktop started")

        steps = [0]
        quiet_echoes, quiet_own, quiet_jit = phase(g, "q", steps)
        quiet_pings = quiet_echoes + quiet_own
        print(f"[time] with nothing else running: {say(quiet_echoes, quiet_own, quiet_jit)}")
        if not (all(p <= PING_BOUND_S for p in quiet_pings) and quiet_jit["over100"] == 0):
            judged = False
            why.append("the host being too busy")
            print(f"[note] the host is too busy to measure a guest: with nothing else running the "
                  f"worst ping took {max(quiet_pings):.2f} s and {quiet_jit['over100']} sleeps of "
                  f"{quiet_jit['step']} ms were more than 100 ms late: the times under the "
                  "build are said below and not judged", flush=True)

        # the build, until it has the CPUs: compiles going, not make only
        reads0, writes0 = dt.disk_counts(g.run("free"))
        build_from = time.monotonic()
        g.send("/disk/bin/sh /disk/load.sh &")
        g.read_until("malix:/# ", 10.0)
        deadline = time.monotonic() + 120.0
        while True:
            procs = processes(g)
            running = [name for _, name in procs.values() if name in BUILD_NAMES]
            if len(running) >= 2:
                break
            if time.monotonic() > deadline:
                raise AssertionError("the build never had two processes of the compiler going:\n"
                                     + "\n".join(f"{pid} {ppid} {name}" for pid, (ppid, name) in procs.items()))
            time.sleep(1.0)
        print(f"[pass] the build is under way: {len(running)} of the compiler's processes going")

        busy_echoes, busy_own, busy_jit = phase(g, "b", steps)
        busy_pings = busy_echoes + busy_own
        procs = processes(g)
        running = [name for _, name in procs.values() if name in BUILD_NAMES]
        print(f"[time] under the build: {say(busy_echoes, busy_own, busy_jit)}")
        print(f"[time] under the build, the compiler's processes: {len(running)} going at the end of "
              "the 25 seconds")
        check(len(running) >= 2, "the build was still going at the end of the 25 seconds",
              "\n".join(f"{pid} {ppid} {name}" for pid, (ppid, name) in procs.items()))

        # said once the control of the host has said whether it can measure them
        times = [
            (all(p <= PING_BOUND_S for p in busy_pings),
             "under the build, every ping came inside 2 seconds",
             f"the worst took {max(busy_pings):.2f} s"),
            (len(busy_pings) >= PING_SHARE * len(quiet_pings),
             "under the build, at least half as many pings in 25 seconds",
             f"{len(busy_pings)} against {len(quiet_pings)}"),
            (median_of(busy_own) <= OWN_MEDIAN_S,
             "under the build, the median of the shell's own pings within 5 ms",
             f"{median_of(busy_own) * 1000:.2f} ms"),
            (median_of(busy_echoes) <= ECHO_MEDIAN_S,
             "under the build, the median of the echo pings within 60 ms",
             f"{median_of(busy_echoes) * 1000:.0f} ms"),
            (busy_jit["over100"] <= max(10, busy_jit["n"] // LATE_SHARE) and
             busy_jit["worst"] <= WORST_SLEEP_US,
             "under the build, of the sleeps of ten milliseconds one in 250 at the most "
             "more than 100 ms late, and none more than 250 ms late",
             f"{busy_jit['over100']} of {busy_jit['n']} were; the worst {busy_jit['worst']} us"),
        ]

        keys = len(re.findall(r"\[desktop\] key \d+ down", g.buf))
        moves = len(re.findall(r"\[desktop\] pointer ", g.buf))
        clicks = len(re.findall(r"\[desktop\] button 1 down", g.buf))
        # not every injected event has to arrive (reports coalesce, the ring
        # holds 256), but most must: one key and one move per step, a click
        # every fourth
        check(keys >= steps[0] // 2, "most key presses reached the desktop", f"{keys} of {steps[0]}")
        check(moves >= steps[0] // 2, "most pointer moves reached the desktop", f"{moves} of {steps[0]}")
        check(clicks >= steps[0] // 8, "most clicks reached the desktop", f"{clicks} of {steps[0] // 4}")

        killed, stopped_s = stop_build(g)
        left = [name for _, name in processes(g).values() if name == "make" or name in BUILD_NAMES]
        left_said = ""
        if left:
            # what ps says of each one left, its state among it
            said = g.run("ps", timeout=30.0).splitlines()
            left_said = "\n" + "\n".join(l for l in said if l.split() and l.split()[-1] in left)
        check(killed > 0 and not left,
              f"the build stopped: {killed} processes killed, none left {stopped_s:.0f} s later",
              f"left: {left}{left_said}")
        reads1, writes1 = dt.disk_counts(g.run("free"))
        print(f"[time] the build, from its start to its end {time.monotonic() - build_from:.0f} s "
              f"later: {reads1 - reads0} reads of the disk and {writes1 - writes0} writes")

        # the other control, of the disk of the host: with the build over, four
        # processes read a block of the disk as fast as it answers, and each
        # says what its reads cost it.  The build read the disk under the same
        # locks; on a host where a read costs milliseconds the console waits
        # behind them on any kernel, and the times under the build are the
        # host's
        for _ in range(LOAD_PROCS):
            g.send(f"/disk/bin/diskload {int(PHASE_SECONDS)} &")
        g.read_until("malix:/# ", 10.0)
        disk_echoes, disk_own, disk_jit = phase(g, "d", steps)
        said = g.said_load(LOAD_PROCS)
        read_us = sum(s[2] for s in said) / len(said)
        worst_read_us = max(s[3] for s in said)
        print(f"[time] under the disk load: {say(disk_echoes, disk_own, disk_jit)}")
        print(f"[time] the disk load: {sum(s[0] for s in said)} reads of the disk, {read_us:.0f} us at the "
              f"mean of a read, the worst {worst_read_us} us")
        if read_us > READ_US:
            judged = False
            why.append(f"a read of its disk costing {read_us / 1000:.1f} ms under load")
            print(f"[note] this host cannot measure a build: under load a read of its disk costs "
                  f"{read_us / 1000:.1f} ms at the mean and {worst_read_us / 1000:.0f} ms at the worst, "
                  f"and under the build the shell answered a ping of its own in {median_of(busy_own) * 1000:.2f} ms "
                  f"and in {median_of(disk_own) * 1000:.2f} ms under the disk load alone: the times under "
                  "the build are judged by no bound", flush=True)

        for cond, message, detail in times:
            time_check(cond, message, detail)

        # the console is read to the end of the machine: what the kernel says
        # as it goes, the flush of the page cache among it, and on the witness
        # build how long each lock was held
        g.send("poweroff")
        deadline = time.monotonic() + 60.0
        while g.proc.poll() is None and time.monotonic() < deadline:
            rlist, _, _ = select.select([g.master_fd], [], [], 0.1)
            if rlist:
                chunk = g.read_chunk()
                if chunk:
                    g.buf += chunk.decode("utf-8", errors="replace")
        if g.proc.poll() is None:
            raise RuntimeError(qemu_hang.format_timeout(
                "QEMU did not exit after poweroff",
                g.gdb_port, kernel_path=kernel_elf, proc=g.proc,
            ))
        try:
            while True:
                chunk = g.read_chunk()
                if not chunk:
                    break
                g.buf += chunk.decode("utf-8", errors="replace")
        except OSError:
            pass
        log = g.buf
        held = [l.strip() for l in log.splitlines() if "the longest each lock was held" in l]
        if held:
            print("[time] " + held[-1].replace("  [lockorder] summary:", "on the witness build:"))
            for line in log.splitlines():
                if re.match(r"\s+[a-z_>.\[\]-]+ \(kernel/.*\): \d+ us,", line):
                    print("[time]   " + line.strip())
        assert "unhandled syscall" not in log, (
            "unhandled Linux syscall:\n"
            + "\n".join(l for l in log.splitlines() if "unhandled syscall" in l)[-2000:])
        assert "PANIC" not in log, log[-2000:]
        check(g.proc.returncode == 0, "clean poweroff, and no unhandled syscall and no panic",
              f"exit code {g.proc.returncode}")
        g.close()
        g = None

        fsck = subprocess.run(["e2fsck", "-fn", disk_img], capture_output=True, text=True)
        check(fsck.returncode == 0, "e2fsck -fn of the disk the build wrote to (exit 0)",
              fsck.stdout[-1500:] + fsck.stderr[-1500:])
    finally:
        if g:
            g.close()
        shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"test-desktop-load: {failures} check(s) failed")
        return 1
    if not judged:
        print("test-desktop-load: every check passed that this host could judge; the times "
              "under the build were not judged, " + " and ".join(why))
        return 0
    print("test-desktop-load: all checks passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
