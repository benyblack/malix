#!/usr/bin/env python3
"""The time of day, for Malix.

The kernel kept the time from the build's epoch or from the seconds the
loader named on the command line, and nothing inside could set it: no driver
for the clock a machine has, no call to set the time, no calendar in the C
library and no date.  Now the clock the device tree names (a PL031, which
QEMU's virt machine has, and whose time is the host's) is read at boot; the
time is set from inside by a call of Malix's ABI and by clock_settime and
settimeofday of Linux's; and the clock of the machine is written whenever
the time is set, so that the next boot finds it.

  booted with nothing on the command line, the kernel says where the time
  came from, and date says the host's time;
  date -s sets the clock: a file touched then has that time under ls -l,
  the calendar is what the host's Python says it is, and busybox's own
  date -s sets it through the Linux ABI;
  a day that no year has, and a year before 2000, are refused;
  ntpdate sets the clock from a time server (one of this suite's, on the
  host), and init runs it where the command line says ntp=<address>;
  and after a reboot in the same machine, the clock says what it was set to.

Runs inside the build container:  make test-rtc
  or directly:  python3 scripts/test_rtc.py <build/malix.elf>
"""

import os
import pty
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import tty
from datetime import datetime, timezone

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402

# the seconds from the first of January 1900, where the time protocol counts
# from, to the epoch
NTP_TO_UNIX = 2208988800
# what the time servers of this suite say: two times that are plainly not the
# host's, in the years the kernel takes
TOLD_FIRST = 1987654321
TOLD_AGAIN = 1999999999
# what the guest calls the host: QEMU's user network names it 10.0.2.2
HOST_OF_GUEST = "10.0.2.2"
WEEKDAYS = ("Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun")
MONTHS = ("Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec")


def last_line(out: str) -> str:
    """What a command said last: the kernel's word about the clock comes first"""
    return out.strip().splitlines()[-1]


def told(seconds: int) -> str:
    """A time as ntpdate and date write it: 2032-12-28 04:25:21"""
    t = datetime.fromtimestamp(seconds, tz=timezone.utc)
    return f"{t.year:04d}-{t.month:02d}-{t.day:02d} {t.hour:02d}:{t.minute:02d}:{t.second:02d}"


def dated(seconds: int) -> str:
    """A time as date writes it by default: Tue Feb 29 00:00:00 UTC 2000"""
    t = datetime.fromtimestamp(seconds, tz=timezone.utc)
    return (f"{WEEKDAYS[t.weekday()]} {MONTHS[t.month - 1]} {t.day:2d} "
            f"{t.hour:02d}:{t.minute:02d}:{t.second:02d} UTC {t.year}")


class TimeServer(threading.Thread):
    """A time server of this suite, on the host: every request that comes is
    answered at once, with the same second as the time it was received and
    the time it was answered."""

    def __init__(self, seconds: int) -> None:
        super().__init__(daemon=True)
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 123))
        self.sock.settimeout(0.2)
        self.seconds = seconds
        self.requests = 0
        self.running = True
        self.start()

    def run(self) -> None:
        stamp = struct.pack("!II", self.seconds + NTP_TO_UNIX, 0)
        while self.running:
            try:
                req, addr = self.sock.recvfrom(1024)
            except socket.timeout:
                continue
            except OSError:
                break
            if len(req) < 48:
                continue
            self.requests += 1
            rep = bytearray(48)
            rep[0] = 0x24   # no warning, version 4, a server
            rep[1] = 2      # stratum
            rep[2] = 4      # poll
            rep[3] = 0xFA   # precision
            rep[24:32] = req[40:48]  # what the request sent, as the time it originated
            rep[32:40] = stamp       # received
            rep[40:48] = stamp       # sent
            try:
                self.sock.sendto(rep, addr)
            except OSError:
                break

    def stop(self) -> None:
        self.running = False
        self.join(timeout=2.0)
        self.sock.close()


class Guest:
    """A machine with a disk and a wire to the host, and the host's clock"""

    def __init__(self, kernel_elf: str, disk_img: str, cmdline: str) -> None:
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", "128M",
            "-smp", "4",
            "-nographic",
            "-monitor", "none",
            *qemu_hang.gdb_args(self.gdb_port),
            "-netdev", "user,id=net0",
            "-device", "virtio-net-device,netdev=net0",
            "-drive", f"file={disk_img},if=none,format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
            "-kernel", kernel_elf,
        ]
        if cmdline:
            cmd += ["-append", cmdline]
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
        )
        os.close(slave_fd)
        self.text = ""  # everything the serial line printed since the machine started

    def read_chunk(self) -> bytes:
        # nothing more once QEMU is gone (EIO on the pty), and the pty master
        # can briefly answer EAGAIN after select said ready
        try:
            return os.read(self.master_fd, 65536)
        except OSError:
            return b""

    def read_until(self, marker: str, timeout: float) -> str:
        """Reads until `marker` shows up in what arrives from here on."""
        start = len(self.text)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                chunk = self.read_chunk()
                if not chunk:
                    break
                self.text += chunk.decode("utf-8", errors="replace")
                if marker in self.text[start:]:
                    return self.text[start:]
            elif self.proc.poll() is not None:
                break
        raise AssertionError(qemu_hang.format_timeout(
            f"the guest stopped answering: no {marker!r} within {timeout:.0f}s. "
            f"Last serial output:\n{self.text[-1500:]}",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def send(self, line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.001)

    def run(self, cmd: str, timeout: float = 30.0) -> str:
        """One command of the shell: what it printed until the prompt"""
        self.send(cmd)
        out = self.read_until("malix:/# ", timeout)
        # without the echo of the command itself, which can come after the end
        # of what another process was writing, and without the prompt
        parts = re.split(re.escape(cmd) + r"\r*\n", out, maxsplit=1)
        if len(parts) == 2:
            out = parts[1]
        return out.rsplit("malix:/# ", 1)[0].strip()

    def drain(self, seconds: float) -> None:
        """Reads what comes in the next SECONDS, and waits for nothing"""
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([self.master_fd], [], [], 0.05)
            if rlist:
                chunk = self.read_chunk()
                if not chunk:
                    break
                self.text += chunk.decode("utf-8", errors="replace")

    def poweroff(self) -> int:
        """The machine is stopped: its exit code, 0 as a clean stop"""
        self.send("poweroff")
        deadline = time.monotonic() + 30.0
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                return self.proc.returncode
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                chunk = self.read_chunk()
                if chunk:
                    self.text += chunk.decode("utf-8", errors="replace")
        raise AssertionError(qemu_hang.format_timeout(
            "QEMU did not exit after poweroff",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        os.close(self.master_fd)

    def seconds(self) -> int:
        """What the guest's clock says now"""
        return int(self.run("date +%s").strip())


BOOT_SAID = re.compile(r"\[time\] wall clock from the clock of the machine: (\d+)")
SET_TO = re.compile(r"\[time\] the clock set to (\d+)(, and to the clock of the machine)?")


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = os.path.abspath(sys.argv[1])
    failures = 0

    def check(cond, message, detail=""):
        nonlocal failures
        print(("[pass] " if cond else "[fail] ") + message + ("" if cond else "  " + str(detail)[-1200:]),
              flush=True)
        if not cond:
            failures += 1

    workdir = tempfile.mkdtemp(prefix="malix-rtc-")
    disk_img = os.path.join(workdir, "time.img")
    g = None
    server = None
    try:
        root = os.path.join(workdir, "root")
        os.makedirs(root)
        shutil.copy2("/bin/busybox", os.path.join(root, "busybox"))
        subprocess.run(["dd", "if=/dev/zero", f"of={disk_img}", "bs=1M", "count=16", "status=none"],
                       check=True)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", root, "-F", "-q", disk_img],
                       check=True)

        # --- nothing on the command line: the machine's clock is the time ---
        print("[test-rtc] Booting with nothing on the command line...", flush=True)
        host_boot = int(time.time())
        g = Guest(kernel_elf, disk_img, "")
        boot = g.read_until("malix:/# ", 30.0)
        assert "[KERNEL PANIC]" not in boot, boot[-3000:]
        said = BOOT_SAID.search(boot)
        check(said is not None and abs(int(said.group(1)) - host_boot) <= 5,
              "the kernel reads the clock of the machine at boot, and it says the host's time",
              boot[-1000:])
        out = g.run("date").strip()
        now = int(time.time())
        check(out == dated(now) or out == dated(now - 1) or out == dated(now + 1),
              "date says the host's time", f"the guest said {out!r} and the host {dated(now)!r}")
        got = g.seconds()
        check(abs(got - int(time.time())) <= 3, "date +%s says the host's seconds", got)

        # --- the clock set from inside ---
        out = last_line(g.run("date -s @1700000000"))
        check(out == "Tue Nov 14 22:13:20 UTC 2023", "date -s @1700000000 sets the clock and says the time",
              out)
        said = SET_TO.findall(g.text)
        check(len(said) == 1 and said[0][0] == "1700000000" and said[0][1] != "",
              "the kernel says the clock was set, and the clock of the machine with it", said)
        g.run("touch /disk/when")
        out = g.run("ls -l /disk/when")
        check(re.search(r"-rw-r--r--\s+0 2023-11-14 22:13 /disk/when", out) is not None,
              "a file touched then has that time under ls -l", out)

        # --- the calendar, against the host's ---
        for seconds in (946684800, 951782400, 1234567890, 1700000000, 2000000000, 4294967295):
            g.run(f"date -s @{seconds}")
            out = g.run("date +%F_%T_%a_%b_%j_%s").strip()
            t = datetime.fromtimestamp(seconds, tz=timezone.utc)
            want = (f"{t.year:04d}-{t.month:02d}-{t.day:02d}_{t.hour:02d}:{t.minute:02d}:{t.second:02d}_"
                    f"{WEEKDAYS[t.weekday()]}_{MONTHS[t.month - 1]}_{t.timetuple().tm_yday:03d}"
                    f"_{seconds}")
            check(out == want or out == want.replace(f"_{seconds}", f"_{seconds + 1}"),
                  f"date says the day of {t.date()} as the host does", f"the guest said {out!r}, the host {want!r}")

        # --- what is refused ---
        was, t0 = g.seconds(), time.time()
        for bad in ("2027-02-29", "2023-02-30", "2023-13-01", "2023-04-31", "2023-01-01T24:00"):
            out = g.run(f"date -s {bad}")
            check("invalid date" in out, f"date -s {bad} is refused: a time that no calendar has", out)
        for bad in ("1999-01-01", "@946684799", "@4294967296"):
            out = g.run(f"date -s {bad}")
            check("cannot set" in out, f"date -s {bad} is refused: before 2000, or past what a clock can keep", out)
        got = g.seconds()
        check(was <= got <= was + int(time.time() - t0) + 2,
              "a refused time leaves the clock where it was", f"was {was}, is {got}")

        # --- busybox's date, through the Linux ABI ---
        out = last_line(g.run("/disk/busybox date -u -s @1700000123"))
        check(out == "Tue Nov 14 22:15:23 UTC 2023", "busybox's date -s sets the clock through clock_settime", out)
        check(g.seconds() == 1700000123 or g.seconds() == 1700000124,
              "Malix's date says what busybox set", g.seconds())
        out = g.run("/disk/busybox date -u +%s").strip()
        check(abs(int(out) - g.seconds()) <= 2, "busybox's date reads the clock Malix set", out)

        # --- a time server ---
        server = TimeServer(TOLD_FIRST)
        before = time.time()
        out = g.run(f"ntpdate {HOST_OF_GUEST}")
        check(f"the clock set from {HOST_OF_GUEST} to {told(TOLD_FIRST)}" in out,
              f"ntpdate sets the clock from a time server, and says to what", out)
        check(server.requests >= 1, "the request reached the time server on the host", server.requests)
        got = g.seconds()
        check(TOLD_FIRST - 1 <= got <= TOLD_FIRST + 2,
              "the clock says the server's time", f"{got} against {TOLD_FIRST}")
        said = SET_TO.findall(g.text)
        check(said and said[-1][0] == str(TOLD_FIRST) and said[-1][1] != "",
              "the kernel says the clock was set to the server's time, and the machine's clock with it", said)

        # --- the same machine again: the clock of the machine kept it ---
        print("[test-rtc] Rebooting the machine...", flush=True)
        g.send("reboot")
        boot = g.read_until("malix:/# ", 30.0)
        after = time.time()
        assert "[KERNEL PANIC]" not in boot, boot[-3000:]
        said = BOOT_SAID.search(boot)
        elapsed = int(after - before)
        check(said is not None and TOLD_FIRST - 1 <= int(said.group(1)) <= TOLD_FIRST + elapsed + 2,
              "after the reboot the kernel reads from the clock of the machine the time that was set to it",
              f"the kernel said {said.group(1) if said else 'nothing'}, {elapsed} s after the clock was set")
        got = g.seconds()
        check(TOLD_FIRST + elapsed - 2 <= got <= TOLD_FIRST + elapsed + 10,
              "and date says the time that was set, and the seconds since", f"{got}, {elapsed} s after")
        server.stop()
        server = None
        check(g.poweroff() == 0, "clean poweroff")
        g.close()
        g = None

        # --- ntp=<address> on the command line: init asks at the boot ---
        print(f"[test-rtc] Booting again, with ntp={HOST_OF_GUEST} on the command line...", flush=True)
        server = TimeServer(TOLD_AGAIN)
        g = Guest(kernel_elf, disk_img, f"ntp={HOST_OF_GUEST}")
        g.read_until("malix:/# ", 30.0)
        try:
            # the server is asked in a child of init's: its word comes after the prompt
            g.read_until("ntpdate: the clock set from", 10.0)
        except AssertionError:
            pass
        g.drain(0.5)  # the rest of its line
        boot = g.text
        assert "[KERNEL PANIC]" not in boot, boot[-3000:]
        said = SET_TO.findall(boot)
        check(f"ntpdate: the clock set from {HOST_OF_GUEST} to {told(TOLD_AGAIN)}" in boot,
              "init sets the clock from the time server the command line names", boot[-1200:])
        check(said and said[-1][0] == str(TOLD_AGAIN), "the kernel says so too", said)
        got = g.seconds()
        check(TOLD_AGAIN - 1 <= got <= TOLD_AGAIN + 15, "and the clock says the server's time", got)
        server.stop()
        server = None
        check(g.poweroff() == 0, "clean poweroff")
        g.close()
        g = None
    finally:
        if g:
            g.close()
        if server:
            server.stop()
        shutil.rmtree(workdir, ignore_errors=True)

    if failures:
        print(f"test-rtc: {failures} check(s) failed")
        return 1
    print("test-rtc: all checks passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
