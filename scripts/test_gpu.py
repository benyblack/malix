#!/usr/bin/env python3
"""End-to-end VirtIO-GPU framebuffer + VirtIO-Input test for Malix.

Covers the pinned 640x480 scanout, the raycaster whole-frame path, the
FBIO_BLIT/FBIO_FLUSH_RECT quadrant path, live keyboard events, and
monitor-injected absolute-pointer + button events reaching /dev/input
from a second virtio-input device (the tablet).
"""

import json
import os
import re
import pty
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


def qmp_cmd(sock_path: str, cmd: tuple[str, dict]) -> None:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(5.0)
    s.connect(sock_path)
    s.recv(4096)  # greeting
    s.sendall((json.dumps({"execute": "qmp_capabilities"}) + "\n").encode("ascii"))
    s.recv(4096)
    s.sendall((json.dumps({"execute": cmd[0], "arguments": cmd[1]}) + "\n").encode("ascii"))
    time.sleep(0.3)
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


def pixel_at(pixels: bytes, w: int, x: int, y: int) -> tuple[int, int, int]:
    off = (y * w + x) * 3
    return (pixels[off], pixels[off + 1], pixels[off + 2])


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]
    mon_sock = "/tmp/malix_gpu_mon.sock"
    qmp_sock = "/tmp/malix_gpu_qmp.sock"
    ppm_path = "/tmp/malix_gpu_screen.ppm"
    for p in (mon_sock, qmp_sock, ppm_path):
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
        # Pin the mode so the 640x480 assertions below stay exact
        "-device", "virtio-gpu-device,xres=640,yres=480",
        "-device", "virtio-keyboard-device",
        "-device", "virtio-tablet-device",
        "-kernel", kernel_elf,
    ]
    proc = subprocess.Popen(
        cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
    )
    os.close(slave_fd)

    def read_until(marker: str, timeout: float = 12.0) -> str:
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

    try:
        print("[test-gpu] Booting Malix with virtio-gpu + virtio-keyboard + virtio-tablet...")
        boot = read_until("malix:/# ", timeout=15.0)
        assert "[gpu]  virtio-gpu 640x480x32 BGRA framebuffer ready (/dev/fb0)" in boot, boot
        assert "[inp]  virtio-input event device ready (/dev/input" in boot, boot
        assert "[inp]  virtio-input event device 1 ready (/dev/input" in boot, boot
        print("[pass] virtio-gpu pinned 640x480x32; both virtio-input devices probed")

        send("gfx")
        out = read_until("malix:/# ", timeout=12.0)
        assert "[gfx] rendered 640x480x32 desktop + 3D raycaster to /dev/fb0" in out, out
        print("[pass] /bin/gfx rendered desktop + 3D raycaster to /dev/fb0")

        monitor_cmd(mon_sock, f"screendump {ppm_path}")
        assert os.path.exists(ppm_path), "screendump file not created"
        w, h, pixels = parse_ppm(ppm_path)
        assert (w, h) == (640, 480), f"expected 640x480, got {w}x{h}"

        # Sample pixels across desktop, raycaster walls, and palette swatches
        colors = set()
        non_black = 0
        total_samples = 0
        for y in range(0, h, 4):
            for x in range(0, w, 4):
                rgb = pixel_at(pixels, w, x, y)
                colors.add(rgb)
                if rgb != (0, 0, 0):
                    non_black += 1
                total_samples += 1

        assert len(colors) >= 20, f"expected rich rendered scene, only {len(colors)} colors"
        assert non_black > (total_samples * 8) // 10, "too many black pixels"
        print(f"[pass] QEMU screendump verified: {w}x{h}, {len(colors)} distinct colors, "
              f"{non_black}/{total_samples} non-black samples")

        # Verify virtio-keyboard event arrives via /dev/input.  A sendkey
        # delivers press + release (each followed by EV_SYN), so read all
        # four to leave the ring empty for the next stage.
        send("gfx --input 4")
        time.sleep(0.3)
        monitor_cmd(mon_sock, "sendkey a")
        inp_out = read_until("malix:/# ", timeout=8.0)
        assert "[input] type=1 code=30 value=1" in inp_out, f"unexpected input:\n{inp_out}"
        print("[pass] virtio-input received live keyboard event (EV_KEY KEY_A press)")

        # A non-blocking read on an empty queue answers EAGAIN at once
        # instead of sleeping (a reader that drains /dev/input until EAGAIN)
        send("gfx --input-nb 10")
        nb_out = read_until("malix:/# ", timeout=8.0)
        assert "[input] nothing waiting (EAGAIN)" in nb_out, (
            f"non-blocking read on an empty queue did not answer EAGAIN:\n{nb_out[-600:]}"
        )
        assert "[input] type=" not in nb_out.split("gfx --input-nb 10", 1)[1].split(
            "nothing waiting", 1)[0], nb_out[-600:]
        print("[pass] /dev/input read with O_NONBLOCK returns EAGAIN on an empty queue")

        # FBIO_BLIT + FBIO_FLUSH_RECT: four coloured quadrants, sampled at
        # each quadrant's centre (no whole-frame write happens in this mode)
        send("gfx --blit")
        out = read_until("malix:/# ", timeout=12.0)
        assert "[gfx] blitted 2x2 quadrants over 640x480 via FBIO_BLIT" in out, out
        if os.path.exists(ppm_path):
            os.unlink(ppm_path)
        monitor_cmd(mon_sock, f"screendump {ppm_path}")
        assert os.path.exists(ppm_path), "screendump file not created"
        w2, h2, pixels2 = parse_ppm(ppm_path)
        assert (w2, h2) == (640, 480), f"expected 640x480, got {w2}x{h2}"
        expected = {
            (w2 // 4, h2 // 4): (0xDC, 0x26, 0x26),          # red   (top left)
            (3 * w2 // 4, h2 // 4): (0x22, 0xC5, 0x5E),      # green (top right)
            (w2 // 4, 3 * h2 // 4): (0x3B, 0x82, 0xF6),      # blue  (bottom left)
            (3 * w2 // 4, 3 * h2 // 4): (0xF5, 0xF5, 0xF5),  # white (bottom right)
        }
        tol = 8
        for (sx, sy), want in expected.items():
            got = pixel_at(pixels2, w2, sx, sy)
            assert all(abs(got[i] - c) <= tol for i, c in enumerate(want)), (
                f"quadrant centre ({sx},{sy}): expected ~{want}, got {got}"
            )
        print("[pass] FBIO_BLIT + FBIO_FLUSH_RECT quadrants sampled correct colors")

        # Monitor-injected absolute pointer + button events reach /dev/input
        # from the tablet (the second virtio-input device): two moves
        # (EV_ABS X/Y + EV_SYN each), a press and a release = 10 events
        send("gfx --input 10")
        time.sleep(1.5)

        def abs_move(x: int, y: int) -> tuple[str, dict]:
            return ("input-send-event", {"events": [
                {"type": "abs", "data": {"axis": "x", "value": x}},
                {"type": "abs", "data": {"axis": "y", "value": y}},
            ]})

        qmp_cmd(qmp_sock, abs_move(16384, 16384))
        qmp_cmd(qmp_sock, abs_move(24000, 8000))
        qmp_cmd(qmp_sock, ("input-send-event",
                           {"events": [{"type": "btn", "data": {"down": True, "button": "left"}}]}))
        qmp_cmd(qmp_sock, ("input-send-event",
                           {"events": [{"type": "btn", "data": {"down": False, "button": "left"}}]}))
        inp_out = read_until("malix:/# ", timeout=12.0)
        for needle in (
            "[input] type=3 code=0 value=16384",  # EV_ABS ABS_X
            "[input] type=3 code=1 value=16384",  # EV_ABS ABS_Y
            "[input] type=3 code=0 value=24000",
            "[input] type=3 code=1 value=8000",
            "[input] type=1 code=272 value=1",    # EV_KEY BTN_LEFT press
            "[input] type=1 code=272 value=0",    # EV_KEY BTN_LEFT release
        ):
            assert needle in inp_out, f"missing {needle!r} in mouse event output:\n{inp_out}"
        assert "[fail]" not in inp_out, inp_out
        print("[pass] virtio-tablet delivered monitor-injected ABS moves and BTN_LEFT")

        # ...and a non-blocking reader gets queued events, then EAGAIN
        qmp_cmd(qmp_sock, abs_move(8192, 8192))
        qmp_cmd(qmp_sock, abs_move(24576, 24576))
        send("gfx --input-nb 10")
        nb_out = read_until("malix:/# ", timeout=8.0)
        for needle in ("[input] type=3 code=0 value=8192",
                       "[input] type=3 code=0 value=24576",
                       "[input] nothing waiting (EAGAIN)"):
            assert needle in nb_out, f"missing {needle!r} in:\n{nb_out[-800:]}"
        assert nb_out.count("[input] type=") == 6, nb_out[-800:]
        print("[pass] /dev/input read with O_NONBLOCK drains queued events, then EAGAIN")

        # An input storm while a reader drains /dev/input in a tight loop:
        # every event the queue holds comes out, EAGAIN ends each drain, and
        # the guest is still there afterwards
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(5.0)
        s.connect(qmp_sock)
        s.recv(4096)
        s.sendall(b'{"execute":"qmp_capabilities"}\n')
        s.recv(4096)
        send("gfx --input-storm 2500")
        time.sleep(0.8)
        for i in range(300):
            v = (i * 97) % 32768
            s.sendall((json.dumps({"execute": "input-send-event", "arguments": {"events": [
                {"type": "abs", "data": {"axis": "x", "value": v}},
                {"type": "abs", "data": {"axis": "y", "value": 32767 - v}}]}}) + "\n").encode("ascii"))
        s.close()
        storm_out = read_until("malix:/# ", timeout=30.0)
        m = re.search(r"\[input\] storm: (\d+) events in 2500 ms", storm_out)
        assert m is not None, f"the reader did not come back from the storm:\n{storm_out[-600:]}"
        assert int(m.group(1)) >= 50, f"only {m.group(1)} events through the storm:\n{storm_out[-600:]}"
        print(f"[pass] input storm: {m.group(1)} events read while the device flooded the queue, guest alive")

        # The same flood with nobody reading: the queue holds 255 events
        # (INPUT_RING_CAP - 1), the excess is dropped, and what comes later
        # still arrives -- an overflow costs events, never delivery.  A flood
        # has to be built of small reports: the device hands one report over
        # whole or not at all, and has 32 buffers for it
        s2 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s2.settimeout(5.0)
        s2.connect(qmp_sock)
        s2.recv(4096)
        s2.sendall(b'{"execute":"qmp_capabilities"}\n')
        s2.recv(4096)
        for i in range(300):
            v = (i * 131) % 32768
            s2.sendall((json.dumps({"execute": "input-send-event", "arguments": {"events": [
                {"type": "abs", "data": {"axis": "x", "value": v}},
                {"type": "abs", "data": {"axis": "y", "value": 32767 - v}}]}}) + "\n").encode("ascii"))
        s2.close()
        time.sleep(4.0)
        send("gfx --input-nb 1000")
        flood_out = read_until("malix:/# ", timeout=60.0)
        flood_lines = [ln for ln in flood_out.splitlines() if "[input]" in ln]
        assert len(flood_lines) == 256 and flood_lines[-1].endswith("nothing waiting (EAGAIN)"), (
            f"an unread flood should leave exactly 255 events, then EAGAIN:\n"
            f"{len(flood_lines)} [input] lines; last: {flood_lines[-1:]}\n{flood_out[-500:]}")
        print("[pass] an unread flood leaves 255 queued events, then EAGAIN (excess dropped)")
        qmp_cmd(qmp_sock, abs_move(4096, 4096))
        qmp_cmd(qmp_sock, abs_move(20480, 20480))
        send("gfx --input-nb 10")
        after_out = read_until("malix:/# ", timeout=12.0)
        ev_lines = [ln.split("] ", 1)[1].strip() for ln in after_out.splitlines() if "[input] type=" in ln]
        assert ev_lines == ["type=3 code=0 value=4096", "type=3 code=1 value=4096",
                            "type=0 code=0 value=0", "type=3 code=0 value=20480",
                            "type=3 code=1 value=20480", "type=0 code=0 value=0"], (
            f"events after the overflow are not the two fresh moves:\n{after_out[-800:]}")
        print("[pass] input still arrives after the overflow: the next two moves, exact")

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
        print("\nAll VirtIO-GPU & VirtIO-Input tests passed!")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
        os.close(master_fd)
        for p in (mon_sock, qmp_sock, ppm_path):
            if os.path.exists(p):
                os.unlink(p)


if __name__ == "__main__":
    sys.exit(main())
