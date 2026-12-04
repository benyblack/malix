#!/usr/bin/env python3
"""End-to-end xHCI + USB-HID input test for Malix.

Boots QEMU virt with qemu-xhci + usb-kbd + usb-tablet, checks the boot log,
then drives the monitor: keyboard events through /dev/input, absolute pointer
motion (EV_ABS X/Y) and a button press (EV_KEY BTN_LEFT).  Verifies zero
page leaks and a clean poweroff.
"""

import os
import pty
import re
import select
import socket
import subprocess
import sys
import time
import tty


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
    time.sleep(0.25)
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
    mon_sock = "/tmp/malix_usb_mon.sock"
    for p in (mon_sock,):
        if os.path.exists(p):
            os.unlink(p)

    master_fd, slave_fd = pty.openpty()
    tty.setraw(slave_fd)
    cmd = [
        "qemu-system-aarch64",
        "-M", "virt,gic-version=2",
        "-cpu", "cortex-a53",
        "-m", "128M",
        "-smp", "1",
        "-nic", "none",
        "-display", "none",
        "-serial", "stdio",
        "-monitor", f"unix:{mon_sock},server,nowait",
        "-device", "qemu-xhci",
        "-device", "usb-kbd",
        "-device", "usb-tablet",
        "-kernel", kernel_elf,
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
        raise RuntimeError(f"Timeout waiting for {marker!r}. Output:\n{buf}")

    def send(line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(master_fd, bytes([ch]))
            time.sleep(0.001)

    def one_input(mon: str, source: str, trigger: bool = True) -> str:
        """Run gfx --input once and return the printed event line."""
        send("gfx --input")
        time.sleep(0.5)
        if trigger:
            if source == "key":
                monitor_cmd(mon, "sendkey a")
            elif source == "move":
                monitor_cmd(mon, "mouse_move 16384 8192")
            elif source == "button":
                monitor_cmd(mon, "mouse_button 1")
        out = read_until("malix:/# ", timeout=10.0)
        lines = [ln.strip() for ln in out.splitlines()
                 if "[input] type=" in ln]
        if not lines:
            raise AssertionError(f"No [input] event after {source}:\n{out}")
        return lines[0]

    def run_cmd(line: str, timeout: float = 10.0) -> str:
        send(line)
        return read_until("malix:/# ", timeout=timeout)

    try:
        print("[test-usb] Booting Malix with qemu-xhci + usb-kbd + usb-tablet...")
        boot = read_until("malix:/# ", timeout=25.0)
        assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
        assert "[usb] xhci @ 0:" in boot, f"Missing xHCI probe line:\n{boot}"
        assert "poll mode" in boot, f"xHCI not in poll mode:\n{boot}"
        assert "-> HID keyboard (boot protocol)" in boot, f"No HID keyboard:\n{boot}"
        assert "-> HID pointer (absolute, X 0..32767" in boot, f"No absolute HID pointer:\n{boot}"
        assert "[usb] HID: 2 device(s) feeding /dev/input (poll-driven)" in boot, boot
        print("[pass] xHCI probe + enumeration (keyboard boot protocol, absolute pointer)")

        free_before = parse_free_pages(run_cmd("free"))

        ev = one_input(mon_sock, "key")
        assert ev == "[input] type=1 code=30 value=1", f"expected KEY_A press, got: {ev}"
        print("[pass] usb-kbd EV_KEY KEY_A press (type=1 code=30 value=1)")
        # The press report's EV_SYN terminator follows; the release is the
        # next key event after it -- keep reading without re-sending the key
        release = None
        for _ in range(3):
            ev = one_input(mon_sock, "key", trigger=False)
            if ev != "[input] type=0 code=0 value=0":
                release = ev
                break
        assert release == "[input] type=1 code=30 value=0", \
            f"expected KEY_A release, got: {release}"
        print("[pass] usb-kbd EV_KEY KEY_A release (type=1 code=30 value=0)")

        # Absolute pointer: monitor mouse_move is in 0..32767 coordinates and
        # the tablet's logical range is 0..0x7FFF, so the values come back 1:1
        # (allow a small tolerance for QEMU rounding through the screen size).
        # The ring may still hold earlier tablet reports (no reader ran while
        # they arrived), so read events one by one and scan for the pair.
        monitor_cmd(mon_sock, "mouse_move 16384 8192")
        time.sleep(0.5)
        got_x = None
        got_y = None
        seen = []
        for _ in range(10):
            send("gfx --input")
            try:
                out = read_until("malix:/# ", timeout=4.0)
            except RuntimeError:
                break  # ring drained and the reader is blocking: done
            for ln in out.splitlines():
                ln = ln.strip()
                if "[input] type=" not in ln:
                    continue
                seen.append(ln)
                m = re.match(r"\[input\] type=3 code=0 value=(\d+)", ln)
                if m and got_x is None:
                    got_x = int(m.group(1))
                    continue
                m = re.match(r"\[input\] type=3 code=1 value=(\d+)", ln)
                if m and got_x is not None and got_y is None:
                    got_y = int(m.group(1))
            if got_y is not None:
                break
        assert got_x is not None and got_y is not None, \
            f"No EV_ABS X/Y pair after mouse_move; saw:\n{chr(10).join(seen)}"
        assert abs(got_x - 16384) <= 64, f"ABS_X ~16384 expected, got {got_x}"
        assert abs(got_y - 8192) <= 64, f"ABS_Y ~8192 expected, got {got_y}"
        print(f"[pass] usb-tablet EV_ABS motion (X={got_x} Y={got_y})")

        # Button: scan for the BTN_LEFT press the same way
        monitor_cmd(mon_sock, "mouse_button 1")
        time.sleep(0.5)
        pressed = None
        seen = []
        for _ in range(10):
            send("gfx --input")
            try:
                out = read_until("malix:/# ", timeout=4.0)
            except RuntimeError:
                break
            for ln in out.splitlines():
                ln = ln.strip()
                if "[input] type=" in ln:
                    seen.append(ln)
                    if ln == "[input] type=1 code=272 value=1":
                        pressed = ln
            if pressed is not None:
                break
        assert pressed is not None, \
            f"No BTN_LEFT press after mouse_button 1; saw:\n{chr(10).join(seen)}"
        print("[pass] usb-tablet EV_KEY BTN_LEFT press (type=1 code=272 value=1)")

        free_after = parse_free_pages(run_cmd("free"))
        assert free_before == free_after, (
            f"Memory leak detected: before={free_before}, after={free_after}"
        )
        print(f"[pass] Zero leaked physical pages ({free_after} free pages)")

        send("poweroff")
        proc.wait(timeout=10.0)
        assert proc.returncode == 0
        print("[pass] clean PSCI poweroff")
        print("\nAll xHCI + USB-HID input tests passed!")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
        os.close(master_fd)
        if os.path.exists(mon_sock):
            os.unlink(mon_sock)


if __name__ == "__main__":
    sys.exit(main())
