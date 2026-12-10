#!/usr/bin/env python3
"""End-to-end desktop-app test for Malix: boots with the 1024x768 virtio
GPU, keyboard and tablet, starts `desktop -v gfile gmon` from the shell
and drives gfile and gmon through injected mouse and keyboard input.

Asserts on the desktop's -v serial log, on screendump pixels and on the
process list: window geometry, listing selection by keyboard, entering
directories, the text preview, gmon's once-a-second refresh (with and
without focus, covered and re-exposed), the close boxes, launching from
the menu and with an argument, and both apps exiting when the desktop
exits through its own menu.

Mouse moves go through QMP `input-send-event` (absolute, 0..32767);
HMP mouse_move does not reach the absolute tablet headless."""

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

MON_SOCK = "/tmp/d_mon.sock"
QMP_SOCK = "/tmp/d_qmp.sock"
PPM = "/tmp/d_screen.ppm"
W, H = 1024, 768

# palette entries of the two apps and the desktop, as 0x00RRGGBB
C_GFILE_BG = (16 << 16) | (20 << 8) | 28
C_GFILE_PANE = (11 << 16) | (14 << 8) | 20
C_GFILE_SEL = (32 << 16) | (76 << 8) | 120
C_DESKTOP_FOCUSED = 0x2F6FED


def monitor_cmd(sock_path, cmd):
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


def qmp_cmd(sock_path, name, args=None):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5.0)
    s.connect(sock_path)
    s.recv(4096)  # greeting
    s.sendall((json.dumps({"execute": "qmp_capabilities"}) + "\n").encode("ascii"))
    s.recv(4096)
    m = {"execute": name}
    if args is not None:
        m["arguments"] = args
    s.sendall((json.dumps(m) + "\n").encode("ascii"))
    time.sleep(0.2)
    return s.recv(65536).decode("utf-8", errors="replace")


def parse_ppm(path):
    data = open(path, "rb").read()
    lines = []
    pos = 0
    while len(lines) < 3:
        nl = data.index(b"\n", pos)
        line = data[pos:nl].decode("ascii").strip()
        pos = nl + 1
        if line and not line.startswith("#"):
            lines.append(line)
    assert lines[0] == "P6", lines[0]
    w, h = map(int, lines[1].split())
    assert (w, h) == (W, H), (w, h)
    return data[pos:]


def rgb_of(color):
    """A screendump PPM stores each pixel as R, G, B."""
    return ((color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF)


def main():
    kernel = sys.argv[1] if len(sys.argv) > 1 else "build/malix.elf"
    for p in (MON_SOCK, QMP_SOCK, PPM):
        if os.path.exists(p):
            os.unlink(p)

    master, slave = pty.openpty()
    tty.setraw(slave)
    gdb_port = qemu_hang.pick_gdb_port()
    cmd = [
        "qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a53",
        "-m", "256M", "-smp", str(qemu_hang.default_cpus()),
        "-nic", "none", "-display", "none",
        "-serial", "stdio",
        "-monitor", "unix:%s,server,nowait" % MON_SOCK,
        "-qmp", "unix:%s,server,nowait" % QMP_SOCK,
        *qemu_hang.gdb_args(gdb_port),
        "-device", "virtio-gpu-device,xres=1024,yres=768",
        "-device", "virtio-keyboard-device", "-device", "virtio-tablet-device",
        "-kernel", kernel,
    ]
    proc = subprocess.Popen(cmd, stdin=slave, stdout=slave, stderr=slave,
                            close_fds=True)
    os.close(slave)

    buf = ""
    fails = []
    cmd_at = 0  # where in buf the last send() was made

    def check(name, cond, detail=""):
        print("[%s] %s%s" % ("PASS" if cond else "FAIL", name,
                             ("  " + str(detail)) if detail else ""), flush=True)
        if not cond:
            fails.append(name)

    def drain(seconds=0.5):
        nonlocal buf
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            r, _, _ = select.select([master], [], [], 0.2)
            if r:
                chunk = os.read(master, 65536)
                if not chunk:
                    return
                buf += chunk.decode("utf-8", errors="replace")

    def read_until(marker, timeout=60.0):
        """Wait for the first marker after the command that was sent last
        (or anywhere, before any command): the shell prints a prompt for a
        background job at once, and that one must not pass for the prompt
        that follows the next command's output."""
        nonlocal buf
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if buf.find(marker, cmd_at) >= 0:
                return buf
            r, _, _ = select.select([master], [], [], 0.2)
            if r:
                chunk = os.read(master, 4096)
                if not chunk:
                    break
                buf += chunk.decode("utf-8", errors="replace")
            elif proc.poll() is not None:
                break
        raise RuntimeError(qemu_hang.format_timeout(
            "timeout waiting for %r; tail:\n%s" % (marker, buf[-3000:]),
            gdb_port, kernel_path=kernel, proc=proc,
        ))

    def send(line):
        nonlocal cmd_at
        drain(0.3)  # what was still in flight belongs to before this command
        cmd_at = len(buf)
        for ch in (line + "\n").encode():
            os.write(master, bytes([ch]))
            time.sleep(0.002)

    def mouse_move(x, y):
        ax = x * 32767 // (W - 1)
        ay = y * 32767 // (H - 1)
        qmp_cmd(QMP_SOCK, "input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": ax}},
            {"type": "abs", "data": {"axis": "y", "value": ay}}]})
        time.sleep(0.12)

    def press(x, y):
        mouse_move(x, y)
        qmp_cmd(QMP_SOCK, "input-send-event", {"events": [
            {"type": "btn", "data": {"down": True, "button": "left"}}]})
        time.sleep(0.1)

    def release():
        qmp_cmd(QMP_SOCK, "input-send-event", {"events": [
            {"type": "btn", "data": {"down": False, "button": "left"}}]})
        time.sleep(0.2)

    def click(x, y):
        press(x, y)
        release()

    def sendkey(key):
        monitor_cmd(MON_SOCK, "sendkey " + key)
        time.sleep(0.15)

    def dump(save=None):
        if os.path.exists(PPM):
            os.unlink(PPM)
        monitor_cmd(MON_SOCK, "screendump " + PPM)
        deadline = time.monotonic() + 10
        while not os.path.exists(PPM) and time.monotonic() < deadline:
            time.sleep(0.1)
        pix = parse_ppm(PPM)
        if save:
            open(save, "wb").write(open(PPM, "rb").read())
        return pix

    def region(pix, x0, y0, x1, y1):
        out = bytearray()
        for y in range(y0, y1):
            off = (y * W + x0) * 3
            out += pix[off:off + (x1 - x0) * 3]
        return bytes(out)

    def pixel(pix, x, y):
        off = (y * W + x) * 3
        return (pix[off], pix[off + 1], pix[off + 2])

    def windows_so_far():
        return re.findall(r"\[desktop\] window (\d+) '([^']*)' at "
                          r"\((-?\d+),(-?\d+)\) (\d+)x(\d+)", buf)

    def ps_run():
        send("ps")
        read_until("malix:/# ", timeout=25.0)
        start = buf.rfind("PID   PPID")
        seg = buf[start:]
        end = seg.find("malix:/#")
        if end >= 0:
            seg = seg[:end]
        return re.findall(r"\b(gfile|gmon|gterm|desktop)\b", seg)

    SEL = rgb_of(C_GFILE_SEL)

    try:
        print("[test-apps] booting (1024x768 virtio-gpu, keyboard + tablet)...")
        read_until("malix:/# ", timeout=180.0)
        send("mkdir /tmp/apps")
        read_until("malix:/# ", timeout=20.0)
        send("echo hello-from-a > /tmp/apps/a.txt")
        read_until("malix:/# ", timeout=20.0)
        send("free")
        read_until("malix:/# ", timeout=20.0)
        free_before = int(re.findall(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)",
                                     buf)[-1][2])

        send("desktop -v gfile gmon &")
        read_until("launch /bin/gmon", timeout=90.0)
        drain(2.5)
        wins = windows_so_far()
        check("desktop launched gfile+gmon", len(wins) == 2, wins)
        check("gfile window 24,34 562x422",
              (int(wins[0][2]), int(wins[0][3]), int(wins[0][4]), int(wins[0][5]))
              == (24, 34, 562, 422))
        check("gmon window 48,58 562x382",
              (int(wins[1][2]), int(wins[1][3]), int(wins[1][4]), int(wins[1][5]))
              == (48, 58, 562, 382))

        # gmon refreshes with no window focused and no events at all
        pix_a = dump()
        time.sleep(1.4)
        pix_b = dump()
        ra = region(pix_a, 57, 129, 249, 145)   # gmon uptime line
        rb = region(pix_b, 57, 129, 249, 145)
        check("gmon refresh tick with no focus and no events", ra != rb)

        # drag gmon out of gfile's way; the -v line reports where it landed
        mark = len(buf)
        press(300, 68)
        for k in range(1, 9):
            mouse_move(300 + 18 * k, 68 + 29 * k)
        release()
        drain(0.8)
        mv = re.search(r"\[desktop\] window 2 'Monitor' moved to \((-?\d+),(-?\d+)\)",
                       buf[mark:])
        check("gmon drag", bool(mv))
        gox, goy = (int(mv.group(1)), int(mv.group(2))) if mv else (192, 290)
        upreg = (gox + 9, goy + 71, gox + 200, goy + 87)  # uptime line, screen

        # focus gfile and navigate by keyboard to tmp/, at the row the root
        # listing gives it: after the directories the payload keeps in /
        click(25 + 100, 55 + 24 + 9 * 16 + 8)
        drain(0.5)
        pix = dump()
        check("gfile focused on client click",
              pixel(pix, 300, 44) == rgb_of(C_DESKTOP_FOCUSED), pixel(pix, 300, 44))
        sendkey("down"); drain(0.4)
        pix = dump()
        check("Down selects row 0",
              pixel(pix, 25 + 170, 55 + 24 + 8) == SEL,
              pixel(pix, 25 + 170, 55 + 24 + 8))
        mark = len(buf)
        send("ls /")
        read_until("malix:/# ", timeout=20.0)
        root_dirs = re.findall(r"^d\s+\d+\s+(\S+)/", buf[mark:], re.M)
        tmp_row = root_dirs.index("tmp")
        for _ in range(tmp_row):
            sendkey("down")
        drain(0.4)
        pix = dump()
        check("%dx Down selects tmp/ (row %d)" % (tmp_row, tmp_row),
              pixel(pix, 25 + 170, 55 + 24 + tmp_row * 16 + 8) == SEL,
              pixel(pix, 25 + 170, 55 + 24 + tmp_row * 16 + 8))
        sendkey("ret"); drain(0.8)             # enter /tmp
        sendkey("down"); drain(0.4)            # select apps/
        pix = dump()
        check("/tmp listing: row 0 selected",
              pixel(pix, 25 + 170, 55 + 24 + 8) == SEL,
              pixel(pix, 25 + 170, 55 + 24 + 8))
        sendkey("ret"); drain(0.8)             # enter /tmp/apps
        sendkey("down"); drain(0.4)            # select a.txt
        sendkey("ret"); drain(0.8)             # open the preview
        pix = dump()
        pane = rgb_of(C_GFILE_PANE)
        body = region(pix, 308, 105, 576, 125)
        textpx = sum(1 for i in range(0, len(body), 3) if body[i:i + 3] != bytes(pane))
        check("preview pane shows a.txt text", textpx > 30, "textpx=%d" % textpx)
        sendkey("backspace"); drain(0.6)       # up to /tmp
        sendkey("backspace"); drain(0.6)       # up to /
        sendkey("end"); drain(0.4)
        pix = dump()
        last_row = len(root_dirs) - 1
        check("End selects last row",
              pixel(pix, 25 + 170, 55 + 24 + last_row * 16 + 8) == SEL,
              pixel(pix, 25 + 170, 55 + 24 + last_row * 16 + 8))
        sendkey("home"); drain(0.4)
        pix = dump()
        check("Home selects first row",
              pixel(pix, 25 + 170, 55 + 24 + 8) == SEL,
              pixel(pix, 25 + 170, 55 + 24 + 8))

        # gmon keeps ticking once it is raised again (gfile owned the input)
        click(gox + 520, goy + 10)             # visible part of gmon's title
        drain(0.5)
        pix_a = dump()
        time.sleep(1.4)
        pix_b = dump()
        ra = region(pix_a, upreg[0], upreg[1], upreg[2], upreg[3])
        rb = region(pix_b, upreg[0], upreg[1], upreg[2], upreg[3])
        check("gmon ticks while raised (input was gfile's)", ra != rb)

        # covering the uptime line with gfile, then re-exposing: the desktop
        # recomposites from its per-window backing store; no repaint request
        # exists and the client does not need one
        click(25 + 300, 34 + 10)               # raise gfile over gmon
        drain(0.6)
        pix_c = dump()
        check("gfile covers gmon uptime area",
              pixel(pix_c, 300, 370) == rgb_of(C_GFILE_BG), pixel(pix_c, 300, 370))
        time.sleep(1.5)                        # gmon ticks twice, unseen
        click(gox + 520, goy + 10)             # raise gmon again
        drain(0.5)
        pix_d = dump()
        rd = region(pix_d, upreg[0], upreg[1], upreg[2], upreg[3])
        check("exposed uptime line restored from backing store", rd != ra)
        time.sleep(1.4)
        pix_e = dump()
        re_ = region(pix_e, upreg[0], upreg[1], upreg[2], upreg[3])
        check("gmon keeps ticking after re-expose", re_ != rd)

        # the menu: Files, Monitor, Terminal
        click(23, 11); drain(0.6)
        click(50, 53); drain(2.0)              # Files
        wins = windows_so_far()
        check("menu launched gfile #3", len(wins) == 3 and wins[2][1] == "Files: /"
              and (int(wins[2][2]), int(wins[2][3])) == (72, 82), wins[-1:])
        click(23, 11); drain(0.6)
        click(50, 71); drain(2.0)              # Monitor
        wins = windows_so_far()
        check("menu launched gmon #4", len(wins) == 4 and wins[3][1] == "Monitor"
              and (int(wins[3][2]), int(wins[3][3])) == (96, 106), wins[-1:])
        click(23, 11); drain(0.6)
        click(50, 35); drain(2.0)              # Terminal
        wins = windows_so_far()
        check("menu launched gterm #5", len(wins) == 5 and wins[4][1] == "Terminal"
              and (int(wins[4][2]), int(wins[4][3])) == (120, 130), wins[-1:])

        # an argument from a shell: the serial shell is still usable
        send("gfile /tmp/apps &")
        drain(2.5)
        wins = windows_so_far()
        check("serial shell launched gfile /tmp/apps", len(wins) == 6 and
              wins[5][1] == "Files: /tmp/apps", wins[-1:])

        # desktop character table probe: which letters do keys type?
        w5 = wins[4]
        tox, toy = int(w5[2]), int(w5[3])
        click(tox + 300, toy + 10)             # focus the terminal
        drain(0.4)
        mark = len(buf)
        for ch in "abcdefghijklmnopqrstuvwxyz":
            sendkey(ch)
            time.sleep(0.08)
        drain(0.8)
        seg = buf[mark:]
        pairs = re.findall(r"\[desktop\] key (\d+) down(?:\r*\n)"
                           r"\[desktop\] char (\d+)(?:\r*\n)?", seg)
        pressed = re.findall(r"\[desktop\] key (\d+) down(?:\r*\n)", seg)
        # the letter keycodes are not contiguous: 30..38 = a..l (home row),
        # 44..50 = z..m; a correct table types the letter of the keycode
        expect = {30: 'a', 31: 's', 32: 'd', 33: 'f', 34: 'g', 35: 'h', 36: 'j',
                  37: 'k', 38: 'l', 44: 'z', 45: 'x', 46: 'c', 47: 'v', 48: 'b',
                  49: 'n', 50: 'm'}
        gotmap = {}
        for code_s, char_s in pairs:
            code = int(code_s)
            if code in expect:
                gotmap[code] = chr(int(char_s))
        bad = [(expect[c], gotmap.get(c, "-")) for c in sorted(expect)
               if gotmap.get(c) != expect[c]]
        check("26 key presses captured for the probe", len(pressed) >= 26,
              "pressed=%d" % len(pressed))
        print("[keymap] wrong or missing chars: %s" % bad, flush=True)
        check("desktop char table types every letter", len(bad) == 0)

        # close boxes: the menu-launched pair must exit their processes,
        # each with its one exit line
        names = ps_run()
        check("before closes: 3x gfile 2x gmon 1x gterm",
              names.count("gfile") == 3 and names.count("gmon") == 2
              and names.count("gterm") == 1, names)
        mark = len(buf)
        click(96 + 562 - 11, 106 + 11)         # gmon #4 close box (centre)
        drain(1.2)
        check("gmon prints its exit line on the close box",
              "gmon: leaving" in buf[mark:], buf[mark:][-300:])
        names = ps_run()
        check("close box exits gmon #4", names.count("gmon") == 1, names)
        mark = len(buf)
        click(72 + 562 - 11, 82 + 11)          # gfile #3 close box (centre)
        drain(1.2)
        check("gfile prints its exit line on the close box",
              "gfile: leaving" in buf[mark:], buf[mark:][-300:])
        names = ps_run()
        check("close box exits gfile #3", names.count("gfile") == 2, names)

        # desktop exits through its own menu: the clients must notice
        click(23, 11); drain(0.6)
        mark = len(buf)
        click(50, 89)                          # Exit
        drain(5.0)                             # the clients see the hang-up
        seg = buf[mark:]
        check("menu Exit closes the desktop",
              "menu close 'Exit'" in seg and "[desktop] exited" in seg)
        check("gfile reports desktop gone", "gfile: desktop gone" in seg, seg[-300:])
        check("gmon reports desktop gone", "gmon: desktop gone" in seg, seg[-300:])
        drain(1.5)                             # let init reap the exited clients
        send("ps")
        read_until("malix:/# ", timeout=25.0)
        tail = buf[buf.rfind("PID   PPID"):]
        tail = tail[:tail.find("malix:/#")] if "malix:/#" in tail else tail
        live = re.findall(r"\s+\d+\s+(?!ZOMBIE)\w+\s+\d+\s+(gfile|gmon)\r?$",
                          tail, re.MULTILINE)
        check("no live gfile/gmon after desktop exit", len(live) == 0, tail[-400:])

        send("free")
        read_until("malix:/# ", timeout=25.0)
        free_after = int(re.findall(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)",
                                    buf)[-1][2])
        print("[free] after: free pages = %d" % free_after, flush=True)
        check("no page leaks (free pages within 64 of baseline)",
              abs(free_after - free_before) <= 64,
              "before=%d after=%d" % (free_before, free_after))

        send("poweroff")
        try:
            rc = proc.wait(timeout=30.0)
            check("clean poweroff", rc == 0, "rc=%d" % rc)
        except subprocess.TimeoutExpired:
            diag = qemu_hang.diagnose(gdb_port, kernel_path=kernel, proc=proc)
            proc.kill()
            check("clean poweroff", False, "timed out after 30s\n" + diag)
        print("[test-apps] %s" % ("ALL PASS" if not fails else "FAILS=%s" % fails),
              flush=True)
        return 0 if not fails else 1
    except Exception:
        try:
            proc.kill()
        except OSError:
            pass
        raise


sys.exit(main())
