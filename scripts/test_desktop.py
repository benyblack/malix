#!/usr/bin/env python3
"""End-to-end desktop test for Malix: boots the system with a 1024x768
virtio-gpu, a keyboard and an absolute tablet, runs `desktop -v gterm
gmon` and drives it: keys through the HMP monitor (sendkey), pointer
through QMP input-send-event (HMP mouse_move does not reach an
absolute tablet headless), pixels via HMP screendump.  Asserts on the
desktop's serial log lines and on screenshot pixels: startup colours,
title bars, focus, typing into the terminal, window drag, the close
box, the menu launching Files, the cursor and a clean Ctrl-Alt-Bksp
shutdown without leaked pages.  Must pass twice in a row under load.

NOTE for the QEMU line: do NOT put `desktop` on the kernel cmdline
(-append): init would start a second desktop that fights this test's
for /dev/fb0.  --input virtio (default) uses the virtio-input devices;
--input usb swaps them for qemu-xhci + usb-kbd + usb-tablet (needs the
USB driver).
"""

import argparse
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

MON_SOCK = "/tmp/malix_desktop_mon.sock"
QMP_SOCK = "/tmp/malix_desktop_qmp.sock"
PPM = "/tmp/malix_desktop_screen.ppm"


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


def qmp_cmd(sock_path: str, cmd: tuple[str, dict]) -> None:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5.0)
    s.connect(sock_path)
    s.recv(4096)  # greeting
    s.sendall((json.dumps({"execute": "qmp_capabilities"}) + "\n").encode("ascii"))
    s.recv(4096)
    s.sendall((json.dumps({"execute": cmd[0], "arguments": cmd[1]}) + "\n").encode("ascii"))
    time.sleep(0.2)
    resp = s.recv(65536).decode("utf-8", errors="replace")
    s.close()
    assert '"return"' in resp, f"QMP {cmd[0]} failed: {resp}"


def parse_ppm(path: str) -> tuple[int, int, bytes]:
    data = open(path, "rb").read()
    lines = []
    pos = 0
    while len(lines) < 3:
        nl = data.index(b"\n", pos)
        line = data[pos:nl].decode("ascii").strip()
        pos = nl + 1
        if line and not line.startswith("#"):
            lines.append(line)
    assert lines[0] == "P6", f"unexpected PPM magic: {lines[0]}"
    w, h = map(int, lines[1].split())
    maxval = int(lines[2])
    assert maxval == 255
    pixels = data[pos:]
    assert len(pixels) == w * h * 3, f"pixel size mismatch: {len(pixels)} != {w*h*3}"
    return w, h, pixels


def hexrgb(v: int) -> tuple[int, int, int]:
    return ((v >> 16) & 255, (v >> 8) & 255, v & 255)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("kernel", nargs="?", default="build/malix.elf")
    ap.add_argument("--input", choices=["virtio", "usb"], default="virtio",
                    help="virtio input devices (default) or qemu-xhci USB")
    ap.add_argument("--stall", action="store_true",
                    help="also run the stalled-client step (needs the outbox desktop)")
    args = ap.parse_args()
    kernel_elf = args.kernel

    for p in (MON_SOCK, QMP_SOCK, PPM):
        if os.path.exists(p):
            os.unlink(p)

    master_fd, slave_fd = pty.openpty()
    tty.setraw(slave_fd)
    cmd = [
        "qemu-system-aarch64",
        "-M", "virt,gic-version=2",
        "-cpu", "cortex-a53",
        "-m", "256M",
        "-smp", "1",
        "-nic", "none",
        "-display", "none",
        "-serial", "stdio",
        "-monitor", f"unix:{MON_SOCK},server,nowait",
        "-qmp", f"unix:{QMP_SOCK},server,nowait",
        "-device", "virtio-gpu-device,xres=1024,yres=768",
        "-kernel", kernel_elf,
    ]
    if args.input == "virtio":
        cmd += ["-device", "virtio-keyboard-device", "-device", "virtio-tablet-device"]
    else:
        cmd += ["-device", "qemu-xhci", "-device", "usb-kbd", "-device", "usb-tablet"]
    proc = subprocess.Popen(
        cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
    )
    os.close(slave_fd)

    buf = ""
    marks = []  # buffer offsets, so steps only look at their own output

    def read_chunk() -> bytes:
        # the pty master can briefly return EAGAIN after select said ready
        try:
            return os.read(master_fd, 4096)
        except BlockingIOError:
            return b""

    def read_until(marker: str, timeout: float = 90.0) -> str:
        nonlocal buf
        deadline = time.monotonic() + timeout
        start = max(0, len(buf) - len(marker))
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([master_fd], [], [], 0.2)
            if rlist:
                chunk = read_chunk()
                if not chunk:
                    break
                buf += chunk.decode("utf-8", errors="replace")
                if marker in buf[start:]:
                    return buf
            elif proc.poll() is not None:
                break
        raise RuntimeError(f"Timeout waiting for {marker!r}. Output:\n{buf[-3000:]}")

    def expect(pattern: str, timeout: float = 45.0, lookback: int = 1024):
        """Regex over the recent output (a backtrack of several lines: one
        read chunk often carries every line a previous expect stepped over,
        so a match must not be lost just because it arrived early)."""
        nonlocal buf
        deadline = time.monotonic() + timeout
        start = max(0, len(buf) - lookback)  # several lines can land in one read chunk
        rx = re.compile(pattern)
        while time.monotonic() < deadline:
            m = rx.search(buf, start)
            if m:
                marks.append(len(buf))
                return m
            rlist, _, _ = select.select([master_fd], [], [], 0.2)
            if rlist:
                chunk = read_chunk()
                if not chunk:
                    break
                buf += chunk.decode("utf-8", errors="replace")
            elif proc.poll() is not None:
                break
        raise RuntimeError(f"Timeout waiting for {pattern!r}. Output:\n{buf[-3000:]}")

    def send(line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(master_fd, bytes([ch]))
            time.sleep(0.001)

    def drain(seconds: float = 1.2) -> None:
        """Keep reading the serial into buf for a while (a sleep alone
        does not: nothing appends to buf outside the read paths)."""
        nonlocal buf
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([master_fd], [], [], 0.1)
            if rlist:
                chunk = read_chunk()
                if not chunk:
                    break
                buf += chunk.decode("utf-8", errors="replace")

    def dump():
        """Screendump through the monitor and parse it."""
        if os.path.exists(PPM):
            os.unlink(PPM)
        monitor_cmd(MON_SOCK, f"screendump {PPM}")
        deadline = time.monotonic() + 15.0
        while not os.path.exists(PPM) and time.monotonic() < deadline:
            time.sleep(0.1)
        assert os.path.exists(PPM), "screendump file not created"
        w, h, pixels = parse_ppm(PPM)
        assert (w, h) == (1024, 768), f"expected 1024x768, got {w}x{h}"

        def pixel(x: int, y: int) -> tuple[int, int, int]:
            off = (y * w + x) * 3
            return (pixels[off], pixels[off + 1], pixels[off + 2])

        return pixel

    def wait_frame(check, timeout=8.0):
        """The desktop uploads a frame rectangle by rectangle, so a screendump
        taken right after its log line can show half of it.  Wait until
        check(pixel) holds and return that frame; the caller still asserts,
        so a picture that never arrives fails with its own message."""
        deadline = time.monotonic() + timeout
        pixel = dump()
        while not check(pixel) and time.monotonic() < deadline:
            time.sleep(0.25)
            pixel = dump()
        return pixel

    def to_abs(x: int, y: int) -> tuple[int, int]:
        # the absolute pointer is normalised to 0..32767 on both axes;
        # the desktop scales back with px = v*(size-1)/32767
        return (x * 32767 // 1023, y * 32767 // 767)

    def abs_move(x: int, y: int) -> tuple[str, dict]:
        ax, ay = to_abs(x, y)
        return ("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": ax}},
            {"type": "abs", "data": {"axis": "y", "value": ay}},
        ]})

    def dpx(x: int, y: int) -> tuple[int, int]:
        """The pixel the desktop derives from the tablet values for (x, y)"""
        ax, ay = to_abs(x, y)
        return (ax * 1023 // 32767, ay * 767 // 32767)

    def mouse_move(x: int, y: int):
        qmp_cmd(QMP_SOCK, abs_move(x, y))

    def button(down: bool):
        qmp_cmd(QMP_SOCK, ("input-send-event",
                           {"events": [{"type": "btn",
                                        "data": {"down": down, "button": "left"}}]}))

    def click(x: int, y: int):
        mouse_move(x, y)
        button(True)
        button(False)

    def sendkey(key: str):
        monitor_cmd(MON_SOCK, f"sendkey {key}")

    try:
        print("[test-desktop] Booting Malix (1024x768 virtio-gpu, keyboard + tablet)...")
        read_until("malix:/# ", timeout=180.0)
        assert "framebuffer ready (/dev/fb0)" in buf, "no /dev/fb0 probe line"
        if args.input == "virtio":
            assert "[inp]" in buf and "(/dev/input" in buf, "no /dev/input probe line"
        print("[pass] booted; /dev/fb0 and /dev/input ready")

        # free pages before the desktop runs, for the leak check at the end
        # (wait for free's last line: the echoed command contains the prompt
        # string, so waiting for a prompt here matches the echo itself)
        send("free")
        read_until("Cached:", timeout=60.0)
        m = re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", buf)
        assert m, f"cannot parse free output:\n{buf[-2000:]}"
        free_before = int(m.group(3))

        # --- 1. startup: colours, two windows, panel and title bars ---
        send("desktop -v gterm gmon &")
        m = expect(r"\[desktop\] (\d+)x(\d+) panel=0x([0-9A-F]+) "
                   r"wallpaper=0x([0-9A-F]+) focused=0x([0-9A-F]+) "
                   r"unfocused=0x([0-9A-F]+)(?=[\r\n])", timeout=90.0)
        assert m.group(1) == "1024" and m.group(2) == "768", \
            f"unexpected screen size {m.group(1)}x{m.group(2)}"
        panel_c = hexrgb(int(m.group(3), 16))
        wall_c = hexrgb(int(m.group(4), 16))
        focus_c = hexrgb(int(m.group(5), 16))
        unfocus_c = hexrgb(int(m.group(6), 16))
        print(f"[pass] desktop startup line: panel={panel_c} wallpaper={wall_c} "
              f"focused={focus_c} unfocused={unfocus_c}")

        w1 = expect(r"\[desktop\] window (\d+) 'Terminal' at \((-?\d+),(-?\d+)\) "
                    r"(\d+)x(\d+)(?=[\r\n])", timeout=90.0)
        w2 = expect(r"\[desktop\] window (\d+) 'Monitor' at \((-?\d+),(-?\d+)\) "
                    r"(\d+)x(\d+)(?=[\r\n])", timeout=90.0)
        assert w1.group(1) == "1", "Terminal should be window 1"
        assert w2.group(1) == "2", "Monitor should be window 2"
        t1 = tuple(int(w1.group(i)) for i in (2, 3, 4, 5))
        t2 = tuple(int(w2.group(i)) for i in (2, 3, 4, 5))
        print(f"[pass] two windows: Terminal at {t1}, Monitor at {t2}")

        def startup_frame(p):
            return (p(500, 10) == panel_c and p(900, 700) == wall_c and
                    p(t1[0] + 100, t1[1] + 10) == focus_c and
                    p(t2[0] + 30, t2[1] + 10) == unfocus_c and
                    p(300, 10) == unfocus_c)

        # the windows' log lines come before the frame is on screen
        pixel = wait_frame(startup_frame)
        assert pixel(500, 10) == panel_c, \
            f"panel pixel {pixel(500, 10)} != {panel_c}"
        assert pixel(900, 700) == wall_c, \
            f"wallpaper pixel {pixel(900, 700)} != {wall_c}"
        assert pixel(t1[0] + 100, t1[1] + 10) == focus_c, \
            f"Terminal title bar {pixel(t1[0] + 100, t1[1] + 10)} != focused {focus_c}"
        assert pixel(t2[0] + 30, t2[1] + 10) == unfocus_c, \
            f"Monitor title bar {pixel(t2[0] + 30, t2[1] + 10)} != unfocused {unfocus_c}"
        # Monitor's task button (second slot) in the unfocused colour
        assert pixel(300, 10) == unfocus_c, \
            f"Monitor task button {pixel(300, 10)} != {unfocus_c}"
        print("[pass] screenshot: panel, wallpaper, task button and both "
              "title bars in the right colours")

        # --- 2. click into Monitor: it gets the focus ---
        click(t2[0] + 10, t2[1] + 30)
        expect(r"\[desktop\] focus 2 'Monitor'", timeout=45.0)
        time.sleep(1.0)
        pixel = dump()
        assert pixel(t1[0] + 100, t1[1] + 10) == unfocus_c, "Terminal bar not unfocused"
        assert pixel(t2[0] + 30, t2[1] + 10) == focus_c, "Monitor bar not focused"
        print("[pass] click focuses Monitor; title-bar colours swapped")

        # --- 3. drag Monitor by its title bar (it is focused and on
        # top after step 2; clicking Terminal first would bury it completely) ---
        mouse_move(t2[0] + 30, t2[1] + 10)
        button(True)
        for i in range(1, 5):
            mouse_move(t2[0] + 30 + 25 * i, t2[1] + 10 + 15 * i)
        button(False)
        m = expect(r"\[desktop\] window 2 'Monitor' moved to "
                   r"\((\d+),(\d+)\)(?=[\r\n])", timeout=45.0)
        assert (int(m.group(1)), int(m.group(2))) == (t2[0] + 100, t2[1] + 60), \
            f"unexpected new position ({m.group(1)},{m.group(2)})"
        time.sleep(1.0)
        pixel = dump()
        nt2 = (t2[0] + 100, t2[1] + 60)
        old = pixel(t2[0] + 30, t2[1] + 10)
        assert old != unfocus_c and old != focus_c, \
            f"old title-bar spot still shows a title-bar colour: {old}"
        # sample away from the cursor tip (it parks at the release point)
        # and away from the title text
        assert pixel(nt2[0] + 252, nt2[1] + 10) == focus_c, \
            "no title bar at the dragged-to position"
        print("[pass] dragged Monitor to (%d,%d); old spot revealed, "
              "title bar at the new place" % nt2)

        # --- 4. focus the terminal and type real text into it ---
        click(t1[0] + 300, t1[1] + 10)  # on Terminal's title bar
        expect(r"\[desktop\] focus 1 'Terminal'(?=[\r\n])", timeout=45.0)
        typed = [("e", None), ("c", None), ("h", None), ("o", None), ("spc", None),
                 ("t", None), ("y", None), ("p", None), ("e", None), ("d", None),
                 ("minus", None), ("o", None), ("k", None), ("spc", None),
                 ("shift-dot", None), ("spc", None), ("slash", None),
                 ("d", None), ("e", None), ("v", None), ("slash", None),
                 ("c", None), ("o", None), ("n", None), ("s", None), ("o", None),
                 ("l", None), ("e", None), ("ret", None)]
        for key, _ in typed:
            sendkey(key)
        expect(r"\[desktop\] char 13(?=[\r\n])", timeout=45.0)  # the Return key
        time.sleep(1.5)  # the shell runs the command, writes to /dev/console
        # the typed TEXT must be right, not just some pixels: the command
        # wrote to /dev/console, which is this serial line
        deadline = time.monotonic() + 20.0
        while time.monotonic() < deadline and \
                not re.search(r"typed-ok\r*\n", buf[-3000:]):
            rlist, _, _ = select.select([master_fd], [], [], 0.2)
            if rlist:
                chunk = read_chunk()
                if not chunk:
                    break
                buf += chunk.decode("utf-8", errors="replace")
        assert re.search(r"typed-ok\r*\n", buf[-3000:]), \
            "the typed command did not produce 'typed-ok' on the console"
        time.sleep(1.0)
        pixel = dump()
        fg = (0xE5, 0xE5, 0xE5)  # the terminal's light grey
        cx0, cy0 = t1[0] + 1, t1[1] + 21
        cnt = 0
        for y in range(cy0, cy0 + 300):
            for x in range(cx0, cx0 + 640):
                if pixel(x, y) == fg:
                    cnt += 1
        assert cnt >= 300, f"only {cnt} terminal-foreground pixels in the client area"
        print(f"[pass] typed 'echo typed-ok > /dev/console' into the terminal "
              f"({cnt} foreground pixels, text on the console)")

        def wait_console(pattern, count=1, timeout=20.0):
            """Read the serial line until `pattern` has matched `count` times
            in what arrived since the last call."""
            nonlocal buf
            start = len(buf)
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline and \
                    len(re.findall(pattern, buf[start:])) < count:
                rlist, _, _ = select.select([master_fd], [], [], 0.2)
                if rlist:
                    chunk = read_chunk()
                    if not chunk:
                        break
                    buf += chunk.decode("utf-8", errors="replace")
            text = buf[start:]
            found = len(re.findall(pattern, text))
            assert found >= count, f"{pattern!r} reached the console {found}x, expected {count}"

        # --- 4b. the arrow keys in the terminal reach the shell's line editor:
        # a stray x comes out of the middle of the line with Left and Delete,
        # and Up brings the command back once it has run ---
        arrows = [("e", None), ("c", None), ("h", None), ("o", None), ("spc", None),
                  ("a", None), ("r", None), ("r", None), ("o", None), ("w", None),
                  ("s", None), ("minus", None), ("o", None), ("k", None), ("x", None),
                  ("left", None), ("delete", None), ("spc", None), ("shift-dot", None),
                  ("spc", None), ("slash", None), ("d", None), ("e", None), ("v", None),
                  ("slash", None), ("c", None), ("o", None), ("n", None), ("s", None),
                  ("o", None), ("l", None), ("e", None), ("ret", None)]
        for key, _ in arrows:
            sendkey(key)
        expect(r"\[desktop\] char 13(?=[\r\n])", timeout=45.0)
        wait_console(r"arrows-ok\r*\n")
        sendkey("up")   # the command that just ran
        sendkey("ret")
        wait_console(r"arrows-ok\r*\n")
        print("[pass] arrow keys in the terminal: Left and Delete take a stray "
              "character out, Up recalls the command")

        # --- 5. close the Terminal with its close box; nothing must linger ---
        click(t1[0] + t1[2] - 11, t1[1] + 11)  # centre of Terminal's close box
        expect(r"\[desktop\] window 1 'Terminal' closed(?=[\r\n])", timeout=45.0)
        time.sleep(1.5)  # the shell inside the pty dies of the hangup
        send("ps")
        read_until("PID", timeout=30.0)
        drain(1.2)
        last_ps = buf[buf.rindex("PID"):]
        rows = re.findall(
            r"^\s*\d+\s+\d+\s+\d+\s+\d+\s+[A-Z]+\s+\d+\s+(\S+)\s*$",
            last_ps, re.M)
        assert "gterm" not in rows, f"gterm still alive: {rows}"
        assert rows.count("sh") == 1, f"the terminal's shell still alive: {rows}"
        print("[pass] Terminal closed; no gterm, one sh left")

        # --- 6. close Monitor with its close box (its title bar now pokes
        # out past Terminal's right edge, so the box is clickable) ---
        mw = int(w2.group(4))  # Monitor's outer width from its window line
        bx = nt2[0] + mw - 11  # centre of the 12x12 close box
        click(bx, nt2[1] + 11)
        expect(r"\[desktop\] window 2 'Monitor' closed(?=[\r\n])", timeout=45.0)
        expect(r"gmon: leaving(?=[\r\n])", timeout=45.0)
        time.sleep(1.0)
        pixel = dump()
        assert pixel(300, 10) == panel_c, \
            f"Monitor's task button area {pixel(300, 10)} != panel {panel_c}"
        print("[pass] close box closed Monitor; its task button is gone")

        # --- 6. menu -> Files (gfile): launch and window ---
        click(20, 10)  # the Menu button
        expect(r"\[desktop\] menu open", timeout=45.0)
        time.sleep(1.0)
        pixel = dump()
        popup_c = hexrgb(0x2C3140)
        assert pixel(85, 30) == popup_c, \
            f"popup pixel {pixel(85, 30)} != popup background {popup_c}"
        print("[pass] menu popup is on screen")
        click(40, 52)  # the second entry: Files (rows start at y=26, 18 px apart)
        expect(r"\[desktop\] menu close 'Files'", timeout=45.0)
        expect(r"\[desktop\] launch /bin/gfile", timeout=45.0)
        expect(r"\[desktop\] window 3 'Files[^']*' at \((-?\d+),(-?\d+)\) "
                    r"(\d+)x(\d+)(?=[\r\n])", timeout=90.0)
        print("[pass] menu launched Files")

        # --- 7. the cursor: white tip at a known empty spot ---
        mouse_move(900, 700)
        time.sleep(1.0)
        pixel = dump()
        white = 0
        for y in range(698, 713):
            for x in range(898, 913):
                if pixel(x, y) == (255, 255, 255):
                    white += 1
        assert white > 0, "no cursor-white pixel at the pointer position"
        print(f"[pass] cursor visible at (900,700) ({white} white pixels)")

        # --- 8. a stalled client must not freeze the desktop ---
        # gstall connects, makes a window and never reads events.  Once it
        # is focused, every key press produces three events for it (KEY
        # down, KEY up, CHAR), so ~180 keys overflow the 512-event outbox
        # and the desktop drops it - while every other window keeps
        # working.  (A pure pointer flood cannot overflow: queued MOUSE
        # records coalesce to one.)
        run_stall = args.stall
        if run_stall:
            send("gstall &")
            expect(r"\[desktop\] window 4 'Stall' at \((-?\d+),(-?\d+)\) "
                   r"(\d+)x(\d+)(?=[\r\n])", timeout=90.0)
            click(150, 117)  # gstall's title bar: raise and focus it
            expect(r"\[desktop\] focus 4 'Stall'(?=[\r\n])", timeout=90.0)
            # a small pointer sweep first: queued MOUSE records coalesce,
            # so the desktop stays live while the client ignores them
            for b in range(6):
                events = []
                for i in range(10):
                    k = b * 10 + i
                    qx = 100 + (k % 100)
                    qy = 130 + (k % 60)
                    events.append({"type": "abs",
                                   "data": {"axis": "x", "value": qx * 32767 // 1023}})
                    events.append({"type": "abs",
                                   "data": {"axis": "y", "value": qy * 32767 // 767}})
                qmp_cmd(QMP_SOCK, ("input-send-event", {"events": events}))
                drain(0.25)
            # one persistent monitor connection: 400 fresh connections
            # overrun QEMU's accept backlog (EAGAIN on connect)
            ms = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            ms.settimeout(5.0)
            ms.connect(MON_SOCK)
            time.sleep(0.1)
            try:
                ms.recv(4096)
            except socket.timeout:
                pass
            # keep reading the serial: the desktop logs three lines per key
            # and a full host-side pty buffer would block it in its console
            # write, which looks exactly like a freeze
            for k in range(400):
                ms.sendall(b"sendkey a\n")
                drain(0.35)
                # QEMU answers each command; keep its socket empty
                try:
                    ms.settimeout(0.1)
                    while ms.recv(4096):
                        pass
                except socket.timeout:
                    pass
                ms.settimeout(5.0)
            ms.close()  # let QEMU serve the regular monitor connection again
            expect(r"\[desktop\] drop \d+ 'Stall' stalled(?=[\r\n])",
                   timeout=300.0, lookback=10**9)
            print("[pass] stalled gstall dropped")
            # the desktop must still be fully alive: move Files, launch a
            # fresh Terminal from the menu, focus it, type into it
            p0 = dpx(200, 95)
            mouse_move(200, 95)
            button(True)
            p1 = dpx(230, 115)
            mouse_move(230, 115)
            button(False)
            m = expect(r"\[desktop\] window (\d+) 'Files[^']*' moved to "
                       r"\((\d+),(\d+)\)(?=[\r\n])", timeout=90.0)
            exp = (p1[0] - (p0[0] - 72), p1[1] - (p0[1] - 82))
            assert (int(m.group(2)), int(m.group(3))) == exp, \
                f"Files moved to ({m.group(2)},{m.group(3)}), expected {exp}"
            click(20, 10)  # the Menu button
            expect(r"\[desktop\] menu open(?=[\r\n])", timeout=90.0)
            click(40, 34)  # the first entry: Terminal
            expect(r"\[desktop\] window 5 'Terminal' at "
                   r"\((-?\d+),(-?\d+)\) (\d+)x(\d+)(?=[\r\n])",
                   timeout=90.0)
            click(420, 140)  # on the new Terminal's title bar
            expect(r"\[desktop\] focus 5 'Terminal'(?=[\r\n])", timeout=90.0)
            sendkey("x")
            expect(r"\[desktop\] char 120(?=[\r\n])", timeout=90.0)
            send("kill %2")  # gstall: the desktop already dropped it
            read_until("malix:/# ", timeout=60.0)
            time.sleep(1.0)
            send("ps")
            read_until("PID", timeout=30.0)
            drain(1.0)
            last_ps = buf[buf.rindex("PID"):]
            # a ZOMBIE row is a process SIGTERM already killed, waiting for
            # the shell to reap it at its next prompt: that is not "alive"
            rows = re.findall(
                r"^\s*\d+\s+\d+\s+\d+\s+\d+\s+([A-Z]+)\s+\d+\s+(\S+)\s*$",
                last_ps, re.M)
            if any(state != "ZOMBIE" and name == "gstall" for state, name in rows):
                send("kill -9 %2")  # SIGTERM did not take: escalate
                read_until("malix:/# ", timeout=30.0)
                time.sleep(1.0)
            print("[pass] desktop responsive during/after the stall "
                  "(Files moved to %s, fresh gterm typed)" % (exp,))

        # --- 9. Menu -> Exit: the desktop and every client must be gone ---
        # launch a fresh Monitor first, so its EOF exit line is exercised
        # too (the first Monitor left through its close box with its own
        # exit line, as every client does now)
        click(20, 10)
        expect(r"\[desktop\] menu open(?=[\r\n])", timeout=45.0)
        click(40, 70)  # the third entry: Monitor
        expect(r"\[desktop\] window \d+ 'Monitor' at "
               r"\((-?\d+),(-?\d+)\) (\d+)x(\d+)(?=[\r\n])", timeout=90.0)
        # The screen a desktop leaves behind: wallpaper everywhere, the panel
        # included, and the white notice in the middle (the theme's text
        # colour, 0xE8EAF0 in desktop.c).  Its last frame used to stay up,
        # windows and all, so a desktop that left on Ctrl-Alt-Backspace looked
        # like one that froze.
        def stopped_screen(p):
            lit = sum(1 for y in range(340, 420) for x in range(0, 1024, 2)
                      if p(x, y) == (0xE8, 0xEA, 0xF0))
            return p(5, 10) == wall_c and p(900, 700) == wall_c and lit > 300

        click(20, 10)  # the Menu button again
        expect(r"\[desktop\] menu open(?=[\r\n])", timeout=45.0)
        click(40, 88)  # the fourth entry: Exit
        expect(r"\[desktop\] menu close 'Exit'(?=[\r\n])", timeout=45.0)
        expect(r"\[desktop\] exited(?=[\r\n])", timeout=45.0)
        pixel = wait_frame(stopped_screen)
        assert stopped_screen(pixel), \
            f"Menu -> Exit did not leave the stopped screen: panel pixel {pixel(5, 10)} " \
            f"(wallpaper {wall_c}), corner {pixel(900, 700)}"
        print("[pass] Menu -> Exit leaves the 'desktop has stopped' screen")
        time.sleep(2.0)  # the clients see EOF and leave
        send("ps")
        read_until("PID", timeout=30.0)
        drain(1.2)
        last_ps = buf[buf.rindex("PID"):]
        rows = re.findall(
            r"^\s*\d+\s+\d+\s+\d+\s+\d+\s+[A-Z]+\s+\d+\s+(\S+)\s*$",
            last_ps, re.M)
        for gone in ("gterm", "gfile", "gmon", "gstall"):
            assert gone not in rows, f"{gone} outlived the desktop: {rows}"
        # every client prints one exit line on the way out: gterm's counts
        # once per session (close box here, EOF at Menu -> Exit), the first
        # Monitor left through its close box, gfile and the second Monitor
        # see EOF
        assert buf.count("gterm: leaving") >= 1, "gterm printed no exit line"
        assert buf.count("gmon: leaving") == 1, \
            f"expected exactly one 'gmon: leaving' on the console, got {buf.count('gmon: leaving')}"
        for line in ("gfile: desktop gone", "gmon: desktop gone"):
            assert buf.count(line) == 1, \
                f"expected exactly one '{line}' on the console, got {buf.count(line)}"
        print("[pass] Menu -> Exit: desktop and all clients gone, one exit "
              "line each")

        # --- 10. second session: Ctrl-Alt-Backspace must end it too ---
        send("desktop gterm &")
        expect(r"\[desktop\] window 1 'Terminal' at ", timeout=90.0)
        sendkey("ctrl-alt-backspace")
        expect(r"\[desktop\] exited(?=[\r\n])", timeout=45.0)
        pixel = wait_frame(stopped_screen)
        assert stopped_screen(pixel), \
            f"Ctrl-Alt-Backspace did not leave the stopped screen: panel pixel {pixel(5, 10)}"
        print("[pass] Ctrl-Alt-Backspace ended the second session on the stopped screen")
        time.sleep(2.0)
        send("free")
        read_until("Cached:", timeout=60.0)
        m = re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", buf[marks[-1]:]
                      if marks else buf)
        assert m, "cannot parse free output after exit"
        free_after = int(m.group(3))
        assert free_after >= free_before - 128, \
            f"pages leaked: before={free_before} after={free_after}"
        print(f"[pass] no leaked pages (free pages before={free_before}, "
              f"after={free_after})")

        send("poweroff")
        proc.wait(timeout=90.0)
        assert proc.returncode == 0
        print("[pass] clean PSCI poweroff")

        print("\nAll desktop tests passed!")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
        os.close(master_fd)
        for p in (MON_SOCK, QMP_SOCK, PPM):
            if os.path.exists(p):
                os.unlink(p)


if __name__ == "__main__":
    sys.exit(main())
