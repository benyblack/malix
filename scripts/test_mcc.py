#!/usr/bin/env python3
"""End-to-end self-hosting C compiler (mcc) test running INSIDE Malix QEMU."""

import os
import pty
import select
import subprocess
import sys
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.elf>", file=sys.stderr)
        return 2

    kernel_elf = sys.argv[1]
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

    def write_file(path: str, lines: list[str]) -> None:
        for idx, line in enumerate(lines):
            op = ">" if idx == 0 else ">>"
            escaped = line.replace("'", "")
            send(f"echo '{escaped}' {op} {path}")
            read_until("malix:/# ", timeout=8.0)

    try:
        print("[test-mcc] Booting Malix in QEMU...")
        read_until("malix:/# ", timeout=15.0)

        # 1. Recursive Fibonacci + for loop + printf
        write_file("/tmp/fib.c", [
            '#include "ulibc.h"',
            "#define TARGET 10",
            "int fib(int n) {",
            "    if (n <= 1) return n;",
            "    return fib(n - 1) + fib(n - 2);",
            "}",
            "int main() {",
            "    int sum = 0;",
            "    for (int i = 1; i <= TARGET; i++) sum += i;",
            '    printf("fib(%d)=%d sum=%d hex=0x%x\\n", TARGET, fib(TARGET), sum, 255);',
            "    return 0;",
            "}",
        ])
        send("mcc /tmp/fib.c -o /tmp/fib && /tmp/fib")
        out = read_until("malix:/# ", timeout=10.0)
        assert "[mcc] compiled /tmp/fib.c -> /tmp/fib" in out, out
        assert "fib(10)=55 sum=55 hex=0xff" in out, out
        print("[pass] mcc compiled & ran recursive Fibonacci + loop + printf")

        # 2. Arrays + pointers + prime sieve
        write_file("/tmp/primes.c", [
            '#include "ulibc.h"',
            "int sieve[32];",
            "int main() {",
            "    for (int i = 2; i <= 30; i++) sieve[i] = 1;",
            "    for (int i = 2; i * i <= 30; i++) {",
            "        if (sieve[i]) {",
            "            for (int j = i * i; j <= 30; j += i) sieve[j] = 0;",
            "        }",
            "    }",
            '    printf("PRIMES:");',
            "    for (int i = 2; i <= 30; i++) {",
            '        if (sieve[i]) printf(" %d", i);',
            "    }",
            '    printf("\\n");',
            "    return 0;",
            "}",
        ])
        send("mcc /tmp/primes.c -o /tmp/primes && /tmp/primes")
        out = read_until("malix:/# ", timeout=10.0)
        assert "PRIMES: 2 3 5 7 11 13 17 19 23 29" in out, out
        print("[pass] mcc compiled & ran global array prime sieve")

        # 3. Direct Malix syscalls (open/write/close) + char pointer strings
        write_file("/tmp/fio.c", [
            '#include "ulibc.h"',
            "int main() {",
            '    char *msg = "COMPILED_INSIDE_MALIX\\n";',
            "    int fd = open(\"/tmp/mcc_out.txt\", 0x0241);",
            "    write(fd, msg, strlen(msg));",
            "    close(fd);",
            '    puts("FIO_DONE");',
            "    return 0;",
            "}",
        ])
        send("mcc /tmp/fio.c -o /tmp/fio && /tmp/fio && cat /tmp/mcc_out.txt")
        out = read_until("malix:/# ", timeout=10.0)
        assert "FIO_DONE" in out, out
        assert "COMPILED_INSIDE_MALIX" in out, out
        print("[pass] mcc compiled & ran file I/O program using Malix syscalls")

        send("poweroff")
        try:
            proc.wait(timeout=10.0)
        except subprocess.TimeoutExpired:
            raise RuntimeError(qemu_hang.format_timeout(
                "QEMU did not exit after poweroff",
                gdb_port, kernel_path=kernel_elf, proc=proc,
            ))
        assert proc.returncode == 0
        print("\nAll self-hosting mcc tests passed!")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
        os.close(master_fd)


if __name__ == "__main__":
    sys.exit(main())
