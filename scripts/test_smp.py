#!/usr/bin/env python3
"""End-to-end SMP (-smp 4) multi-core verification test for Malix."""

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


class QemuSmpSession:
    def __init__(self, kernel_elf: str, ncpus: int = 4) -> None:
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

    def read_until(self, marker: str, timeout: float = 20.0) -> str:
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
                timeout: float = 25.0) -> str:
        self.send(cmd)
        out = self.read_until(prompt, timeout=timeout)
        if "[KERNEL PANIC]" in out:
            raise AssertionError(f"Kernel panic detected during {cmd!r}:\n{out}")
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


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]
    if not os.path.exists(kernel_elf):
        print(f"error: kernel binary not found: {kernel_elf}", file=sys.stderr)
        return 2

    sess = QemuSmpSession(kernel_elf, ncpus=4)
    try:
        print("[smp-test] Booting Malix in QEMU with -smp 4...")
        boot = sess.read_until("malix:/# ", timeout=20.0)
        assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
        assert "[smp]  CPU 1 online" in boot, f"Missing CPU 1 online in boot:\n{boot}"
        assert "[smp]  CPU 2 online" in boot, f"Missing CPU 2 online in boot:\n{boot}"
        assert "[smp]  CPU 3 online" in boot, f"Missing CPU 3 online in boot:\n{boot}"
        assert "[smp]  4 CPUs online" in boot, f"Missing 4 CPUs online in boot:\n{boot}"
        print("[pass] Secondary CPUs 1, 2, 3 brought online via PSCI CPU_ON (4 CPUs online)")

        uname_out = sess.run_cmd("uname -a", ["Malix", "SMP", "(4 CPUs)"])
        uname_line = next((ln.strip() for ln in uname_out.splitlines() if "Malix" in ln), "")
        print(f"[pass] uname -a reports SMP (4 CPUs): {uname_line}")

        sess.run_cmd("cat /proc/cpuinfo", [
            "processor\t: 0",
            "processor\t: 1",
            "processor\t: 2",
            "processor\t: 3",
            "online_cpus\t: 4",
        ])
        print("[pass] /proc/cpuinfo lists all 4 online CPUs")

        sess.run_cmd("ps", ["PID", "PPID", "CPU", "STATE", "TICKS", "NAME", "init", "sh", "ps"])
        print("[pass] ps displays CPU column")

        free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))

        smptest_out = sess.run_cmd("smptest", [
            "[smptest] PASS parallel_cpu_burn",
            "[smptest] PASS concurrent_stress",
            "[smptest] ALL PASS",
        ], timeout=30.0)
        for line in smptest_out.splitlines():
            if "[smptest]" in line:
                print(f"  {line.strip()}")
        print("[pass] smptest (4-core parallel burn + concurrent fork/malloc/mmap/pipe/fs stress)")

        sess.run_cmd("t1test", [
            "[t1test] PASS heap_and_mmap",
            "[t1test] PASS cow_fork",
            "[t1test] PASS signals_and_wnohang",
            "[t1test] ALL PASS",
        ], timeout=20.0)
        print("[pass] t1test under -smp 4")

        # The end of a parent and the end of its child at once, on the four
        # CPUs: the child must be reaped by init, not left a zombie.  On the
        # kernel before the fix all eight rounds of it left the child.
        sess.run_cmd("t1test orphan", ["[t1test] PASS orphan_dying"], timeout=90.0)
        print("[pass] t1test orphan under -smp 4: a child still dying when its parent dies is reaped")

        sess.run_cmd("t2test", [
            "[t2test] PASS demand_mmap",
            "[t2test] PASS stack_growth",
            "[t2test] PASS shared_file_mmap",
            "[t2test] PASS fork_cow_lazy",
            "[t2test] ALL PASS",
        ], timeout=60.0)
        print("[pass] t2test (demand paging + file mmap + COW) under -smp 4")

        free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_before == free_after, (
            f"Memory leak detected under SMP: before={free_before}, after={free_after}"
        )
        print(f"[pass] Zero leaked pages under -smp 4 ({free_after} free pages)")

        sess.send("poweroff")
        rc = sess.wait_exit(timeout=10.0)
        assert rc == 0, f"Expected QEMU exit code 0, got {rc}"
        full = "".join(sess.transcript)
        assert "[KERNEL PANIC]" not in full, f"Kernel panic detected:\n{full}"
        assert "Powering off Malix..." in full
        print("[pass] PSCI poweroff under -smp 4 (clean exit code 0)")

        print("\nAll Malix SMP (-smp 4) tests passed!")
        return 0
    finally:
        sess.close()


if __name__ == "__main__":
    sys.exit(main())
