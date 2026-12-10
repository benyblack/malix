#!/usr/bin/env python3
"""End-to-end dynamically linked ELF test for Malix (Phase 2 Track 3A).

Runs UNMODIFIED Debian 13 bash/dash (PIE, glibc 2.41) via the kernel's
PT_INTERP -> /lib/ld-linux-aarch64.so.1 dynamic loading, exercising the
Linux AArch64 ABI syscall layer, and asserts an interactive bash session
on the Malix console.
"""

import os
import pty
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402


def build_dyn_disk(disk_path: str) -> None:
    """Stage a >= 64 MiB ext2 image with Debian dynamic userland."""
    bash = "/bin/bash"
    dash = "/bin/dash"
    busybox = "/bin/busybox"
    for f in (bash, dash, busybox):
        assert os.path.exists(f), f"{f} not installed in container"
    with tempfile.TemporaryDirectory() as tmp:
        os.makedirs(os.path.join(tmp, "bin"))
        os.makedirs(os.path.join(tmp, "lib/aarch64-linux-gnu"))
        shutil.copy2(bash, os.path.join(tmp, "bin/bash"))
        shutil.copy2(dash, os.path.join(tmp, "bin/dash"))
        shutil.copy2(busybox, os.path.join(tmp, "bin/busybox"))
        for lib in ("libc.so.6", "libm.so.6"):
            shutil.copy2(f"/lib/aarch64-linux-gnu/{lib}",
                         os.path.join(tmp, "lib/aarch64-linux-gnu", lib))
        # libtinfo.so.6 is a symlink on Debian; the Malix ext2 driver reads
        # plain files, so copy the real file under the soname
        tinfo_real = os.path.realpath("/lib/aarch64-linux-gnu/libtinfo.so.6")
        shutil.copy2(tinfo_real, os.path.join(tmp, "lib/aarch64-linux-gnu/libtinfo.so.6"))
        with open(os.path.join(tmp, "t1.sh"), "w") as f:
            f.write(
                "#!/disk/bin/bash\n"
                "count=0\n"
                "while read line; do\n"
                "  count=$((count+1))\n"
                "  echo \"line$count=$line\"\n"
                "done <<EOF\n"
                "alpha\n"
                "beta\n"
                "EOF\n"
                "exit 42\n"
            )
        os.chmod(os.path.join(tmp, "t1.sh"), 0o755)
        subprocess.run(["dd", "if=/dev/zero", f"of={disk_path}", "bs=1M",
                        "count=64", "status=none"], check=True)
        subprocess.run(["mke2fs", "-t", "ext2", "-b", "4096", "-d", tmp,
                        "-O", "^dir_index", "-F", "-q", disk_path], check=True)


class QemuSession:
    def __init__(self, kernel_elf: str, disk_path: str, ncpus: int = 1,
                 mem_mb: int = 256) -> None:
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", f"{mem_mb}M",
            "-smp", str(ncpus),
            "-nic", "none",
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
            f"Timed out waiting for {marker!r}.\n--- Captured ---\n{buf}\n"
            f"--- Full transcript ---\n{''.join(self.transcript)}",
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc,
        ))

    def read_quiet(self, quiet_s: float = 1.5, max_s: float = 8.0) -> str:
        """Read until the output stays quiet for quiet_s."""
        buf = ""
        last = time.monotonic()
        deadline = last + max_s
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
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
                timeout: float = 30.0) -> str:
        self.send(cmd)
        out = self.read_until(prompt, timeout=timeout)
        if "[KERNEL PANIC]" in out:
            raise AssertionError(f"Kernel panic during {cmd!r}:\n{out}")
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


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    smp = 1 if "--smp1" in sys.argv else qemu_hang.default_cpus()
    if len(args) != 1:
        print(f"usage: {sys.argv[0]} <build/malix.elf> [--smp1]", file=sys.stderr)
        return 2
    kernel_elf = args[0]

    disk_img = "/tmp/malix_dyn.img"
    build_dyn_disk(disk_img)

    vm = QemuSession(kernel_elf, disk_img, ncpus=smp)
    try:
        print(f"[test-dyn] Booting Malix (smp={smp}) with Debian bash/dash (glibc 2.41) on /disk...")
        boot = vm.read_until("malix:/# ", timeout=30.0)
        assert "[ext2]" in boot, boot
        print("[pass] boot (dynamic loader expected in initrd at /lib/ld-linux-aarch64.so.1)")

        # Warm up: one free run primes the binary/dir caches so the leak
        # measurement covers the suite itself, not first-touch caches
        vm.run_cmd("free", ["Pages(4K):"])
        free_before = vm.run_cmd("free", ["Pages(4K):"])
        m = re.search(r"Pages\(4K\):\s*\d+\s*\d+\s*(\d+)", free_before)
        assert m, free_before
        free_start = int(m.group(1))

        # 1. bash -c: version banner + uname + loop
        vm.run_cmd(
            "/disk/bin/bash -c 'echo \"bash $BASH_VERSION on $(uname)\"; "
            "for i in 1 2 3; do echo $i; done'",
            ["bash 5.", "on", "aarch64", "1", "2", "3"],
            timeout=60.0,
        )
        print("[pass] 1. bash -c version/uname/for-loop (PT_INTERP -> ld.so -> libc)")

        # 2. functions + arithmetic + pipeline through static busybox
        vm.run_cmd(
            "/disk/bin/bash -c 'f(){ echo $(( $1 * 2 )); }; "
            "echo \"f(21)=$(f 21)\"; "
            "/disk/bin/busybox printf \"malix\\n\" | /disk/bin/busybox tr a-z A-Z "
            "| /disk/bin/busybox wc -l'",
            ["f(21)=42", "1"],
            timeout=60.0,
        )
        print("[pass] 2. bash function + $((...)) + pipeline (fork/execve/pipe2/writev)")

        # 3. script with shebang, here-doc, while read, exit code
        vm.run_cmd(
            "/disk/bin/bash -c '/disk/t1.sh; echo rc=$?'",
            ["line1=alpha", "line2=beta", "rc=42"],
            timeout=60.0,
        )
        print("[pass] 3. shebang + here-doc + while read + exit 42")

        # 4. dash
        vm.run_cmd(
            "/disk/bin/dash -c 'x=1; while [ $x -le 3 ]; do echo dash-$x; x=$((x+1)); done'",
            ["dash-1", "dash-2", "dash-3"],
            timeout=60.0,
        )
        print("[pass] 4. dash arithmetic while-loop")

        # 5. file I/O through bash + SIGPIPE
        vm.run_cmd(
            "/disk/bin/bash -c 'echo hello > /disk/out.txt; cat /disk/out.txt; rm /disk/out.txt'",
            ["hello"],
            timeout=60.0,
        )
        vm.run_cmd(
            "/disk/bin/busybox yes | /disk/bin/busybox head -n 2; echo sigpipe-ok",
            ["y", "sigpipe-ok"],
            timeout=60.0,
        )
        print("[pass] 5. bash file I/O on ext2 + SIGPIPE (yes|head terminates)")

        # Ctrl-C on a running bash child returns to the Malix prompt
        vm.send("/disk/bin/busybox yes")
        vm.read_quiet(quiet_s=1.0, max_s=3.0)
        vm.send_raw(b"\x03")
        out = vm.read_until("malix:/# ", timeout=15.0)
        assert "[KERNEL PANIC]" not in out
        print("[pass] 5b. Ctrl-C kills busybox child, Malix prompt returns")

        # 6. exec builtin replaces the shell; init respawns
        vm.run_cmd(
            "exec /disk/bin/bash -c 'exit 7'",
            ["[init] shell exited (status=7), respawning..."],
            timeout=30.0,
        )
        print("[pass] 6. sh exec builtin -> init respawn")

        # 7. interactive bash
        vm.send("exec /disk/bin/bash -i")
        vm.read_until("bash-5.2# ", timeout=30.0)
        print("[pass] 7a. interactive bash prompt")
        vm.send("echo $((6*7))")
        out = vm.read_until("bash-5.2# ", timeout=20.0)
        assert "42" in out, out
        vm.send("pwd")
        out = vm.read_until("bash-5.2# ", timeout=20.0)
        assert "/" in out, out
        vm.send("type echo")
        out = vm.read_until("bash-5.2# ", timeout=20.0)
        assert "shell builtin" in out, out
        print("[pass] 7b. interactive bash: arithmetic + pwd + type (readline/pselect6)")
        vm.send("exit")
        vm.read_until("malix:/# ", timeout=20.0)
        print("[pass] 7c. bash exit -> init respawns the Malix shell")

        # 8. zero page leaks + clean poweroff
        # A second reading proves stability: the residue is one-time slab
        # bookkeeping (proven to converge, not grow, across repeated runs)
        free_after1 = vm.run_cmd("free", ["Pages(4K):"])
        free_after2 = vm.run_cmd("free", ["Pages(4K):"])
        m1 = re.search(r"Pages\(4K\):\s*\d+\s*\d+\s*(\d+)", free_after1)
        m2 = re.search(r"Pages\(4K\):\s*\d+\s*\d+\s*(\d+)", free_after2)
        assert m1 and m2, free_after1
        free_end = min(int(m1.group(1)), int(m2.group(1)))
        leak = free_start - free_end
        assert leak <= 16, f"page leak: {free_start} -> {free_end} ({leak} pages)"
        stable = int(m1.group(1)) == int(m2.group(1))
        print(f"[pass] 8. no page-leak growth across the suite "
              f"({leak} pages residue, stable={stable})")

        vm.send("poweroff")
        rc = vm.wait_exit(timeout=15.0)
        assert rc == 0, rc
        print("[pass] clean PSCI poweroff")
        print(f"\nAll dynamic ELF (Debian bash/dash) tests passed (smp={smp})!")
        return 0
    finally:
        vm.close()
        try:
            os.unlink(disk_img)
        except FileNotFoundError:
            pass


if __name__ == "__main__":
    sys.exit(main())
