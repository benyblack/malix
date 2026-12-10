#!/usr/bin/env python3
"""End-to-end test for SYS_POLL, named unix sockets, fcntl, tty ioctls and
/proc/cmdline through the Malix ABI (the /bin/socktest program)."""

import os
import pty
import re
import select
import subprocess
import sys
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402


PASS_LINES = [
    "[pass] poll: empty pipe times out with no revents",
    "[pass] poll: pipe reports POLLIN after the writer writes",
    "[pass] poll: quiet pty master times out",
    "[pass] poll: pty master reports POLLIN after a slave write",
    "[pass] unix: bind_path + listen + connect_path, listener polls readable",
    "[pass] unix: the listener is no longer readable once accept took the connection",
    "[pass] unix: data flows both ways after accept",
    "[pass] unix: connect_path to an unknown name fails with ECONNREFUSED",
    "[pass] unix: a second bind_path on the same name fails",
    "[pass] unix: send to a closed peer fails with EPIPE",
    "[pass] unix: once the peer closed, poll reports POLLHUP and recv gives EOF",
    "[pass] unix: a listener closing with an unaccepted connection hangs that client up",
    "[pass] unix: the name is free again after close",
    "[pass] send: blocking unix send slept until the peer read",
    "[pass] send: peer received every byte both ways",
    "[pass] fcntl: a bad descriptor fails with EBADF, an unknown command with EINVAL",
    "[pass] fcntl: F_GETFL shows a socket blocking by default",
    "[pass] fcntl: F_SETFL O_NONBLOCK turns a send into a full ring into EAGAIN",
    "[pass] unix: a socket whose peer ring is full does not poll writable",
    "[pass] fcntl: a non-blocking send goes through once the peer made room",
    "[pass] fcntl: a non-blocking recv on an empty socket gives EAGAIN",
    "[pass] fcntl: F_SETFL clears O_NONBLOCK again",
    "[pass] fcntl: F_DUPFD hands out the same socket under a new descriptor",
    "[pass] fcntl: F_DUPFD rejects an out-of-range descriptor",
    "[pass] fcntl: F_SETFD and F_GETFD keep FD_CLOEXEC per descriptor",
    "[pass] ioctl: TIOCGPTN reports the pty number",
    "[pass] ioctl: TIOCSWINSZ then TIOCGWINSZ round-trip",
    "[pass] ioctl: TCGETS reads the terminal attributes",
    "[pass] ioctl: TCSETS replaces the terminal attributes",
    "[pass] ioctl: TCGETS works on the console through the Malix ABI",
    "[pass] /proc/cmdline carries the boot arguments:",
]


def parse_free_pages(free_output: str) -> int:
    m = re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", free_output)
    if not m:
        raise AssertionError(f"Could not parse Pages(4K) from free output:\n{free_output}")
    return int(m.group(3))


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]

    master_fd, slave_fd = pty.openpty()
    tty.setraw(slave_fd)
    gdb_port = qemu_hang.pick_gdb_port()
    cmd = [
        "qemu-system-aarch64",
        "-M", "virt,gic-version=2",
        "-cpu", "cortex-a53",
        "-m", "128M",
        "-smp", str(qemu_hang.default_cpus()),
        "-nic", "none",
        "-display", "none",
        "-serial", "stdio",
        "-monitor", "none",
        *qemu_hang.gdb_args(gdb_port),
        "-kernel", kernel_elf,
        "-append", "sockpoll desktop",
    ]
    proc = subprocess.Popen(
        cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
    )
    os.close(slave_fd)

    def read_until(marker: str, timeout: float = 20.0) -> str:
        buf = ""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([master_fd], [], [], 0.2)
            if rlist:
                chunk = os.read(master_fd, 4096)
                if not chunk:
                    break
                buf += chunk.decode("utf-8", errors="replace")
                if marker in buf:
                    return buf
            elif proc.poll() is not None:
                break
        raise RuntimeError(qemu_hang.format_timeout(
            f"Timeout waiting for {marker!r}. Output:\n{buf}",
            gdb_port, kernel_path=kernel_elf, proc=proc,
        ))

    def send(line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(master_fd, bytes([ch]))
            time.sleep(0.001)

    def run_cmd(cmdline: str, timeout: float = 20.0) -> str:
        send(cmdline)
        return read_until("malix:/# ", timeout=timeout)

    try:
        print("[test-poll-sock] Booting Malix (cmdline: 'sockpoll desktop')...")
        boot = read_until("malix:/# ", timeout=30.0)
        # init starts the desktop session exactly once for the 'desktop' token
        assert "[init] desktop session started" in boot, boot
        print("[pass] /proc/cmdline drives init's desktop autostart")
        # The desktop child exits at once today; take the leak baseline on a
        # second free so its exit is already reaped
        run_cmd("free")
        free_before = parse_free_pages(run_cmd("free"))

        out = run_cmd("socktest", timeout=45.0)
        for needle in PASS_LINES:
            assert needle in out, f"missing {needle!r} in socktest output:\n{out}"
        assert "[socktest] all checks passed" in out, out
        assert "[fail]" not in out, f"socktest reported a failure:\n{out}"
        for needle in PASS_LINES:
            print(needle)

        free_after = parse_free_pages(run_cmd("free"))
        assert free_before == free_after, (
            f"Memory leak detected: free pages before={free_before}, after={free_after}"
        )
        print(f"[pass] zero page leaks across socktest ({free_after} free pages)")

        send("poweroff")
        try:
            proc.wait(timeout=15.0)
        except subprocess.TimeoutExpired:
            raise RuntimeError(qemu_hang.format_timeout(
                "QEMU did not exit after poweroff",
                gdb_port, kernel_path=kernel_elf, proc=proc,
            ))
        assert proc.returncode == 0
        print("[pass] clean PSCI poweroff")
        print("\nAll poll/socket/tty/cmdline tests passed!")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
        os.close(master_fd)


if __name__ == "__main__":
    sys.exit(main())
