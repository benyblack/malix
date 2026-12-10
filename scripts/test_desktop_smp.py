#!/usr/bin/env python3
"""Desktop under four CPUs, for Malix.

The poll engine keeps one generation counter for every pollable object of
every process, so a process is woken for changes it has no interest in.  A
wake that landed between another process's scan and its re-check used to
send that process into a busy loop that never slept again; inside a syscall
that stops the CPU's timer tick, so a desktop on CPU 0 froze the whole
system.  Only a second CPU can hit the window, so this test runs the
desktop with the default count, four: it streams keys, pointer moves and
clicks into it through QEMU's monitor, and pings the serial shell
throughout: a guest that stopped answering fails here within seconds.

Input is qemu-xhci + usb-kbd + usb-tablet, so the USB driver is on the path
too.  Do NOT put `desktop` on the kernel cmdline: init would start a second
desktop that fights this test's for /dev/fb0.
"""

import json
import os
import pty
import re
import select
import socket
import subprocess
import sys
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402

MON_SOCK = "/tmp/malix_desktop_smp_mon.sock"
QMP_SOCK = "/tmp/malix_desktop_smp_qmp.sock"
INPUT_SECONDS = 25.0


def monitor_cmd(sock_path: str, cmd: str) -> str:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5.0)
    s.connect(sock_path)
    time.sleep(0.1)
    try:
        s.recv(4096)
    except socket.timeout:
        pass
    s.sendall((cmd + "\n").encode("ascii"))
    time.sleep(0.05)
    out = b""
    try:
        while True:
            chunk = s.recv(4096)
            if not chunk:
                break
            out += chunk
            if len(chunk) < 4096:
                break
    except socket.timeout:
        pass
    s.close()
    return out.decode("utf-8", errors="replace")


def qmp_cmd(sock_path: str, cmd: tuple[str, dict]) -> None:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5.0)
    s.connect(sock_path)
    s.recv(4096)  # greeting
    s.sendall((json.dumps({"execute": "qmp_capabilities"}) + "\n").encode("ascii"))
    s.recv(4096)
    s.sendall((json.dumps({"execute": cmd[0], "arguments": cmd[1]}) + "\n").encode("ascii"))
    time.sleep(0.02)
    resp = s.recv(65536).decode("utf-8", errors="replace")
    s.close()
    assert '"return"' in resp, f"QMP {cmd[0]} failed: {resp}"


def to_abs(x: int, y: int) -> tuple[int, int]:
    # the absolute tablet reports 0..32767 on both axes
    return (x * 32767 // 1023, y * 32767 // 767)


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]
    for p in (MON_SOCK, QMP_SOCK):
        if os.path.exists(p):
            os.unlink(p)

    master_fd, slave_fd = pty.openpty()
    tty.setraw(slave_fd)
    gdb_port = qemu_hang.pick_gdb_port()
    cmd = [
        "qemu-system-aarch64",
        "-M", "virt,gic-version=2",
        "-cpu", "cortex-a53",
        "-m", "256M",
        "-smp", str(qemu_hang.default_cpus()),
        "-nic", "none",
        "-display", "none",
        "-serial", "stdio",
        "-monitor", f"unix:{MON_SOCK},server,nowait",
        "-qmp", f"unix:{QMP_SOCK},server,nowait",
        *qemu_hang.gdb_args(gdb_port),
        "-device", "virtio-gpu-device,xres=1024,yres=768",
        "-device", "qemu-xhci",
        "-device", "usb-kbd",
        "-device", "usb-tablet",
        "-kernel", kernel_elf,
    ]
    proc = subprocess.Popen(
        cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
    )
    os.close(slave_fd)

    buf = ""  # everything the serial line printed since the boot

    def read_chunk() -> bytes:
        # the pty master can briefly return EAGAIN after select said ready
        try:
            return os.read(master_fd, 4096)
        except BlockingIOError:
            return b""

    def read_until(marker: str, timeout: float) -> str:
        """Reads until `marker` shows up in what arrives from here on."""
        nonlocal buf
        start = len(buf)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([master_fd], [], [], 0.1)
            if rlist:
                chunk = read_chunk()
                if not chunk:
                    break
                buf += chunk.decode("utf-8", errors="replace")
                if marker in buf[start:]:
                    return buf[start:]
            elif proc.poll() is not None:
                break
        raise AssertionError(qemu_hang.format_timeout(
            f"the guest stopped answering: no {marker!r} within {timeout:.0f}s. "
            f"Last serial output:\n{buf[-1500:]}",
            gdb_port, kernel_path=kernel_elf, proc=proc,
        ))

    def send(line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(master_fd, bytes([ch]))
            time.sleep(0.001)

    try:
        print(f"[test-desktop-smp] Booting Malix with {qemu_hang.default_cpus()} CPUs, "
              "qemu-xhci + usb-kbd + usb-tablet...")
        read_until("malix:/# ", 40.0)
        assert "[KERNEL PANIC]" not in buf, f"Kernel panic during boot:\n{buf[-3000:]}"
        assert "-> HID keyboard (report protocol)" in buf, f"No HID keyboard:\n{buf[-1500:]}"
        assert "-> HID pointer (absolute, X 0..32767" in buf, f"No absolute HID pointer:\n{buf[-1500:]}"

        send("desktop -v gterm gmon &")
        read_until(r"window 2 'Monitor'", 20.0)
        print(f"[pass] desktop started on {qemu_hang.default_cpus()} CPUs with USB keyboard and tablet")

        # A stream of input -- a key, a pointer move, and every fourth step a
        # click -- while the shell is pinged: each echo must come back.
        letters = "abcdefghijklmnopqrstuvwxyz"
        start = time.monotonic()
        steps = 0
        pings = 0
        while time.monotonic() - start < INPUT_SECONDS:
            monitor_cmd(MON_SOCK, f"sendkey {letters[steps % 26]}")
            ax, ay = to_abs(100 + (steps * 37) % 800, 100 + (steps * 53) % 500)
            qmp_cmd(QMP_SOCK, ("input-send-event", {"events": [
                {"type": "abs", "data": {"axis": "x", "value": ax}},
                {"type": "abs", "data": {"axis": "y", "value": ay}},
            ]}))
            if steps % 4 == 3:
                for down in (True, False):
                    qmp_cmd(QMP_SOCK, ("input-send-event", {"events": [
                        {"type": "btn", "data": {"down": down, "button": "left"}},
                    ]}))
            steps += 1
            time.sleep(0.15)

            pings += 1
            send(f"echo P{pings}")
            # the prompt returns once the command ran (the desktop's own log
            # lines may land between the echo and it)
            read_until("malix:/# ", 4.0)
        print(f"[pass] {pings} shell pings answered during {steps} input steps "
              "(no poll livelock)")

        keys = len(re.findall(r"\[desktop\] key \d+ down", buf))
        moves = len(re.findall(r"\[desktop\] pointer ", buf))
        clicks = len(re.findall(r"\[desktop\] button 1 down", buf))
        # not every injected event has to arrive (reports coalesce, the ring
        # holds 256), but most must: one key and one move per step, a click
        # every fourth
        assert keys >= steps // 2, f"too few key presses reached the desktop: {keys}"
        assert moves >= steps // 2, f"too few pointer moves reached the desktop: {moves}"
        assert clicks >= steps // 8, f"too few clicks reached the desktop: {clicks}"
        print(f"[pass] the desktop routed {keys} key presses, {moves} pointer moves "
              f"and {clicks} clicks")

        send("poweroff")
        try:
            proc.wait(timeout=15.0)
        except subprocess.TimeoutExpired:
            raise RuntimeError(qemu_hang.format_timeout(
                "QEMU did not exit after poweroff",
                gdb_port, kernel_path=kernel_elf, proc=proc,
            ))
        assert proc.returncode == 0, f"poweroff exit code {proc.returncode}"
        print("[pass] clean PSCI poweroff")
        print("\nAll desktop-on-4-CPUs tests passed!")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


if __name__ == "__main__":
    sys.exit(main())
