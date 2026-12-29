#!/usr/bin/env python3
"""End-to-end QEMU boot and shell smoke test for Malix."""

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


class QemuSession:
    def __init__(self, kernel_elf: str) -> None:
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            "qemu-system-aarch64",
            "-M", "virt,gic-version=2",
            "-cpu", "cortex-a53",
            "-m", "128M",
            "-smp", str(qemu_hang.default_cpus()),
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

    def read_until(self, marker: str, timeout: float = 10.0) -> str:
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

    def send_raw(self, data: bytes) -> None:
        """Write raw bytes with no trailing newline (key presses, escapes)."""
        for b in data:
            os.write(self.master_fd, bytes([b]))
            time.sleep(0.002)

    def run_cmd(self, cmd: str, expect: list[str], prompt: str = "malix:/# ") -> str:
        self.send(cmd)
        out = self.read_until(prompt, timeout=10.0)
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


def expect_line(out: str, want: str, ctx: str) -> None:
    """Assert want appears as an exact output line.  The shell's echo of the
    editing (backspaces, redraws) stays on the prompt line, so exact-line
    matching ignores it and only the command output can match."""
    lines = [ln.replace("\b", "").strip("\r ") for ln in out.splitlines()]
    if want not in lines:
        raise AssertionError(f"{ctx}: expected {want!r} as an output line:\n{out}")


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]
    if not os.path.exists(kernel_elf):
        print(f"error: kernel binary not found: {kernel_elf}", file=sys.stderr)
        return 2

    sess = QemuSession(kernel_elf)
    try:
        print("[test] Booting Malix in QEMU...")
        boot = sess.read_until("malix:/# ", timeout=15.0)
        assert "[mmu]  stage-1 4 KiB paging enabled" in boot, "MMU init message missing"
        assert "[heap] kmalloc slab/page allocator initialized" in boot, "kmalloc selftest missing"
        assert "Welcome to Malix 0.1.0" in boot, "MOTD banner missing"
        print("[pass] Boot, split TTBR0/TTBR1 MMU, kmalloc selftest, GICv2, Timer, initrd, init, sh")

        free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))

        sess.run_cmd("t1test", [
            "[t1test] PASS heap_and_mmap",
            "[t1test] PASS heap_stress",
            "[t1test] PASS cow_fork",
            "[t1test] PASS signals_and_wnohang",
            "[t1test] PASS file_modes_and_times",
            "[t1test] ALL PASS",
        ])
        print("[pass] t1test (malloc/mmap, the allocator under load, COW fork, "
              "SIGINT+sigreturn, SIGKILL, WNOHANG, file modes and nanosecond times)")

        # Verify Ctrl-C interrupts a running foreground process and returns to shell
        sess.send("t1test hang")
        sess.read_until("[t1test] sleeping...", timeout=5.0)
        os.write(sess.master_fd, b"\x03")
        ctrlc_out = sess.read_until("malix:/# ", timeout=5.0)
        assert "^C" in ctrlc_out, f"Expected ^C in output:\n{ctrlc_out}"
        print("[pass] Ctrl-C foreground SIGINT delivery")

        # Verify background job executes and is reaped via WNOHANG
        sess.run_cmd("echo bg_ok &", ["["])
        time.sleep(0.1)
        sess.run_cmd("echo reap_tick", ["reap_tick"])
        print("[pass] background job & WNOHANG reaping")

        sess.run_cmd("uname", ["Malix 0.1.0 aarch64"])
        sess.run_cmd("uname -a", ["Malix malix 0.1.0"])
        print("[pass] uname")

        sess.run_cmd("ls /bin", ["init", "sh", "ls", "cat", "ps", "poweroff", "reboot", "kill", "sleep", "vi"])
        print("[pass] ls /bin")

        # Verify /proc pseudo-filesystem
        sess.run_cmd("cat /proc/version", ["Malix version 0.1.0 (aarch64)"])
        proc_uptime = sess.run_cmd("cat /proc/uptime", ["."])
        assert re.search(r"\d+\.\d{3} \d+", proc_uptime), f"Bad /proc/uptime:\n{proc_uptime}"
        sess.run_cmd("cat /proc/meminfo", ["MemTotal:", "MemFree:", "PageSize: 4096 B"])
        sess.run_cmd("ls /proc", ["uptime", "meminfo", "version", "1/"])
        sess.run_cmd("cat /proc/1/status", ["Name:\tinit", "Pid:\t1", "PPid:\t0", "State:", "Ticks:"])
        sess.run_cmd("cat /proc/1/cmdline", ["init"])
        sess.run_cmd("cd /proc/1", [], prompt="malix:/proc/1# ")
        sess.run_cmd("pwd", ["/proc/1"], prompt="malix:/proc/1# ")
        sess.run_cmd("cat status", ["Pid:\t1"], prompt="malix:/proc/1# ")
        sess.run_cmd("cd /", [], prompt="malix:/# ")
        print("[pass] /proc pseudo-filesystem (version, uptime, meminfo, ls, /proc/1/status, cd /proc/1)")

        # Verify /dev/null and /dev/zero device nodes
        sess.run_cmd("ls /dev", ["console", "null", "zero"])
        devnull_out = sess.run_cmd("cat /dev/null", [])
        # Output should only contain echoed command and prompt, no extra data lines
        devnull_lines = [ln.strip() for ln in devnull_out.splitlines() if ln.strip()]
        assert len(devnull_lines) == 2 and devnull_lines[0] == "cat /dev/null", (
            f"Expected empty output from cat /dev/null, got:\n{devnull_out}"
        )
        sess.run_cmd("echo test > /dev/null && echo ok_devnull", ["ok_devnull"])
        print("[pass] /dev/null and /dev/zero devices")

        # Verify sleep and kill -9 on background sleep
        sess.run_cmd("sleep -m 50 && echo slept_ok", ["slept_ok"])
        bg_out = sess.run_cmd("sleep 10 &", ["["])
        m_pid = re.search(r"\[(\d+)\]", bg_out)
        assert m_pid, f"Could not parse background PID from:\n{bg_out}"
        bg_pid = m_pid.group(1)
        sess.run_cmd(f"kill -9 {bg_pid}", [])
        time.sleep(0.1)
        sess.run_cmd("echo reaped_killed", ["reaped_killed"])
        print(f"[pass] sleep -m 50 and kill -9 on background sleep (pid {bg_pid})")

        # A tick counts from the deadline that passed, not from when the CPU
        # got to it: a hypervisor wakes the CPU out of wfi a few milliseconds
        # late, and a tick armed from "now" made every second last 1.23 of them
        t0 = time.monotonic()
        sess.run_cmd("sleep 5", ["malix:/# "])
        slept = time.monotonic() - t0
        assert 4.9 <= slept <= 5.9, f"sleep 5 lasted {slept:.2f} s of host time"
        print(f"[pass] sleep 5 keeps time ({slept:.2f} s of host time)")

        # The shell's line editor gets the arrow keys as raw bytes (ESC [ A
        # etc.), the same on the serial console and in a desktop terminal.
        # Assertions are on command output only: the echoed redraw carries
        # backspaces, so expect_line's exact-line match skips it.
        sess.run_cmd("echo hist-one", ["hist-one"])
        sess.run_cmd("echo hist-two", ["hist-two"])
        sess.send_raw(b"\x1b[A\n")               # Up, Return: the last entry
        expect_line(sess.read_until("malix:/# "), "hist-two", "history Up")
        sess.send_raw(b"\x1b[A\x1b[A\n")         # Up, Up, Return: one further
        expect_line(sess.read_until("malix:/# "), "hist-one", "history Up Up")
        sess.send_raw(b"\x1b[A\x1b[A\x1b[B\n")   # Up, Up, Down: forward again
        expect_line(sess.read_until("malix:/# "), "hist-two", "history Up Up Down")
        print("[pass] line editing: history recall with Up/Down")

        sess.send_raw(b"echo dr")                # typing, no Return yet
        sess.send_raw(b"\x1b[A")                 # Up: the last entry replaces it
        sess.send_raw(b"\x1b[B")                 # Down: the draft comes back
        sess.send_raw(b"aft\n")                  # finish the draft
        expect_line(sess.read_until("malix:/# "), "draft", "history draft restore")
        print("[pass] line editing: Down restores the draft being typed")

        sess.send_raw(b"echo ab")                # then walk left and insert
        sess.send_raw(b"\x1b[D\x1b[D")           # Left, Left: before the 'a'
        sess.send_raw(b"X")
        sess.send_raw(b"\x1b[F")                 # End
        sess.send_raw(b"c\n")
        expect_line(sess.read_until("malix:/# "), "Xabc", "insert in the middle")
        print("[pass] line editing: Left/End insert at the cursor")

        sess.send_raw(b"echo abcd")
        sess.send_raw(b"\x1b[D\x1b[D")           # Left, Left: before the 'c'
        sess.send_raw(b"\x7f\n")                 # Backspace: drop the 'b'
        expect_line(sess.read_until("malix:/# "), "acd", "backspace in the middle")
        print("[pass] line editing: Backspace closes the gap mid-line")

        sess.send_raw(b"echo abcd")
        sess.send_raw(b"\x1b[H")                 # Home
        sess.send_raw(b"\x1b[C\x1b[C\x1b[C\x1b[C\x1b[C")  # Right x5: before the 'a'
        sess.send_raw(b"\x1b[3~\n")              # Delete: drop the 'a'
        expect_line(sess.read_until("malix:/# "), "bcd", "delete under the cursor")
        print("[pass] line editing: Home/Delete remove under the cursor")

        sess.send_raw(b"ab")                     # Ctrl-A / Ctrl-E build around it
        sess.send_raw(b"\x01")                   # Ctrl-A: column 0
        sess.send_raw(b"echo ")                  # lands before the 'a'
        sess.send_raw(b"c")                      # lands mid-line
        sess.send_raw(b"\x05")                   # Ctrl-E: end of line
        sess.send_raw(b"d\n")                    # lands at the end
        expect_line(sess.read_until("malix:/# "), "cabd", "Ctrl-A / Ctrl-E")
        print("[pass] line editing: Ctrl-A / Ctrl-E")

        sess.send_raw(b"\x1b[Z\x1bOP")           # unknown CSI + keypad F1
        sess.send_raw(b"\n")                     # the line must still be empty
        stray_out = sess.read_until("malix:/# ")
        for junk in ("[Z", "OP", "command not found"):
            assert junk not in stray_out, f"stray sequence leaked {junk!r}:\n{stray_out}"
        print("[pass] line editing: stray escape sequences are swallowed")

        # Verify interactive vi editing via TTY input (insert + ESC + :wq)
        sess.send("vi /tmp/vi_test.txt")
        sess.read_until("/tmp/vi_test.txt", timeout=5.0)
        for b in b"ihello from vi\x1b:wq\n":
            os.write(sess.master_fd, bytes([b]))
            time.sleep(0.002)
        sess.read_until("malix:/# ", timeout=5.0)
        sess.run_cmd("cat /tmp/vi_test.txt", ["hello from vi"])
        # Verify vi -c scripting (append second line, delete first line with dd, save)
        sess.run_cmd("vi -c 'osecond line\\e:wq\\n' /tmp/vi_test.txt", [])
        sess.run_cmd("cat /tmp/vi_test.txt", ["hello from vi", "second line"])
        sess.run_cmd("vi -c 'dd:wq\\n' /tmp/vi_test.txt", [])
        vi_after_dd = sess.run_cmd("cat /tmp/vi_test.txt", ["second line"])
        assert "hello from vi" not in vi_after_dd, f"dd failed to delete line:\n{vi_after_dd}"
        sess.run_cmd("rm /tmp/vi_test.txt", [])
        print("[pass] vi (interactive TTY i/ESC/:wq, -c scripting, dd, save & rm)")

        sess.run_cmd(
            "mkdir /tmp/test && echo hello malix > /tmp/test/msg.txt && cat /tmp/test/msg.txt",
            ["hello malix"],
        )
        sess.run_cmd(
            "echo second line >> /tmp/test/msg.txt && cat < /tmp/test/msg.txt",
            ["hello malix", "second line"],
        )
        sess.run_cmd("touch /tmp/test/empty && ls /tmp/test", ["empty", "msg.txt"])
        print("[pass] mkdir, touch, redirection (<, >, >>), && chaining, cat")

        sess.run_cmd(
            "cat /tmp/test/msg.txt | cat | cat",
            ["hello malix", "second line"],
        )
        print("[pass] multi-stage pipelines (|)")

        sess.run_cmd("cd /tmp/test", [], prompt="malix:/tmp/test# ")
        sess.run_cmd("pwd", ["/tmp/test"], prompt="malix:/tmp/test# ")
        sess.run_cmd("cd /", [], prompt="malix:/# ")
        sess.run_cmd("rm /tmp/test/empty && rm /tmp/test/msg.txt && rm /tmp/test", [])
        print("[pass] cd, pwd, rm")

        sess.run_cmd("nope_cmd", ["command not found"])
        sess.run_cmd("cat /no_such_file", ["no such file"])
        sess.run_cmd("cd /no_such_dir", ["no such directory"])
        print("[pass] error handling (bad cmd, missing file/dir)")

        # A script runs by its interpreter, which may be a script itself:
        # four deep is allowed, five is refused.  Each interpreter used to be
        # exec'd from inside the exec of the script before it, one frame of
        # the kernel's deepest call chain more per script.
        for i in range(1, 4):
            sess.run_cmd(f"echo '#!/tmp/s{i + 1}' > /tmp/s{i}", [])
        sess.run_cmd("echo '#!/bin/echo' > /tmp/s4", [])
        # The bits are enforced now: a file echo made is 0644, and is run once
        # chmod lets it be
        sess.run_cmd("chmod +x /tmp/s1 /tmp/s2 /tmp/s3 /tmp/s4", [])
        sess.run_cmd("/tmp/s1", ["/tmp/s4 /tmp/s3 /tmp/s2 /tmp/s1"])
        print("[pass] a script four interpreters deep runs, the scripts its arguments")
        for i in range(1, 5):
            sess.run_cmd(f"echo '#!/tmp/t{i + 1}' > /tmp/t{i}", [])
        sess.run_cmd("echo '#!/bin/echo' > /tmp/t5", [])
        sess.run_cmd("chmod +x /tmp/t1 /tmp/t2 /tmp/t3 /tmp/t4 /tmp/t5", [])
        deep_out = sess.run_cmd("/tmp/t1", ["cannot execute"])
        assert "/tmp/t5" not in deep_out, f"a chain five scripts deep ran:\n{deep_out}"
        sess.run_cmd("echo alive", ["alive"])
        print("[pass] a script five deep is refused, and the kernel stands")
        for i in range(1, 5):
            sess.run_cmd(f"rm /tmp/s{i} /tmp/t{i}", [])
        sess.run_cmd("rm /tmp/t5", [])

        sess.run_cmd("ps", ["init", "sh", "ps"])
        sess.run_cmd("uptime", ["up ", "ms)"])

        free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_before == free_after, (
            f"Memory leak detected: free pages before={free_before}, after={free_after}"
        )
        print(f"[pass] ps, uptime, free (zero page leaks: {free_after} free pages)")

        sess.send("poweroff")
        rc = sess.wait_exit(timeout=10.0)
        assert rc == 0, f"expected QEMU exit code 0, got {rc}"
        assert "Powering off Malix..." in "".join(sess.transcript)
        print("[pass] PSCI poweroff (clean exit code 0)")

        print("\nAll Malix smoke tests passed!")
        return 0
    finally:
        sess.close()


if __name__ == "__main__":
    sys.exit(main())
