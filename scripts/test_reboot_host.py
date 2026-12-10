#!/usr/bin/env python3
"""A reboot asked of the host: reboot=host on the kernel's command line.

The window of an Apple Silicon Mac (tools/malix-vm) cannot boot a kernel
installed on the disk after a guest's reset, for Virtualization.framework
restarts the guest from the one file it was given.  So with reboot=host the
kernel says on the console that the machine may be started again, and waits
to be stopped by the host.

Here there is no host, and that is the point: under QEMU with -no-reboot,
the words must come at once, and nothing else may happen until the firmware's
reset follows them three seconds later, as it does anywhere else.  Without
the token on the command line a reboot is the firmware's at once.

Runs inside the build container:  make test-reboot-host
  or directly:  python3 scripts/test_reboot_host.py <build/malix.elf>
"""

import os
import pty
import select
import subprocess
import sys
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402

# the kernel's words, in kernel/arch/aarch64/psci.c, and how long it waits
MARKER = "[reboot] malix-vm: start the machine again"
WAIT_SECONDS = 3.0


class Session:
    def __init__(self, kernel_elf: str, append: str) -> None:
        self.kernel_elf = kernel_elf
        self.gdb_port = qemu_hang.pick_gdb_port()
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        self.proc = subprocess.Popen(
            ["qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a53",
             "-m", "128M", "-smp", str(qemu_hang.default_cpus()),
             "-nic", "none", "-nographic", "-monitor", "none",
             *qemu_hang.gdb_args(self.gdb_port),
             "-no-reboot", "-kernel", kernel_elf, "-append", append],
            stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True)
        os.close(slave_fd)
        self.said = ""

    def hang_diag(self) -> str:
        return "\n" + qemu_hang.diagnose(
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc
        )

    def read_until(self, marker: str, timeout: float) -> bool:
        """whether the serial line said MARKER within the time; it keeps all it said"""
        deadline = time.monotonic() + timeout
        while marker not in self.said and time.monotonic() < deadline and self.proc.poll() is None:
            rlist, _, _ = select.select([self.master_fd], [], [], 0.1)
            if not rlist:
                continue
            try:
                chunk = os.read(self.master_fd, 65536)
            except OSError:
                break
            if not chunk:
                break
            self.said += chunk.decode("utf-8", errors="replace")
        return marker in self.said

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        os.close(self.master_fd)


def boot(kernel_elf: str, append: str) -> Session:
    sess = Session(kernel_elf, append)
    assert sess.read_until("malix:/# ", 15.0), (
        f"Malix did not come up with {append!r}:\n{sess.said[-2000:]}{sess.hang_diag()}"
    )
    assert "[KERNEL PANIC]" not in sess.said, f"Kernel panic during boot:\n{sess.said[-2000:]}"
    return sess


def reboot_and_time(sess: Session) -> tuple:
    """a reboot, then (seconds to the kernel's words, or None; seconds to the
    machine's end), waiting for the end for twenty seconds at most"""
    os.write(sess.master_fd, b"reboot\n")
    sent = time.monotonic()
    words_at = None
    while sess.proc.poll() is None and time.monotonic() - sent < 20.0:
        if sess.read_until("never said", 0.05):
            break
        if words_at is None and MARKER in sess.said:
            words_at = time.monotonic() - sent
    if words_at is None and MARKER in sess.said:
        words_at = time.monotonic() - sent
    return words_at, time.monotonic() - sent


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2
    kernel_elf = os.path.abspath(sys.argv[1])
    sess = None
    try:
        print("[test-reboot-host] Booting with reboot=host on the command line...")
        sess = boot(kernel_elf, "console=ttyAMA0 reboot=host")
        said, ended = reboot_and_time(sess)
        assert said is not None, (
            f"The kernel did not ask for the machine to be started again:\n"
            f"{sess.said[-1500:]}{sess.hang_diag()}"
        )
        assert 2.0 <= ended <= 10.0, (
            f"The machine ended {ended:.2f} s after the reboot: the kernel did not wait "
            f"{WAIT_SECONDS:.0f} s for a host{sess.hang_diag()}")
        assert sess.proc.returncode == 0, f"QEMU exited with {sess.proc.returncode}"
        sess.close()
        sess = None
        print(f"[pass] a reboot says so on the console, {said:.2f} s after the command, and waits: "
              f"with no host coming, the firmware's reset ends the machine {ended:.1f} s later")
        print(f"[pass] the words are the window's to read: {MARKER}")

        print("[test-reboot-host] Booting without the token...")
        sess = boot(kernel_elf, "console=ttyAMA0")
        said, ended = reboot_and_time(sess)
        assert said is None, f"Without reboot=host the kernel asked a host anyway:\n{sess.said[-1500:]}"
        assert ended < 1.0, f"Without the token a reboot should be the firmware's at once, not {ended:.1f} s"
        assert sess.proc.returncode == 0, f"QEMU exited with {sess.proc.returncode}"
        sess.close()
        sess = None
        print(f"[pass] without the token a reboot is the firmware's at once ({ended:.2f} s), as on "
              "any other machine")

        print("\nA reboot asked of the host: all tests passed!")
        return 0
    finally:
        if sess:
            sess.close()


if __name__ == "__main__":
    sys.exit(main())
