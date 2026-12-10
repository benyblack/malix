#!/usr/bin/env python3
"""End-to-end Tier 3A test: run UNMODIFIED Debian 13 busybox-static on Malix!"""

import os
import pty
import select
import shutil
import subprocess
import sys
import tempfile
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402


def build_busybox_disk(disk_path: str) -> None:
    busybox_src = "/bin/busybox"
    assert os.path.exists(busybox_src), "busybox-static not installed in container"
    with tempfile.TemporaryDirectory() as tmpdir:
        shutil.copy2(busybox_src, os.path.join(tmpdir, "busybox"))
        subprocess.run(
            ["dd", "if=/dev/zero", f"of={disk_path}", "bs=1M", "count=16", "status=none"],
            check=True,
        )
        subprocess.run(
            ["mke2fs", "-t", "ext2", "-b", "4096", "-d", tmpdir, "-F", "-q", disk_path],
            check=True,
        )


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]
    disk_img = "/tmp/malix_busybox.img"
    build_busybox_disk(disk_img)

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
        "-nographic",
        "-monitor", "none",
        *qemu_hang.gdb_args(gdb_port),
        "-drive", f"file={disk_img},if=none,format=raw,id=hd0",
        "-device", "virtio-blk-device,drive=hd0",
        "-kernel", kernel_elf,
    ]
    proc = subprocess.Popen(
        cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
    )
    os.close(slave_fd)

    def read_until(marker: str, timeout: float = 15.0) -> str:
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
        print("[test-linux-abi] Booting Malix with unmodified Debian busybox-static on /disk...")
        boot = read_until("malix:/# ", timeout=15.0)
        assert "[ext2]" in boot, boot

        # 1. Stock busybox uname -a
        send("/disk/busybox uname -a")
        out = read_until("malix:/# ", timeout=12.0)
        assert "Malix malix 6.1.0-malix" in out, out
        assert "aarch64" in out, out
        print("[pass] stock busybox uname -a")

        # 2. Stock busybox echo & expr
        send("/disk/busybox expr 17 '*' 23 + 4")
        out = read_until("malix:/# ", timeout=12.0)
        assert "395" in out, out
        print("[pass] stock busybox expr (17 * 23 + 4 = 395)")

        # 3. Stock busybox awk
        send("/disk/busybox awk 'BEGIN{s=0;for(i=1;i<=10;i++)s+=i;print \"AWK_SUM=\" s}'")
        out = read_until("malix:/# ", timeout=12.0)
        assert "AWK_SUM=55" in out, out
        print("[pass] stock busybox awk")

        # 4. Stock busybox sh with fork + exec + pipe + tr!
        send("/disk/busybox sh -c 'echo hello malix | /disk/busybox tr a-z A-Z'")
        out = read_until("malix:/# ", timeout=15.0)
        assert "HELLO MALIX" in out, out
        print("[pass] stock busybox sh + fork/clone + pipe2 + tr ('HELLO MALIX')")

        # 5. Stock busybox ls & cat (getdents64 + openat + newfstatat + read/write)
        send("/disk/busybox ls /etc && /disk/busybox cat /etc/hostname")
        out = read_until("malix:/# ", timeout=12.0)
        assert "motd" in out and "hostname" in out and "malix" in out, out
        print("[pass] stock busybox ls /etc (getdents64) + cat /etc/hostname")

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
        print("\nAll Linux AArch64 ABI (unmodified Debian busybox-static) tests passed!")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
        os.close(master_fd)
        if os.path.exists(disk_img):
            os.unlink(disk_img)


if __name__ == "__main__":
    sys.exit(main())
