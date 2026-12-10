#!/usr/bin/env python3
"""End-to-end VirtIO-Net + TCP/IP + ICMP ping + httpd + wget test for Malix."""

import http.server
import os
import pty
import select
import subprocess
import sys
import threading
import time
import tty
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402


class TestHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b"HOST_HTTP_OK_FROM_PYTHON\n"
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):
        pass


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]
    host_srv = http.server.ThreadingHTTPServer(("127.0.0.1", 18081), TestHandler)
    srv_thread = threading.Thread(target=host_srv.serve_forever, daemon=True)
    srv_thread.start()

    master_fd, slave_fd = pty.openpty()
    tty.setraw(slave_fd)
    gdb_port = qemu_hang.pick_gdb_port()
    cmd = [
        "qemu-system-aarch64",
        "-M", "virt,gic-version=2",
        "-cpu", "cortex-a53",
        "-m", "128M",
        "-smp", str(qemu_hang.default_cpus()),
        "-nographic",
        "-monitor", "none",
        *qemu_hang.gdb_args(gdb_port),
        "-netdev", "user,id=net0,hostfwd=tcp::18080-:80",
        "-device", "virtio-net-device,netdev=net0",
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
        print("[test-net] Booting Malix with virtio-net (SLIRP hostfwd :18080 -> :80)...")
        boot = read_until("malix:/# ", timeout=15.0)
        assert "[net]  virtio-net ready" in boot, boot
        assert "[net]  DHCP lease 10.0.2.15/255.255.255.0 gw 10.0.2.2" in boot, boot
        print("[pass] DHCP: the lease of QEMU's server, a reply of 548 bytes taken whole")
        assert "[net]  IPv4 stack initialized (ip=10.0.2.15 gw=10.0.2.2)" in boot, boot
        print("[pass] virtio-net + IPv4 stack initialized")

        # 1. ICMP ping to QEMU SLIRP gateway 10.0.2.2
        send("ping 10.0.2.2 2")
        ping_out = read_until("malix:/# ", timeout=10.0)
        assert "40 bytes from 10.0.2.2: icmp_seq=1" in ping_out, ping_out
        assert "2 transmitted, 2 received" in ping_out, ping_out
        print("[pass] ICMP ping to gateway 10.0.2.2 (2/2 received)")

        # 2. Outbound TCP client: Malix wget -> host Python HTTP server (10.0.2.2:18081)
        send("wget 10.0.2.2 18081 /hello")
        wget_out = read_until("malix:/# ", timeout=10.0)
        assert "HOST_HTTP_OK_FROM_PYTHON" in wget_out, wget_out
        print("[pass] Outbound TCP wget -> host HTTP server")

        # 3. Inbound TCP server: Malix httpd on port 80 <- curl/urllib from host :18080
        send("httpd 80 &")
        read_until("[httpd] listening on 10.0.2.15:80", timeout=8.0)
        time.sleep(0.2)

        with urllib.request.urlopen("http://127.0.0.1:18080/", timeout=8.0) as resp:
            assert resp.status == 200, resp.status
            body = resp.read().decode("utf-8")
            assert "Hello from Malix OS!" in body, body
            assert "Malix 0.1.0" in body, body
        print("[pass] Inbound TCP HTTP GET / served by Malix httpd (200 OK)")

        with urllib.request.urlopen("http://127.0.0.1:18080/motd", timeout=8.0) as resp:
            assert resp.status == 200, resp.status
            motd = resp.read().decode("utf-8")
            assert "Welcome to Malix 0.1.0" in motd, motd
        print("[pass] Inbound TCP HTTP GET /motd served /etc/motd from Malix VFS")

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
        print("\nAll VirtIO-Net & TCP/IP tests passed!")
        return 0
    finally:
        host_srv.shutdown()
        if proc.poll() is None:
            proc.kill()
        os.close(master_fd)


if __name__ == "__main__":
    sys.exit(main())
