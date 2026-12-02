#!/usr/bin/env python3
"""End-to-end VirtIO-GPU framebuffer + VirtIO-Input test for Malix."""

import os
import pty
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


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]
    mon_sock = "/tmp/malix_gpu_mon.sock"
    ppm_path = "/tmp/malix_gpu_screen.ppm"
    for p in (mon_sock, ppm_path):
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
        "-device", "virtio-gpu-device",
        "-device", "virtio-keyboard-device",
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
        raise RuntimeError(f"Timeout waiting for {marker!r}. Output:\n{buf}")

    def send(line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(master_fd, bytes([ch]))
            time.sleep(0.001)

    try:
        print("[test-gpu] Booting Malix with virtio-gpu + virtio-keyboard...")
        boot = read_until("malix:/# ", timeout=15.0)
        assert "[gpu]  virtio-gpu 640x480x32 BGRA framebuffer ready (/dev/fb0)" in boot, boot
        assert "[inp]  virtio-input event device ready (/dev/input" in boot, boot
        print("[pass] virtio-gpu 640x480x32 and virtio-input probed and initialized")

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
                off = (y * w + x) * 3
                rgb = (pixels[off], pixels[off + 1], pixels[off + 2])
                colors.add(rgb)
                if rgb != (0, 0, 0):
                    non_black += 1
                total_samples += 1

        assert len(colors) >= 20, f"expected rich rendered scene, only {len(colors)} colors"
        assert non_black > (total_samples * 8) // 10, "too many black pixels"
        print(f"[pass] QEMU screendump verified: {w}x{h}, {len(colors)} distinct colors, "
              f"{non_black}/{total_samples} non-black samples")

        # Verify virtio-keyboard event arrives via /dev/input
        send("gfx --input")
        time.sleep(0.3)
        monitor_cmd(mon_sock, "sendkey a")
        inp_out = read_until("malix:/# ", timeout=8.0)
        assert "[input] type=1 code=30 value=1" in inp_out, f"unexpected input:\n{inp_out}"
        print("[pass] virtio-input received live keyboard event (EV_KEY KEY_A press)")

        send("poweroff")
        proc.wait(timeout=10.0)
        assert proc.returncode == 0
        print("[pass] clean PSCI poweroff")
        print("\nAll VirtIO-GPU & VirtIO-Input tests passed!")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
        os.close(master_fd)
        for p in (mon_sock, ppm_path):
            if os.path.exists(p):
                os.unlink(p)


if __name__ == "__main__":
    sys.exit(main())
