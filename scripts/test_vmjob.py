#!/usr/bin/env python3
"""End-to-end demand paging + POSIX job control test for Malix (Phase 2 Track 2)."""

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
    def __init__(self, kernel_elf: str, ncpus: int = 0) -> None:
        if ncpus <= 0:
            ncpus = qemu_hang.default_cpus()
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

    def send_raw(self, data: bytes) -> None:
        os.write(self.master_fd, data)

    def run_cmd(self, cmd: str, expect: list[str], prompt: str = "malix:/# ",
                timeout: float = 20.0) -> str:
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

    sess = QemuSession(kernel_elf)
    try:
        print("[test] Booting Malix in QEMU...")
        boot = sess.read_until("malix:/# ", timeout=20.0)
        assert "Welcome to Malix 0.1.0" in boot, "MOTD banner missing"
        print("[pass] Boot")

        free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))

        # --- demand paging + mmap + writeback (user-level t2test) ---
        sess.run_cmd("t2test", [
            "[t2test] PASS demand_mmap",
            "[t2test] PASS demand_brk",
            "[t2test] PASS stack_growth",
            "[t2test] PASS shared_file_mmap",
            "[t2test] PASS private_cow_mmap",
            "[t2test] PASS msync_persist",
            "[t2test] PASS madvise_dontneed",
            "[t2test] PASS fork_cow_lazy",
            "[t2test] PASS rewrite_under_mapping",
            "[t2test] PASS cut_page_sigbus",
            "[t2test] ALL PASS",
        ], timeout=40.0)
        print("[pass] t2test (lazy mmap/brk/stack, shared+private file mmap, msync, madvise, "
              "COW fork, a file written again under a mapping, SIGBUS on a cut page)")

        free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_before == free_after, (
            f"Memory leak detected after t2test: before={free_before}, after={free_after}"
        )
        print(f"[pass] zero page leaks around t2test ({free_after} free pages)")

        # --- /proc/meminfo reports the unified page cache ---
        meminfo_out = sess.run_cmd("cat /proc/meminfo", ["MemTotal:", "MemFree:", "Cached:"])
        m_cached = re.search(r"Cached:\s+(\d+) kB", meminfo_out)
        assert m_cached, f"Missing Cached: line:\n{meminfo_out}"
        cached_kb = int(m_cached.group(1))
        assert cached_kb > 0, "Expected nonzero Cached (initrd contents live in the page cache)"
        print(f"[pass] /proc/meminfo Cached: {cached_kb} kB (unified page cache)")

        # --- job control: Ctrl-Z on a foreground job ---
        sess.send("sleep 10")
        sess.read_until("sleep 10", timeout=5.0)
        # The shell takes a line about a millisecond after its newline: one
        # written whole has its echo after 1.0 to 1.2 ms and its prompt after
        # 1.8 to 2.0.  A Ctrl-Z that comes before the shell has given the job
        # the terminal goes to the shell, which ignores it at its prompt: the
        # job runs on, and no prompt comes for ten seconds.  The character a
        # millisecond after the newline, as this suite typed it, was lost in
        # 9 of 15 tries on the witness build and in 3 of 15 on the default
        # one; five milliseconds after it, in none of 12.
        time.sleep(1.0)
        sess.send_raw(b"\x1a")
        zc_out = sess.read_until("malix:/# ", timeout=5.0)
        assert "^Z" in zc_out, f"Expected ^Z on Ctrl-Z:\n{zc_out}"
        assert "[1]+ Stopped sleep 10" in zc_out, f"Expected Stopped message:\n{zc_out}"
        print("[pass] Ctrl-Z stops foreground sleep (^Z + '[1]+ Stopped')")

        jobs_out = sess.run_cmd("jobs", ["[1]", "Stopped", "sleep 10"])
        print("[pass] jobs lists the stopped job")

        bg_out = sess.run_cmd("bg %1", ["[1] sleep 10 &"])
        print("[pass] bg %1 resumes the stopped job")
        jobs_out = sess.run_cmd("jobs", ["[1]", "Running", "sleep 10"])
        print("[pass] jobs shows the resumed job as Running")

        # fg %1: bring it back and let it finish.  The sleep is over ten
        # seconds after it began, the second it stood stopped included, so
        # eight or nine are left here.  Until the kernel's sleep stopped
        # where it was and slept on when continued, the job was over the
        # moment `bg` ran it again, and this came back at once.
        t_fg = time.monotonic()
        sess.send("fg %1")
        sess.read_until("malix:/# ", timeout=15.0)
        waited = time.monotonic() - t_fg
        assert waited >= 6.0, f"fg %1 came back after {waited:.1f} s, before the job could be over"
        print(f"[pass] fg %1 waits in the foreground until the job exits ({waited:.1f} s)")

        # --- background job lifecycle ---
        bg_out = sess.run_cmd("sleep 30 &", [])
        m = re.search(r"\[(\d+)\]", bg_out)
        assert m, f"Could not parse background pid from:\n{bg_out}"
        bg_pid = m.group(1)
        print(f"[pass] background launch prints [{bg_pid}] (backward-compatible format)")

        jobs_out = sess.run_cmd("jobs", ["Running", "sleep 30"])
        print("[pass] jobs lists background job as Running")

        # --- Ctrl-C only hits the foreground job; background survives ---
        sess.send("t1test hang")
        sess.read_until("[t1test] sleeping...", timeout=5.0)
        sess.send_raw(b"\x03")
        cc_out = sess.read_until("malix:/# ", timeout=5.0)
        assert "^C" in cc_out, f"Expected ^C:\n{cc_out}"
        jobs_out = sess.run_cmd("jobs", ["Running", "sleep 30"])
        print("[pass] Ctrl-C kills only the foreground job (background sleep survived)")

        # --- kill -9 %n by job spec, then by pid ---
        # The shell reports a finished job before a prompt, and no sooner:
        # the killed one has to have had its turn on a CPU first.  The notice
        # comes with the prompt after a command line: mostly the next one;
        # one after it, when the line's own echo and the shell ran before
        # the killed one (one run in sixteen, once, before this asked with
        # more lines); or the one after the kill itself, when a timer tick
        # gave the killed one its turn in between (2 of 900 kills in one
        # boot).  All of them are read.
        reap_out = sess.run_cmd("kill -9 %1", [])
        for _ in range(10):
            reap_out += sess.run_cmd("echo reaped_killed", ["reaped_killed"])
            if "[1]+ Done sleep 30" in reap_out:
                break
        assert "[1]+ Done sleep 30" in reap_out, (
            f"Expected async Done notification:\n{reap_out}"
        )
        print("[pass] kill -9 %1 + async '[1]+ Done sleep 30' notification")

        # --- SIGTTIN: background reader of the tty gets stopped ---
        bg_out = sess.run_cmd("cat &", [])
        m2 = re.search(r"\[(\d+)\]", bg_out)
        assert m2, f"Could not parse cat pid from:\n{bg_out}"
        cat_pid = int(m2.group(1))
        # The reader is stopped once it has started and reached its first
        # read, and the shell reports a stop after a command line: the one
        # that launched it, if the reader was quick, or one after it
        ttin_out = bg_out
        for _ in range(10):
            if "Stopped (tty input)" in ttin_out:
                break
            ttin_out += sess.run_cmd("echo tick", ["tick"])
        assert "Stopped (tty input)" in ttin_out, (
            f"Expected SIGTTIN stop notification:\n{ttin_out}"
        )
        ps_out = sess.run_cmd("ps", ["STOPPED"])
        print("[pass] background tty reader stopped by SIGTTIN ('Stopped (tty input)', ps STOPPED)")

        sess.run_cmd(f"kill -9 {cat_pid}", [])
        sess.run_cmd("echo cleaned", ["cleaned"])
        print("[pass] SIGTTIN-stopped job killed cleanly")

        # --- a job that was stopped keeps its place until it dies, and gives
        # it up then.  Nine stopped and killed one after the other, each told
        # of as the first was and told of at its end.  Until the shell dealt
        # with what came for a job after its stop, a stopped job kept its
        # place for good and the eighth job after got none: stopped, with
        # nothing said ---
        for i in range(9):
            sess.send("sleep 10")
            sess.read_until("sleep 10", timeout=5.0)
            time.sleep(1.0)
            sess.send_raw(b"\x1a")
            zc_out = sess.read_until("malix:/# ", timeout=5.0)
            m = re.search(r"\[(\d+)\]\+ Stopped sleep 10", zc_out)
            assert m, f"Job {i + 1} of nine stopped and killed: expected a Stopped message:\n{zc_out}"
            # The end comes with a prompt after the killed one has had its
            # turn on a CPU: mostly the next one
            end = f"[{m.group(1)}]+ Done sleep 10"
            kill_out = sess.run_cmd(f"kill -9 %{m.group(1)}", [])
            for _ in range(10):
                if end in kill_out:
                    break
                kill_out += sess.run_cmd("echo reaped_killed", ["reaped_killed"])
            assert end in kill_out, f"Job {i + 1} of nine killed: expected its end to be told:\n{kill_out}"
        jobs_out = sess.run_cmd("jobs", [])
        assert "sleep 10" not in jobs_out, f"Nine jobs stopped and killed, and `jobs` still has:\n{jobs_out}"
        print("[pass] nine jobs stopped and killed one after the other: each told of, none left in `jobs`")

        # --- fg of a stopped job, and Ctrl-Z again under it: told of, and
        # still there for `jobs` and `%n`.  Until `fg` kept a job that was
        # stopped under it, the job was taken from the table whatever had
        # come of it, and this one could be reached by neither.  The job is a
        # `cat`, and it reads what is typed each time it is brought back.
        # The console echoes nothing to a job and the shell is not reading:
        # the line is on the console because `cat` read it and wrote it.
        # A read of the terminal cut short by a stop had failed with EINTR
        # by the time the process ran again, and `cat` ended at the first
        # `fg`: until the kernel sent a call cut short by a stop back to
        # where it was called, the line typed here went to the shell, and
        # there was no job left to stop a second time ---
        sess.send("cat")
        sess.read_until("cat", timeout=5.0)
        time.sleep(1.0)
        sess.send_raw(b"\x1a")
        zc_out = sess.read_until("malix:/# ", timeout=5.0)
        m = re.search(r"\[(\d+)\]\+ Stopped cat", zc_out)
        assert m, f"Expected the stopped cat to be told of:\n{zc_out}"
        job = m.group(1)
        sess.send(f"fg %{job}")
        time.sleep(0.5)
        sess.send("line one after fg")
        sess.read_until("line one after fg", timeout=5.0)
        sess.send_raw(b"\x1a")
        zc_out = sess.read_until("malix:/# ", timeout=5.0)
        assert f"[{job}]+ Stopped cat" in zc_out, (
            f"Expected the job to be told of stopped again, with `cat` still reading:\n{zc_out}"
        )
        jobs_out = sess.run_cmd("jobs", [f"[{job}]", "Stopped", "cat"])
        sess.send(f"fg %{job}")
        time.sleep(0.5)
        sess.send("line two after fg")
        sess.read_until("line two after fg", timeout=5.0)
        sess.send_raw(b"\x1a")
        zc_out = sess.read_until("malix:/# ", timeout=5.0)
        assert f"[{job}]+ Stopped cat" in zc_out, f"Expected the job to be told of stopped a third time:\n{zc_out}"
        end = f"[{job}]+ Done cat"
        kill_out = sess.run_cmd(f"kill -9 %{job}", [])
        for _ in range(10):
            if end in kill_out:
                break
            kill_out += sess.run_cmd("echo reaped_killed", ["reaped_killed"])
        assert end in kill_out, f"Expected the job's end to be told:\n{kill_out}"
        print("[pass] a job stopped again under fg keeps its place: told of, in `jobs`, "
              "and a `cat` brought back twice reads a line each time")

        # --- /proc/<pid>/status exposes PGid/Sid; ps has a PGID column ---
        status_out = sess.run_cmd("cat /proc/1/status", ["Name:", "Pid:", "PPid:", "PGid:", "Sid:", "State:"])
        print("[pass] /proc/1/status shows PGid and Sid")

        ps_out = sess.run_cmd("ps", ["PID", "PPID", "PGID", "CPU", "STATE", "TICKS", "NAME", "sh"])
        print("[pass] ps shows PGID column")

        free_end = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_before == free_end, (
            f"Memory leak at end: before={free_before}, after={free_end}"
        )
        print(f"[pass] final zero page leaks ({free_end} free pages)")

        sess.send("poweroff")
        rc = sess.wait_exit(timeout=10.0)
        assert rc == 0, f"expected QEMU exit code 0, got {rc}"
        print("[pass] PSCI poweroff (clean exit code 0)")

        full = "".join(sess.transcript)
        assert "[KERNEL PANIC]" not in full, f"Kernel panic detected:\n{full}"

        print("\nAll Malix VM/job-control tests passed!")
        return 0
    finally:
        sess.close()


if __name__ == "__main__":
    sys.exit(main())
