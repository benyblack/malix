#!/usr/bin/env python3
"""End-to-end ARM64 Linux Image verification test on QEMU virt (EL1, EL2, relocation)."""

import os
import pty
import re
import select
import struct
import subprocess
import sys
import tempfile
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402


class QemuSession:
    def __init__(self, cmd: list[str], kernel_path: str | None = None) -> None:
        self.kernel_path = kernel_path
        self.gdb_port = qemu_hang.pick_gdb_port()
        cmd = list(cmd) + qemu_hang.gdb_args(self.gdb_port)
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        self.proc = subprocess.Popen(
            cmd,
            stdin=slave_fd,
            stdout=slave_fd,
            stderr=slave_fd,
            close_fds=True,
        )
        os.close(slave_fd)
        self.transcript: list[str] = []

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
            self.gdb_port, kernel_path=self.kernel_path, proc=self.proc,
        ))

    def send(self, line: str) -> None:
        for ch in (line + "\n").encode("utf-8"):
            os.write(self.master_fd, bytes([ch]))
            time.sleep(0.001)

    def run_cmd(self, cmd: str, expect: list[str], prompt: str = "malix:/# ",
                timeout: float = 15.0) -> str:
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
            self.gdb_port, kernel_path=self.kernel_path, proc=self.proc,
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


def verify_image_header(img_path: str) -> None:
    data = open(img_path, "rb").read()
    assert len(data) >= 64, f"Image too small: {len(data)} bytes"
    code0, code1, text_off, img_sz, flags, r2, r3, r4, magic, r5 = struct.unpack(
        "<IIQQQQQQ4sI", data[:64]
    )
    assert (code0 >> 26) == 0x05, f"code0 is not an AArch64 B instruction: 0x{code0:08x}"
    assert code1 == 0, f"expected code1=0, got 0x{code1:08x}"
    assert text_off == 0, f"expected text_offset=0, got 0x{text_off:x}"
    assert img_sz > len(data), f"image_size 0x{img_sz:x} must cover .bss (> 0x{len(data):x})"
    assert flags == 0xA, f"expected flags=0xA (LE, 4 KiB pages, anywhere in RAM), got 0x{flags:x}"
    assert magic == b"ARM\x64", f"bad Image magic: {magic!r}"
    assert (r2, r3, r4, r5) == (0, 0, 0, 0), f"non-zero reserved header fields"
    print(f"[pass] ARM64 Linux Image header verified (image_size=0x{img_sz:x}, file=0x{len(data):x}, flags=0x{flags:x})")


def run_virt_boot(img_path: str, label: str, extra_machine: str = "",
                  expect_el: str = "entry=EL1", expect_psci: str = "psci=hvc",
                  expect_reloc: str | None = None,
                  sym_path: str | None = None) -> None:
    machine = "virt,gic-version=2" + (f",{extra_machine}" if extra_machine else "")
    cmd = [
        "qemu-system-aarch64",
        "-M", machine,
        "-cpu", "cortex-a53",
        "-m", "128M",
        "-smp", "4",
        "-nic", "none",
        "-nographic",
        "-monitor", "none",
        "-kernel", img_path,
    ]
    sess = QemuSession(cmd, kernel_path=sym_path or img_path)
    try:
        print(f"[test-image] Booting {label}...")
        boot = sess.read_until("malix:/# ", timeout=20.0)
        assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
        assert expect_el in boot, f"Expected {expect_el!r} in boot:\n{boot}"
        if expect_reloc:
            assert expect_reloc in boot, f"Expected {expect_reloc!r} in boot:\n{boot}"
        assert '[fdt]  model="linux,dummy-virt"' in boot, f"Missing virt model in [fdt]:\n{boot}"
        assert "ram=0x40000000+0x8000000" in boot, f"Missing 128M RAM in [fdt]:\n{boot}"
        assert "uart=0x9000000(irq 33)" in boot, f"Missing PL011 UART in [fdt]:\n{boot}"
        assert "gicv2(d=0x8000000,c=0x8010000)" in boot, f"Missing GICv2 in [fdt]:\n{boot}"
        assert "cpus=4" in boot, f"Missing cpus=4 in [fdt]:\n{boot}"
        assert "virtio=32" in boot, f"Missing virtio=32 in [fdt]:\n{boot}"
        assert expect_psci in boot, f"Missing {expect_psci!r} in [fdt]:\n{boot}"
        assert "(defaults)" not in boot, f"Should have parsed live FDT:\n{boot}"
        assert "[smp]  4 CPUs online" in boot, f"Expected 4 CPUs online:\n{boot}"

        free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        sess.run_cmd("uname -a", ["Malix", "SMP", "(4 CPUs)"])
        sess.run_cmd("ls /bin", ["init", "sh", "ls", "cat", "ps", "poweroff"])
        free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_before == free_after, f"Page leak: before={free_before}, after={free_after}"

        sess.send("poweroff")
        rc = sess.wait_exit(timeout=10.0)
        assert rc == 0, f"Expected QEMU exit code 0, got {rc}"
        full = "".join(sess.transcript)
        assert "[KERNEL PANIC]" not in full, f"Kernel panic:\n{full}"
        assert "Powering off Malix..." in full
        print(f"[pass] {label} ({expect_el}, {expect_psci}, 4 CPUs, shell, 0 leaks, exit 0)")
    finally:
        sess.close()


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build/malix.img>", file=sys.stderr)
        return 2

    img_path = sys.argv[1]
    if not os.path.exists(img_path):
        print(f"error: image not found: {img_path}", file=sys.stderr)
        return 2

    verify_image_header(img_path)

    # 1. Raw Image on QEMU virt (EL1, PSCI HVC, 4 CPUs)
    run_virt_boot(
        img_path,
        label="virt raw Image (EL1, -smp 4)",
        expect_el="entry=EL1",
        expect_psci="psci=hvc",
    )

    # 2. Raw Image on QEMU virt with virtualization=on (EL2 -> EL1 drop, PSCI SMC, 4 CPUs)
    run_virt_boot(
        img_path,
        label="virt raw Image (EL2 virtualization=on, -smp 4)",
        extra_machine="virtualization=on",
        expect_el="entry=EL2",
        expect_psci="psci=smc",
    )

    # 3. Exercise upward overlapping self-relocation (0x40080000 -> 0x40200000)
    #    QEMU 10 loads text_offset=0 at RAM+0x200000 and text_offset=0x80000 at RAM+0x80000.
    with tempfile.NamedTemporaryFile(suffix=".img", delete=False) as tf:
        reloc_path = tf.name
        patched = bytearray(open(img_path, "rb").read())
        struct.pack_into("<Q", patched, 8, 0x80000)
        tf.write(patched)
    try:
        run_virt_boot(
            reloc_path,
            label="virt raw Image self-relocation (0x40080000 -> 0x40200000, -smp 4)",
            expect_el="entry=EL1",
            expect_psci="psci=hvc",
            expect_reloc="relocated image 0x40080000 -> 0x40200000",
            sym_path=img_path,
        )
    finally:
        if os.path.exists(reloc_path):
            os.unlink(reloc_path)

    print("\nAll Malix ARM64 Image tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
