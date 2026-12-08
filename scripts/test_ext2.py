#!/usr/bin/env python3
"""End-to-end persistence, ELF-from-ext2, indirect-block, and e2fsck test for Malix."""

import os
import pty
import re
import select
import subprocess
import sys
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402


class QemuDiskSession:
    def __init__(self, kernel_elf: str, disk_img: str, ncpus: int = 1) -> None:
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", "128M",
            "-smp", str(ncpus),
            "-nic", "none",
            "-nographic",
            "-monitor", "none",
            *qemu_hang.gdb_args(self.gdb_port),
            "-kernel", kernel_elf,
            "-drive", f"file={disk_img},if=none,format=raw,id=hd0",
            "-device", "virtio-blk-device,drive=hd0",
        ]
        self.proc = subprocess.Popen(
            cmd,
            stdin=slave_fd,
            stdout=slave_fd,
            stderr=slave_fd,
            close_fds=True,
        )
        os.close(slave_fd)
        self.transcript = []

    def read_until(self, marker: str, timeout: float = 15.0) -> str:
        buf = ""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.0, deadline - time.monotonic())
            rlist, _, _ = select.select([self.master_fd], [], [], min(remaining, 0.2))
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 4096)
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
            f"Timed out waiting for {marker!r}.\n--- Captured chunk ---\n{buf}\n"
            f"--- Full transcript ---\n{''.join(self.transcript)}",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def send(self, line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.001)

    def run_cmd(self, cmd: str, expect: list[str], prompt: str = "malix:/# ",
                timeout: float = 15.0) -> str:
        self.send(cmd)
        out = self.read_until(prompt, timeout=timeout)
        for needle in expect:
            if needle not in out:
                raise AssertionError(
                    f"Command {cmd!r}: expected {needle!r} in output:\n{out}"
                )
        return out

    def wait_exit(self, timeout: float = 10.0) -> int:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rc = self.proc.poll()
            if rc is not None:
                return rc
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if rlist:
                try:
                    chunk = os.read(self.master_fd, 4096)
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


def parse_free_pages(free_output: str) -> int:
    m = re.search(r"Pages\(4K\):\s+(\d+)\s+(\d+)\s+(\d+)", free_output)
    if not m:
        raise AssertionError(f"Could not parse Pages(4K) from free output:\n{free_output}")
    return int(m.group(3))


def parse_ls_size(ls_output: str, filename: str) -> int:
    m = re.search(rf"-\s+(\d+)\s+{re.escape(filename)}\b", ls_output)
    if not m:
        raise AssertionError(f"Could not find file {filename!r} in ls output:\n{ls_output}")
    return int(m.group(1))


def create_fresh_disk(disk_img: str) -> None:
    os.makedirs(os.path.dirname(disk_img) or ".", exist_ok=True)
    subprocess.run(
        ["dd", "if=/dev/zero", f"of={disk_img}", "bs=1M", "count=16", "status=none"],
        check=True,
    )
    subprocess.run(
        ["mke2fs", "-t", "ext2", "-b", "4096", "-F", "-q", disk_img],
        check=True,
    )


def main() -> int:
    if len(sys.argv) < 2 or len(sys.argv) > 3:
        print(f"usage: {sys.argv[0]} <build/malix.elf> [build/disk.img]", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]
    disk_img = sys.argv[2] if len(sys.argv) == 3 else "build/disk.img"

    if not os.path.exists(kernel_elf):
        print(f"error: kernel binary not found: {kernel_elf}", file=sys.stderr)
        return 2

    print(f"[ext2-test] Creating fresh 16 MiB ext2 disk image: {disk_img}")
    create_fresh_disk(disk_img)

    # --- BOOT 1: Create directories, text files, >64 KiB indirect-block file, copy & exec ELF ---
    print("[ext2-test] Boot 1: mounting ext2, writing files, executing ELF from /disk...")
    sess1 = QemuDiskSession(kernel_elf, disk_img)
    try:
        boot1 = sess1.read_until("malix:/# ", timeout=15.0)
        assert "[virtio]" in boot1, f"Missing [virtio] message in Boot 1:\n{boot1}"
        assert "[virtio-blk] ready:" in boot1, f"Missing [virtio-blk] ready in Boot 1:\n{boot1}"
        assert "[ext2] mounted" in boot1, f"Missing [ext2] mounted in Boot 1:\n{boot1}"
        print("[pass] Boot 1: virtio-blk discovered & ext2 mounted at /disk")

        free_b1_before = parse_free_pages(sess1.run_cmd("free", ["Mem:", "Pages(4K):"]))

        sess1.run_cmd("ls /disk", ["lost+found/"])
        sess1.run_cmd("mkdir /disk/notes", [])
        sess1.run_cmd("echo persistent_hello > /disk/notes/hi.txt", [])
        sess1.run_cmd("echo line2 >> /disk/notes/hi.txt", [])
        sess1.run_cmd("cat /disk/notes/hi.txt", ["persistent_hello", "line2"])
        # Exercise O_TRUNC on an existing ext2 file
        sess1.run_cmd("echo temp_overwrite > /disk/notes/trunc.txt", [])
        sess1.run_cmd("echo truncated_ok > /disk/notes/trunc.txt", [])
        trunc_out = sess1.run_cmd("cat /disk/notes/trunc.txt", ["truncated_ok"])
        assert "temp_overwrite" not in trunc_out, f"O_TRUNC failed:\n{trunc_out}"
        sess1.run_cmd("rm /disk/notes/trunc.txt", [])
        print("[pass] Boot 1: mkdir, >, >>, O_TRUNC, cat on /disk/notes")

        # Copy /bin/sh to /disk/sh_copy and build a > 64 KiB file exercising single-indirect blocks
        sess1.run_cmd("cat /bin/sh > /disk/sh_copy", [], timeout=20.0)
        sess1.run_cmd(
            "cat /bin/sh /bin/sh /bin/vi /bin/t1test /bin/ls /bin/ps > /disk/big.bin",
            [],
            timeout=30.0,
        )
        ls_b1 = sess1.run_cmd("ls /disk", ["notes/", "sh_copy", "big.bin", "lost+found/"])
        sh_size = parse_ls_size(ls_b1, "sh_copy")
        big_size = parse_ls_size(ls_b1, "big.bin")
        assert big_size > 65536, f"Expected /disk/big.bin > 64 KiB to test indirect blocks, got {big_size}"
        print(f"[pass] Boot 1: /disk/sh_copy ({sh_size} B) and /disk/big.bin ({big_size} B, indirect blocks)")

        # Execute ELF directly from ext2!
        sess1.run_cmd("/disk/sh_copy", [])
        sess1.run_cmd("echo exec_from_ext2_boot1_ok", ["exec_from_ext2_boot1_ok"])
        sess1.run_cmd("exit", [])
        print("[pass] Boot 1: executed /disk/sh_copy directly from ext2")

        # Verify cd & pwd inside ext2
        sess1.run_cmd("cd /disk/notes", [], prompt="malix:/disk/notes# ")
        sess1.run_cmd("pwd", ["/disk/notes"], prompt="malix:/disk/notes# ")
        sess1.run_cmd("cat hi.txt", ["persistent_hello", "line2"], prompt="malix:/disk/notes# ")
        sess1.run_cmd("cd /", [], prompt="malix:/# ")

        # MAP_SHARED file mmap + msync: dirty page-cache pages must reach the
        # disk before poweroff (writeback path)
        sess1.run_cmd("t2test diskmap", ["[t2test] PASS diskmap_written"], timeout=30.0)
        print("[pass] Boot 1: MAP_SHARED mmap write + msync flushed to disk")

        free_b1_after = parse_free_pages(sess1.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_b1_before == free_b1_after, (
            f"Boot 1 page leak: before={free_b1_before}, after={free_b1_after}"
        )
        print(f"[pass] Boot 1: zero page leaks ({free_b1_after} free pages)")

        sess1.send("poweroff")
        rc1 = sess1.wait_exit(timeout=10.0)
        assert rc1 == 0, f"Boot 1 poweroff returned {rc1}"
        print("[pass] Boot 1: clean poweroff")
    finally:
        sess1.close()

    # Verify live files + dirs + indirect blocks pass e2fsck -fn between Boot 1 and Boot 2
    print(f"[ext2-test] Running e2fsck -fn {disk_img} (after Boot 1, with live files/dirs/indirect blocks)...")
    fsck1 = subprocess.run(["e2fsck", "-fn", disk_img], capture_output=True, text=True)
    if fsck1.stdout:
        print(fsck1.stdout.rstrip())
    if fsck1.stderr:
        print(fsck1.stderr.rstrip(), file=sys.stderr)
    assert fsck1.returncode == 0, f"e2fsck after Boot 1 failed with exit code {fsck1.returncode}"
    print("[pass] Boot 1 e2fsck -fn clean (live files, dirs, indirect blocks)")

    # --- BOOT 2: Fresh QEMU boot (-smp 3) verifying persistence, concurrent
    # ext2 truncate/unlink vs cold mmap demand paging, exec, rm, leak check ---
    print("[ext2-test] Boot 2: fresh QEMU boot (-smp 3) verifying persistence and SMP locking...")
    sess2 = QemuDiskSession(kernel_elf, disk_img, ncpus=3)
    try:
        boot2 = sess2.read_until("malix:/# ", timeout=15.0)
        assert "[virtio]" in boot2, f"Missing [virtio] message in Boot 2:\n{boot2}"
        assert "[ext2] mounted" in boot2, f"Missing [ext2] mounted in Boot 2:\n{boot2}"
        print("[pass] Boot 2: virtio-blk & ext2 remounted (3 CPUs)")

        free_b2_before = parse_free_pages(sess2.run_cmd("free", ["Mem:", "Pages(4K):"]))

        sess2.run_cmd("cat /disk/notes/hi.txt", ["persistent_hello", "line2"])
        ls_b2 = sess2.run_cmd("ls /disk", ["notes/", "sh_copy", "big.bin"])
        assert parse_ls_size(ls_b2, "sh_copy") == sh_size, "sh_copy size mismatch after reboot"
        assert parse_ls_size(ls_b2, "big.bin") == big_size, "big.bin size mismatch after reboot"
        print("[pass] Boot 2: /disk/notes/hi.txt, /disk/sh_copy, /disk/big.bin persisted intact!")

        # Concurrent ext2 O_TRUNC/unlink vs cold mmap demand-page fills of
        # /disk/big.bin on 3 CPUs (must not AB-BA deadlock pc_lock/ext2_io_lock)
        sess2.run_cmd("t2test disksmp", ["[t2test] PASS disksmp"], timeout=30.0)
        print("[pass] Boot 2: concurrent ext2 truncate/unlink vs cold mmap fills on 3 CPUs")

        # Verify MAP_SHARED mmap-written data survived the reboot (writeback)
        sess2.run_cmd("t2test diskverify", ["[t2test] PASS diskmap_verified"], timeout=30.0)
        sess2.run_cmd("rm /disk/mmap_persist.bin", [])
        print("[pass] Boot 2: mmap+msync data persisted across reboot")

        # Execute persisted ELF binary from ext2
        sess2.run_cmd("/disk/sh_copy", [])
        sess2.run_cmd("echo exec_from_ext2_boot2_ok", ["exec_from_ext2_boot2_ok"])
        sess2.run_cmd("exit", [])
        print("[pass] Boot 2: persisted /disk/sh_copy executed cleanly")

        # Verify non-empty dir removal is rejected, then clean up all files & dir
        sess2.run_cmd("rm /disk/notes", ["cannot remove"])
        sess2.run_cmd("rm /disk/notes/hi.txt", [])
        sess2.run_cmd("rm /disk/notes", [])
        sess2.run_cmd("rm /disk/sh_copy", [])
        sess2.run_cmd("rm /disk/big.bin", [])

        ls_clean = sess2.run_cmd("ls /disk", ["lost+found/"])
        for gone in ("notes", "sh_copy", "big.bin"):
            assert gone not in ls_clean, f"Expected {gone!r} removed from /disk:\n{ls_clean}"
        print("[pass] Boot 2: non-empty dir guard + rm cleanup verified")

        free_b2_after = parse_free_pages(sess2.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_b2_before == free_b2_after, (
            f"Boot 2 page leak: before={free_b2_before}, after={free_b2_after}"
        )
        print(f"[pass] Boot 2: zero page leaks ({free_b2_after} free pages)")

        sess2.send("poweroff")
        rc2 = sess2.wait_exit(timeout=10.0)
        assert rc2 == 0, f"Boot 2 poweroff returned {rc2}"
        print("[pass] Boot 2: clean poweroff")
    finally:
        sess2.close()

    # --- Host e2fsck verification ---
    print(f"[ext2-test] Running e2fsck -fn {disk_img}...")
    fsck = subprocess.run(
        ["e2fsck", "-fn", disk_img],
        capture_output=True,
        text=True,
    )
    if fsck.stdout:
        print(fsck.stdout.rstrip())
    if fsck.stderr:
        print(fsck.stderr.rstrip(), file=sys.stderr)
    assert fsck.returncode == 0, f"e2fsck failed with exit code {fsck.returncode}"
    print("[pass] e2fsck -fn clean (exit code 0)")

    print("\nAll Malix ext2 persistence & fsck tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
