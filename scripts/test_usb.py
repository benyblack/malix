#!/usr/bin/env python3
"""End-to-end xHCI + USB-HID input test for Malix.

Boots QEMU virt with qemu-xhci + usb-kbd + usb-tablet, checks the boot log,
then drives events: keyboard through the HMP monitor (sendkey), absolute
pointer motion and buttons through QMP input-send-event (HMP mouse_move
does not reach absolute tablets on a headless -display none QEMU).
Verifies zero page leaks and a clean poweroff.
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


class QmpSession:
    """Minimal QMP client: one command per connection, like monitor_cmd."""

    def __init__(self, sock_path: str) -> None:
        self.sock_path = sock_path
        if os.path.exists(sock_path):
            os.unlink(sock_path)

    def cmd(self, command: dict) -> None:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(5.0)
        s.connect(self.sock_path)
        time.sleep(0.1)
        try:
            s.recv(4096)  # greeting
        except socket.timeout:
            pass
        s.sendall(b'{"execute":"qmp_capabilities"}\n')
        time.sleep(0.1)
        try:
            s.recv(4096)
        except socket.timeout:
            pass
        s.sendall((json.dumps({"execute": command[0],
                               "arguments": command[1]}) + "\n").encode())
        time.sleep(0.3)
        try:
            while True:
                if len(s.recv(4096)) < 4096:
                    break
        except socket.timeout:
            pass
        s.close()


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
    qmp_sock = "/tmp/malix_usb_qmp.sock"
    for p in (mon_sock, qmp_sock):
        if os.path.exists(p):
            os.unlink(p)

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
        "-monitor", f"unix:{mon_sock},server,nowait",
        "-qmp", f"unix:{qmp_sock},server,nowait",
        *qemu_hang.gdb_args(gdb_port),
        "-device", "qemu-xhci",
        "-device", "usb-kbd",
        "-device", "usb-tablet",
        "-kernel", kernel_elf,
    ]
    proc = subprocess.Popen(
        cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
    )
    os.close(slave_fd)
    qmp = QmpSession(qmp_sock)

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

    def run_cmd(line: str, timeout: float = 10.0) -> str:
        send(line)
        return read_until("malix:/# ", timeout=timeout)

    def read_events(n_runs: int, timeout: float = 4.0, stop: str = "") -> list:
        """Run gfx --input n_runs times, collecting every event line, and stop
        early once `stop` is among them.

        gfx --input prints exactly one event and exits; when the ring is
        drained the run blocks on the read, so interrupt it with ^C and
        return to the shell before moving on. """
        seen: list = []
        for _ in range(n_runs):
            send("gfx --input")
            try:
                out = read_until("malix:/# ", timeout=timeout)
            except RuntimeError:
                # reader is blocking on an empty ring: kill it and resume
                os.write(master_fd, b"\x03")
                try:
                    read_until("malix:/# ", timeout=3.0)
                except RuntimeError:
                    pass
                break
            for ln in out.splitlines():
                ln = ln.strip()
                if "[input] type=" in ln:
                    seen.append(ln)
            if stop in seen:
                break
        return seen

    def abs_move(x: int, y: int) -> None:
        qmp.cmd(("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": x}},
            {"type": "abs", "data": {"axis": "y", "value": y}},
        ]}))

    def btn_left(down: bool) -> None:
        qmp.cmd(("input-send-event", {"events": [
            {"type": "btn", "data": {"down": down, "button": "left"}},
        ]}))

    try:
        print("[test-usb] Booting Malix with qemu-xhci + usb-kbd + usb-tablet...")
        boot = read_until("malix:/# ", timeout=30.0)
        assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
        assert "[usb] xhci @ 0:" in boot, f"Missing xHCI probe line:\n{boot}"
        assert "poll mode" in boot, f"xHCI not in poll mode:\n{boot}"
        # The keyboard is driven from its report descriptor (the boot layout
        # is only the fallback), like Linux does it
        assert "-> HID keyboard (report protocol)" in boot, f"No HID keyboard:\n{boot}"
        assert "-> HID pointer (absolute, X 0..32767" in boot, f"No absolute HID pointer:\n{boot}"
        assert "[usb] HID: 2 device(s) feeding /dev/input (poll-driven)" in boot, boot
        print("[pass] xHCI probe + enumeration (keyboard in report protocol, absolute pointer)")

        free_before = parse_free_pages(run_cmd("free"))

        # Keyboard: HMP sendkey a -> press (EV_KEY KEY_A), then the report's
        # EV_SYN terminator, then the release
        monitor_cmd(mon_sock, "sendkey a")
        time.sleep(0.5)
        evs = read_events(4)
        assert "[input] type=1 code=30 value=1" in evs, \
            f"expected KEY_A press in {evs}"
        assert "[input] type=1 code=30 value=0" in evs, \
            f"expected KEY_A release in {evs}"
        print("[pass] usb-kbd EV_KEY KEY_A press + release (type=1 code=30)")

        # evdev numbers the letters in the AT keyboard's scancode order
        # (a=30, e=18, z=44, ...): a driver that assumes a..z are consecutive
        # gets only 'a' right, so press letters whose numbers break that idea
        for key, code in (("e", 18), ("c", 46), ("z", 44), ("q", 16), ("m", 50), ("n", 49)):
            monitor_cmd(mon_sock, f"sendkey {key}")
            time.sleep(0.4)
            evs = read_events(4)
            assert f"[input] type=1 code={code} value=1" in evs, \
                f"expected the press of '{key}' as code {code} in {evs}"
            assert f"[input] type=1 code={code} value=0" in evs, \
                f"expected the release of '{key}' as code {code} in {evs}"
        print("[pass] usb-kbd letters carry their AT scancode numbers "
              "(e=18, c=46, z=44, q=16, m=50, n=49)")

        # A shifted key is a modifier bit next to the key usage, in one report
        # or in the one just before it.  The modifier usages are declared as a
        # range from 0xE0 (Usage Minimum, an unsigned item), so this is what a
        # parser that reads that item as signed loses: every Shift/Ctrl/Alt,
        # silently.
        monitor_cmd(mon_sock, "sendkey shift-a")
        time.sleep(0.5)
        shift_up = "[input] type=1 code=42 value=0"
        evs = read_events(10, stop=shift_up)
        shift_down = "[input] type=1 code=42 value=1"
        a_down = "[input] type=1 code=30 value=1"
        assert shift_down in evs, f"expected KEY_LEFTSHIFT press in {evs}"
        assert a_down in evs, f"expected KEY_A pressed under Shift in {evs}"
        assert evs.index(shift_down) < evs.index(a_down), \
            f"the Shift press must reach the reader before the key: {evs}"
        assert "[input] type=1 code=30 value=0" in evs, \
            f"expected KEY_A release in {evs}"
        assert shift_up in evs, f"expected KEY_LEFTSHIFT release in {evs}"
        print("[pass] usb-kbd Shift+a: KEY_LEFTSHIFT press, KEY_A press, both released")

        # Absolute pointer: QMP abs events are 0..32767, the tablet's logical
        # range is 0..0x7FFF, so they round-trip 1:1 (small tolerance for
        # QEMU rounding through the screen size)
        abs_move(16384, 8192)
        time.sleep(0.5)
        evs = read_events(6)
        vals = {}
        for ln in evs:
            m = re.match(r"\[input\] type=3 code=(\d) value=(\d+)", ln)
            if m:
                vals.setdefault(int(m.group(1)), int(m.group(2)))
        assert 0 in vals and 1 in vals, f"expected EV_ABS X and Y in {evs}"
        assert abs(vals[0] - 16384) <= 64, f"ABS_X ~16384 expected, got {vals[0]}"
        assert abs(vals[1] - 8192) <= 64, f"ABS_Y ~8192 expected, got {vals[1]}"
        print(f"[pass] usb-tablet EV_ABS motion (X={vals[0]} Y={vals[1]})")

        # Button: QMP left press -> EV_KEY BTN_LEFT
        btn_left(True)
        time.sleep(0.5)
        evs = read_events(6)
        assert "[input] type=1 code=272 value=1" in evs, \
            f"expected BTN_LEFT press in {evs}"
        print("[pass] usb-tablet EV_KEY BTN_LEFT press (type=1 code=272 value=1)")

        free_after = parse_free_pages(run_cmd("free"))
        assert free_before == free_after, (
            f"Memory leak detected: before={free_before}, after={free_after}"
        )
        print(f"[pass] Zero leaked physical pages ({free_after} free pages)")

        send("poweroff")
        try:
            proc.wait(timeout=10.0)
        except subprocess.TimeoutExpired:
            raise RuntimeError(qemu_hang.format_timeout(
                "QEMU did not exit after poweroff",
                gdb_port, kernel_path=kernel_elf, proc=proc,
            ))
        assert proc.returncode == 0
        print("[pass] clean PSCI poweroff")
        print("\nAll xHCI + USB-HID input tests passed!")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
        os.close(master_fd)
        for p in (mon_sock, qmp_sock):
            if os.path.exists(p):
                os.unlink(p)


if __name__ == "__main__":
    sys.exit(main())
