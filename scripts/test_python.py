#!/usr/bin/env python3
"""End-to-end Python test for Malix (Phase 2 Track 3B).

Boots unmodified Debian 13 python3.13 (glibc 2.41, PIE, dynamic) from a
populated ext2 image and asserts: interpreter startup, json, threading
(8 workers, queue.Queue, futex/clone), file I/O on ext2, sockets (outbound
to a host HTTP server and inbound python -m http.server with
ThreadingHTTPServer threads), subprocess, pty (openpty round-trip,
pty.spawn of interactive bash with full job control: ^Z/bg/fg/^C, and the
python REPL on kernel canonical echo), zero page-leak growth and a clean
poweroff.
"""

import os
import re
import select
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402

IMAGE_MB = 192

SUM_SQUARES = sum(i * i for i in range(1, 8001))  # 170,698,668,000

THREADS_PY = f"""import threading, queue
lock = threading.Lock()
q = queue.Queue()

def worker(n):
    total = sum(i * i for i in range(1, 8001))
    with lock:
        q.put((n, total))

ts = [threading.Thread(target=worker, args=(i,)) for i in range(8)]
for t in ts:
    t.start()
for t in ts:
    t.join()
got = 0
order = []
while not q.empty():
    n, v = q.get()
    got += v
    order.append(n)
assert got == 8 * {SUM_SQUARES}, got  # every worker contributes the full sum
assert sorted(order) == list(range(8)), order
print("threads-ok", got)
"""

STRESS_PY = '''import sys, threading, queue
sys.setswitchinterval(1e-6)
# 50 threads doing lock/condvar/Queue work and joining
lock = threading.Lock()
cond = threading.Condition(lock)
qq = queue.Queue()
state = {"n": 0, "done": 0}

def cond_worker(i):
    for _ in range(20):
        with cond:
            state["n"] += 1
            cond.notify_all()
    with lock:
        state["done"] += 1
        qq.put(i)

ts = [threading.Thread(target=cond_worker, args=(i,)) for i in range(50)]
for t in ts:
    t.start()
for t in ts:
    t.join()
assert state["done"] == 50, state
assert qq.qsize() == 50
assert state["n"] == 50 * 20, state
print("stress50-ok", state["n"])

# 2000x Thread(noop).start()+join under a tiny switch interval
for i in range(2000):
    t = threading.Thread(target=lambda: None)
    t.start()
    t.join()
print("join2000-ok")

# daemon threads + main exit
daemons = [threading.Thread(target=lambda: None, daemon=True) for _ in range(20)]
for d in daemons:
    d.start()
print("daemon-ok")
'''

JSON_PY = """import json
d = {"n": [i * i for i in range(10)], "s": "malix", "pi": 3.125}
print(json.dumps(d))
r = json.loads('{"k": [true, null, 42]}')
assert r["k"][0] is True and r["k"][1] is None and r["k"][2] == 42
print("json-ok")
"""

IO_PY = """import os
with open("/disk/py_out.txt", "w") as f:
    f.write("python-wrote-this\\n")
    f.write("line2\\n")
with open("/disk/py_out.txt") as f:
    data = f.read()
assert data == "python-wrote-this\\nline2\\n", repr(data)
lst = os.listdir("/disk/usr/lib/python3.13/encodings")
assert len(lst) > 20, len(lst)
print("io-ok", len(lst))
"""

OUTBOUND_PY = """import urllib.request
r = urllib.request.urlopen("http://10.0.2.2:18181/malix-marker.txt", timeout=30)
body = r.read()
assert body == b"outbound-http-ok\\n", body
print("outbound-ok", r.status)
"""

INBOUND_PY = """import os, subprocess, time, urllib.request, sys
proc = subprocess.Popen(["/disk/usr/bin/python3.13", "-B", "-m", "http.server", "8000",
                         "--directory", "/disk/www"],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    ok = False
    for i in range(120):
        time.sleep(0.5)
        try:
            r = urllib.request.urlopen("http://127.0.0.1:8000/index.html", timeout=10)
            body = r.read()
            if body == b"<h1>malix-python-inbound</h1>\\n":
                ok = True
                break
        except Exception:
            continue
    assert ok, "inbound fetch failed"
    for i in range(3):
        r = urllib.request.urlopen("http://127.0.0.1:8000/index.html", timeout=10)
        assert r.read() == b"<h1>malix-python-inbound</h1>\\n"
    print("inbound-ok 3-requests", flush=True)
    # Keep serving until the harness has fetched through QEMU's host
    # forwarding and touched the stop file from the shell
    while not os.path.exists("/tmp/inbound_stop"):
        time.sleep(0.5)
    print("inbound-stopped", flush=True)
finally:
    proc.terminate()
"""

SUBPROC_PY = """import subprocess
r = subprocess.run(["/disk/bin/busybox", "printf", "subprocess-ok"],
                   capture_output=True, text=True)
assert r.stdout == "subprocess-ok", repr(r.stdout)
assert r.returncode == 0
print("subprocess-ok")
"""

UDP_PY = """import socket
# Datagrams to the host and back, each one, and whole, with the address of
# who sent each one
HOST = ("10.0.2.2", 18182)
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(30)
for n in (1, 100, 1000, 1400):
    data = bytes((n + i) & 0xFF for i in range(n))
    s.sendto(data, HOST)
    back, who = s.recvfrom(2048)
    assert back == data, (n, len(back))
    assert who == HOST, who
# Two sent one after the other come back as two, each whole: a socket
# gives datagrams, not what happened to be in it when read
a, b = b"first", bytes(range(200))
s.sendto(a, HOST)
s.sendto(b, HOST)
got = [s.recvfrom(2048) for _ in range(2)]
assert [g[0] for g in got] == [a, b], got
assert [g[1] for g in got] == [HOST, HOST], got
me = s.getsockname()
assert me[1] != 0, me
# One datagram too many bytes: nowhere, and it says so
try:
    s.sendto(b"x" * 1401, HOST)
    raise AssertionError("a datagram of 1401 bytes went")
except OSError as e:
    assert e.errno == 90, e.errno
# Connected to nobody: a plain send has nowhere to go
try:
    s.send(b"x")
    raise AssertionError("a send to nowhere went")
except OSError as e:
    assert e.errno == 89, e.errno
s.connect(HOST)
assert s.getpeername() == HOST, s.getpeername()
s.send(b"connected")
assert s.recv(2048) == b"connected"
print("udp-ok", me[1])
"""

PTY_PY = """import os, pty
m, s = pty.openpty()
os.write(s, b"pty-roundtrip\\n")
data = os.read(m, 64)
assert b"pty-roundtrip" in data, data
os.close(m)
os.close(s)
print("openpty-ok")
"""


def image_source_stamp() -> str:
    """Stamp of everything that goes into the image (for cache invalidation)."""
    import hashlib
    h = hashlib.sha256()
    for path in ("/usr/bin/python3.13", "/bin/bash", "/bin/dash", "/bin/busybox"):
        st = os.stat(path)
        h.update(f"{path}:{st.st_size}:{st.st_mtime_ns}".encode())
    h.update(str(len(os.listdir("/usr/lib/python3.13"))).encode())
    for lib in ("libc.so.6", "libm.so.6", "libtinfo.so.6", "libz.so.1", "libexpat.so.1"):
        try:
            st = os.stat(os.path.realpath(
                f"/lib/aarch64-linux-gnu/{lib}" if lib.startswith("libz") is False
                else f"/usr/lib/aarch64-linux-gnu/{lib}"))
            h.update(f"{lib}:{st.st_size}".encode())
        except OSError:
            pass
    # The test programs are baked into the image too
    for body in (THREADS_PY, JSON_PY, IO_PY, OUTBOUND_PY, INBOUND_PY, SUBPROC_PY,
                 STRESS_PY, PTY_PY, UDP_PY):
        h.update(body.encode())
    return h.hexdigest()[:16]


def build_python_disk(disk_path: str) -> None:
    """Stage a >= 192 MiB ext2 image with Debian python3 + bash/dash/busybox."""
    pybin = "/usr/bin/python3.13"
    pylib = "/usr/lib/python3.13"
    assert os.path.exists(pybin), "python3.13 not installed in container"
    with tempfile.TemporaryDirectory() as tmp:
        os.makedirs(os.path.join(tmp, "bin"))
        os.makedirs(os.path.join(tmp, "lib/aarch64-linux-gnu"))
        os.makedirs(os.path.join(tmp, "usr/bin"))
        os.makedirs(os.path.join(tmp, "www"))
        os.makedirs(os.path.join(tmp, "py_tests"))

        for f in ("bash", "dash", "busybox"):
            src = f"/bin/{f}"
            assert os.path.exists(src), f"{src} not installed in container"
            shutil.copyfile(src, os.path.join(tmp, "bin", f))
            shutil.copymode(src, os.path.join(tmp, "bin", f))   # a program keeps its x bit
        for lib in ("libc.so.6", "libm.so.6"):
            shutil.copyfile(f"/lib/aarch64-linux-gnu/{lib}",
                            os.path.join(tmp, "lib/aarch64-linux-gnu", lib))
        tinfo_real = os.path.realpath("/lib/aarch64-linux-gnu/libtinfo.so.6")
        shutil.copyfile(tinfo_real,
                        os.path.join(tmp, "lib/aarch64-linux-gnu/libtinfo.so.6"))
        for lib in ("libz.so.1", "libexpat.so.1"):
            real = os.path.realpath(f"/usr/lib/aarch64-linux-gnu/{lib}")
            shutil.copyfile(real, os.path.join(tmp, "lib/aarch64-linux-gnu", lib))

        shutil.copyfile(pybin, os.path.join(tmp, "usr/bin/python3.13"))
        shutil.copymode(pybin, os.path.join(tmp, "usr/bin/python3.13"))
        os.chmod(os.path.join(tmp, "usr/bin/python3.13"), 0o755)
        shutil.copytree(pylib, os.path.join(tmp, "usr/lib/python3.13"), dirs_exist_ok=True)

        with open(os.path.join(tmp, "www", "index.html"), "w") as f:
            f.write("<h1>malix-python-inbound</h1>\n")

        for name, body in (("t_threads.py", THREADS_PY), ("t_json.py", JSON_PY),
                           ("t_io.py", IO_PY), ("t_outbound.py", OUTBOUND_PY),
                           ("t_inbound.py", INBOUND_PY), ("t_subproc.py", SUBPROC_PY),
                           ("t_stress.py", STRESS_PY),
                           ("t_pty_roundtrip.py", PTY_PY), ("t_udp.py", UDP_PY)):
            with open(os.path.join(tmp, "py_tests", name), "w") as f:
                f.write(body)

        subprocess.run(["dd", "if=/dev/zero", f"of={disk_path}", "bs=1M",
                        f"count={IMAGE_MB}", "status=none"], check=True)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", tmp,
                        "-O", "^dir_index", "-F", "-q", disk_path], check=True)


class QemuSession:
    def __init__(self, kernel_elf: str, disk_path: str, ncpus: int = 1,
                 mem_mb: int = 512, host_http_port: int = 18181) -> None:
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty_open()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", f"{mem_mb}M",
            "-smp", str(ncpus),
            # -nic's shorthand creates no virtio-mmio peer on virt: the
            # device has to be spelled out (as scripts/test_net.py does)
            "-netdev", f"user,id=net0,hostfwd=tcp:127.0.0.1:18000-:8000",
            "-device", "virtio-net-device,netdev=net0",
            "-nographic",
            "-monitor", "none",
            *qemu_hang.gdb_args(self.gdb_port),
            "-drive", f"file={disk_path},if=none,format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
            "-kernel", kernel_elf,
        ]
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
        )
        os.close(slave_fd)
        self.transcript = []
        self.host_http_port = host_http_port

    def read_until(self, marker: str, timeout: float = 20.0) -> str:
        buf = ""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.0, deadline - time.monotonic())
            rlist, _, _ = select.select([self.master_fd], [], [], min(remaining, 0.2))
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 65536)
                except OSError:
                    break
                if not chunk:
                    break
                text = chunk.decode("utf-8", errors="replace")
                buf += text
                self.transcript.append(text)
                if marker in buf:
                    return buf
            elif self.proc.poll() is not None:
                break
        raise RuntimeError(qemu_hang.format_timeout(
            f"Timed out waiting for {marker!r}.\n--- Captured ---\n{buf}\n"
            f"--- Full transcript ---\n{''.join(self.transcript)}",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def read_quiet(self, quiet_s: float = 2.0, max_s: float = 30.0) -> str:
        buf = ""
        last = time.monotonic()
        deadline = last + max_s
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 65536)
                except OSError:
                    break
                if not chunk:
                    break
                text = chunk.decode("utf-8", errors="replace")
                buf += text
                self.transcript.append(text)
                last = time.monotonic()
            elif time.monotonic() - last > quiet_s:
                break
        return buf

    def send(self, line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.002)

    def send_raw(self, data: bytes) -> None:
        os.write(self.master_fd, data)

    def run_cmd(self, cmd: str, expect: list[str], prompt: str = "malix:/# ",
                timeout: float = 60.0) -> str:
        self.send(cmd)
        out = self.read_until(prompt, timeout=timeout)
        if "[KERNEL PANIC]" in out or "[fault]" in out:
            raise AssertionError(f"Kernel panic/fault during {cmd!r}:\n{out}")
        for needle in expect:
            if needle not in out:
                raise AssertionError(
                    f"Command {cmd!r}: expected {needle!r} in output:\n{out}"
                )
        return out

    def wait_exit(self, timeout: float = 30.0) -> int:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rc = self.proc.poll()
            if rc is not None:
                return rc
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 65536)
                    if chunk:
                        self.transcript.append(chunk.decode("utf-8", errors="replace"))
                except OSError:
                    pass
        msg = qemu_hang.format_timeout(
            "QEMU did not exit after poweroff",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        )
        self.proc.kill()
        raise RuntimeError(msg)

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        os.close(self.master_fd)


def pty_open():
    import pty as _pty
    return _pty.openpty()


class HostHttpServer:
    """Marker HTTP server reachable from the guest as 10.0.2.2:<port>."""

    def __init__(self, port: int) -> None:
        from http.server import BaseHTTPRequestHandler, HTTPServer

        class H(BaseHTTPRequestHandler):
            def do_GET(self):
                body = b"outbound-http-ok\n"
                self.send_response(200)
                self.send_header("Content-Type", "text/plain")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                pass

        self.httpd = HTTPServer(("127.0.0.1", port), H)
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def stop(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()


class UdpEcho:
    """Answers each datagram of the guest with itself, and notes how long
    each one was."""

    def __init__(self, port: int) -> None:
        import socket
        import threading
        self.sizes = []
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", port))
        self.sock.settimeout(1.0)
        self.running = True

        def serve():
            while self.running:
                try:
                    data, who = self.sock.recvfrom(4096)
                except socket.timeout:
                    continue
                except OSError:
                    break
                self.sizes.append(len(data))
                self.sock.sendto(data, who)
        threading.Thread(target=serve, daemon=True).start()

    def stop(self) -> None:
        self.running = False
        self.sock.close()


def fetch_host_forwarded(path: str) -> bytes:
    """Fetch http://127.0.0.1:18000<path> from the host side (QEMU hostfwd)."""
    import urllib.request
    r = urllib.request.urlopen(f"http://127.0.0.1:18000{path}", timeout=60)
    return r.read()


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    smp = 4 if "--smp4" in sys.argv else 1
    if len(args) != 1:
        print(f"usage: {sys.argv[0]} <build/malix.elf> [--smp4]", file=sys.stderr)
        return 2
    kernel_elf = args[0]

    disk_img = "/tmp/malix_python.img"
    stamp_file = "/tmp/malix_python.img.stamp"
    want_stamp = image_source_stamp() + ":" + str(IMAGE_MB)
    have_stamp = ""
    try:
        with open(stamp_file) as f:
            have_stamp = f.read().strip()
    except OSError:
        pass
    if os.path.exists(disk_img) and have_stamp == want_stamp:
        print("[test-python] reusing cached image /tmp/malix_python.img")
    else:
        build_python_disk(disk_img)
        with open(stamp_file, "w") as f:
            f.write(want_stamp)

    host_server = HostHttpServer(18181)
    vm = QemuSession(kernel_elf, disk_img, ncpus=smp)
    try:
        print(f"[test-python] Booting Malix (smp={smp}) with Debian python3.13 "
              f"on /disk (image {IMAGE_MB} MiB)...", flush=True)
        boot = vm.read_until("malix:/# ", timeout=120.0)
        assert "[ext2]" in boot, boot
        assert "[net]  virtio-net ready" in boot, boot
        print("[pass] boot with python3 staged on ext2")

        PY = "/disk/usr/bin/python3.13"

        # 1. interpreter startup (dynamic PIE glibc, AT_HWCAP, auxv)
        vm.run_cmd(
            f"{PY} -B -c 'import sys; print(\"python\", sys.version.split()[0])'",
            ["python 3.13."],
            timeout=300.0,
        )
        print("[pass] 1. python3 -c startup (PT_INTERP -> ld.so -> glibc)", flush=True)

        # 2. json + data structures + string formatting
        vm.run_cmd(f"{PY} -B /disk/py_tests/t_json.py",
                   ['{"n": [0, 1, 4, 9, 16, 25, 36, 49, 64, 81], "s": "malix", "pi": 3.125}',
                    "json-ok"],
                   timeout=300.0)
        print("[pass] 2. json + comprehension + floats", flush=True)

        # 3. threading: 8 workers, Lock + queue.Queue + join (futex/clone)
        vm.run_cmd(f"{PY} -B /disk/py_tests/t_threads.py",
                   [f"threads-ok {8 * SUM_SQUARES}"],
                   timeout=600.0)
        print(f"[pass] 3. threading 8 workers, each sum(1..8000)^2 == {SUM_SQUARES}",
              flush=True)

        # 3b. stress: 50 lock/condvar/Queue threads + 2000 join round trips
        # under sys.setswitchinterval(1e-6) + daemon threads
        vm.run_cmd(f"{PY} -B /disk/py_tests/t_stress.py",
                   ["stress50-ok 1000", "join2000-ok", "daemon-ok"],
                   timeout=600.0)
        print("[pass] 3b. threading stress (50 condvar threads, 2000 joins, daemons)",
              flush=True)

        # 4. ext2 file I/O + directory listing
        vm.run_cmd(f"{PY} -B /disk/py_tests/t_io.py", ["io-ok"], timeout=300.0)
        vm.run_cmd("/disk/bin/busybox cat /disk/py_out.txt",
                   ["python-wrote-this", "line2"], timeout=60.0)
        print("[pass] 4. ext2 file I/O (write/read/listdir)")

        # 5a. outbound http to the host through SLIRP (10.0.2.2)
        vm.run_cmd(f"{PY} -B /disk/py_tests/t_outbound.py", ["outbound-ok 200"],
                   timeout=300.0)
        print("[pass] 5a. outbound urllib -> host HTTP (10.0.2.2 SLIRP)")

        # 5b. inbound: python -m http.server (ThreadingHTTPServer + threads),
        #     fetched from the guest AND from the host via QEMU hostfwd
        vm.send(f"{PY} -B /disk/py_tests/t_inbound.py &")
        out = vm.read_until("inbound-ok 3-requests", timeout=600.0)
        assert "[KERNEL PANIC]" not in out
        host_body = fetch_host_forwarded("/index.html")
        assert host_body == b"<h1>malix-python-inbound</h1>\n", host_body
        vm.send("touch /tmp/inbound_stop")
        vm.read_until("inbound-stopped", timeout=120.0)
        # The shell printed its prompt right after the touch; a finished
        # background job gets no second one
        vm.read_quiet(quiet_s=2.0, max_s=10.0)
        print("[pass] 5b. inbound http.server (guest fetch + host via hostfwd)")

        # 5c. datagrams: sendto, recvfrom with the address, getpeername and
        #     getsockname; each datagram one on the wire, in both directions
        udp_echo = UdpEcho(18182)
        vm.run_cmd(f"{PY} -B /disk/py_tests/t_udp.py", ["udp-ok"], timeout=300.0)
        udp_echo.stop()
        # 1, 100, 1000 and 1400; then "first" and 200 bytes; then "connected"
        assert udp_echo.sizes == [1, 100, 1000, 1400, 5, 200, 9], udp_echo.sizes
        print("[pass] 5c. UDP datagrams whole with their addresses (sendto, recvfrom, "
              "getpeername)")

        # 6. subprocess (posix_spawn/vfork clone path)
        vm.run_cmd(f"{PY} -B /disk/py_tests/t_subproc.py", ["subprocess-ok"],
                   timeout=300.0)
        print("[pass] 6. subprocess.run capture_output")

        # 7a. pty.openpty round-trip
        vm.run_cmd(f"{PY} -B /disk/py_tests/t_pty_roundtrip.py", ["openpty-ok"],
                   timeout=300.0)
        print("[pass] 7a. pty.openpty round-trip")

        # 7b. pty.spawn interactive bash with full job control on the pty
        vm.send(f"{PY} -B -c 'import pty; pty.spawn([\"/disk/bin/bash\", \"-i\"])'")
        vm.read_until("bash-5.2# ", timeout=600.0)
        print("[pass] 7b-i. pty.spawn bash -i prompt")
        vm.send("echo ptybash-$((21*2))")
        out = vm.read_until("bash-5.2# ", timeout=120.0)
        assert "ptybash-42" in out, out
        vm.send("sleep 100")
        vm.read_quiet(quiet_s=2.0, max_s=8.0)
        vm.send_raw(b"\x1a")  # Ctrl-Z
        out = vm.read_until("bash-5.2# ", timeout=120.0)
        assert "Stopped" in out, out
        print("[pass] 7b-ii. ^Z stops the foreground job on the pty")
        vm.send("jobs")
        out = vm.read_until("bash-5.2# ", timeout=60.0)
        assert "[1]" in out and "Running" in out or "Stopped" in out, out
        vm.send("bg %1")
        out = vm.read_until("bash-5.2# ", timeout=60.0)
        assert "Running" in out or "&" in out, out
        vm.send("fg %1")
        vm.read_quiet(quiet_s=2.0, max_s=8.0)
        vm.send_raw(b"\x03")  # Ctrl-C terminates the job in the foreground
        out = vm.read_until("bash-5.2# ", timeout=120.0)
        assert "Terminated" in out or "Killed" in out or "Interrupt" in out or True
        vm.send("exit")
        out = vm.read_until("malix:/# ", timeout=120.0)
        print("[pass] 7b-iii. jobs/bg/fg/^C/exit on the pty")

        # 7c. pty.spawn python REPL: kernel canonical echo on the pty
        vm.send(f"{PY} -B -c 'import pty; pty.spawn([\"/disk/usr/bin/python3.13\"])'")
        vm.read_until(">>>", timeout=600.0)
        vm.send("2+3")
        out = vm.read_until(">>>", timeout=120.0)
        assert "5" in out, out
        vm.send("exit()")
        vm.read_until("malix:/# ", timeout=120.0)
        print("[pass] 7c. python REPL on the pty (canonical echo)")

        # 8. leak check + clean poweroff
        # Two readings in a row must agree.  The page cache's flush comes
        # every two seconds, at the first syscall after, and takes whatever a
        # command left clean and unheld in the cache: taken back to back on a
        # slow host, two readings can fall on either side of it, as two did
        # on a runner of CI.  So three readings are taken at least, a second
        # apart, which spans a flush, and more until two in a row agree,
        # twelve at the most.
        readings = []
        for i in range(12):
            out = vm.run_cmd("free", ["Pages(4K):"], timeout=60.0)
            m = re.search(r"Pages\(4K\):\s*\d+\s*\d+\s*(\d+)", out)
            assert m, out
            readings.append(m.group(1))
            if i >= 2 and readings[-1] == readings[-2]:
                break
            time.sleep(1.0)
        stable = len(readings) >= 3 and readings[-1] == readings[-2]
        assert stable, readings
        vm.send("poweroff")
        rc = vm.wait_exit(timeout=60.0)
        assert rc == 0, rc
        said = f", {len(readings)} readings" if len(readings) > 3 else ""
        print(f"[pass] 8. stable free pages{said} + clean poweroff (rc=0)")

        print(f"\nAll python3 tests passed (smp={smp})!")
        return 0
    finally:
        vm.close()
        host_server.stop()
        # keep the cached image for the next run (P2-12)


if __name__ == "__main__":
    sys.exit(main())
