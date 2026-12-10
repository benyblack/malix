#!/usr/bin/env python3
"""End-to-end Raspberry Pi 4B (-M raspi4b) boot, spin-table SMP, and live FDT test."""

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


def build_bcm2711_dtb() -> bytes:
    """Build a standard BCM2711 Raspberry Pi 4B device tree blob."""
    FDT_MAGIC = 0xD00DFEED
    FDT_BEGIN_NODE = 1
    FDT_END_NODE = 2
    FDT_PROP = 3
    FDT_END = 9

    strings = bytearray()
    str_map: dict[str, int] = {}

    def add_str(s: str) -> int:
        if s not in str_map:
            str_map[s] = len(strings)
            strings.extend(s.encode("ascii") + b"\x00")
        return str_map[s]

    st = bytearray()

    def align4() -> None:
        while len(st) % 4 != 0:
            st.append(0)

    def begin_node(name: str) -> None:
        st.extend(struct.pack(">I", FDT_BEGIN_NODE))
        st.extend(name.encode("ascii") + b"\x00")
        align4()

    def end_node() -> None:
        st.extend(struct.pack(">I", FDT_END_NODE))

    def prop(name: str, data: bytes) -> None:
        st.extend(struct.pack(">III", FDT_PROP, len(data), add_str(name)))
        st.extend(data)
        align4()

    def u32(*vals: int) -> bytes:
        return struct.pack(f">{len(vals)}I", *vals)

    def u64(*vals: int) -> bytes:
        return struct.pack(f">{len(vals)}Q", *vals)

    begin_node("")
    prop("model", b"Raspberry Pi 4 Model B\x00")
    prop("compatible", b"raspberrypi,4-model-b\x00brcm,bcm2711\x00")
    prop("#address-cells", u32(2))
    prop("#size-cells", u32(1))

    begin_node("memory@0")
    prop("device_type", b"memory\x00")
    prop("reg", u32(0, 0, 0x3B400000))
    end_node()

    begin_node("cpus")
    prop("#address-cells", u32(1))
    prop("#size-cells", u32(0))
    for i in range(4):
        begin_node(f"cpu@{i}")
        prop("device_type", b"cpu\x00")
        prop("compatible", b"arm,cortex-a72\x00")
        prop("reg", u32(i))
        prop("enable-method", b"spin-table\x00")
        prop("cpu-release-addr", u64(0xD8 + 8 * i))
        end_node()
    end_node()

    begin_node("timer")
    prop("compatible", b"arm,armv8-timer\x00")
    prop("interrupts", u32(1, 13, 0xF08, 1, 14, 0xF08, 1, 11, 0xF08, 1, 10, 0xF08))
    end_node()

    begin_node("soc")
    prop("#address-cells", u32(1))
    prop("#size-cells", u32(1))
    prop(
        "ranges",
        u32(0x7E000000, 0, 0xFE000000, 0x01800000)
        + u32(0x40000000, 0, 0xFF800000, 0x00800000),
    )

    begin_node("serial@7e201000")
    prop("compatible", b"arm,pl011\x00arm,primecell\x00")
    prop("reg", u32(0x7E201000, 0x1000))
    prop("interrupts", u32(0, 121, 4))
    prop("status", b"okay\x00")
    end_node()

    begin_node("interrupt-controller@40041000")
    prop("compatible", b"arm,gic-400\x00")
    prop("reg", u32(0x40041000, 0x1000, 0x40042000, 0x2000))
    end_node()

    end_node()
    end_node()
    st.extend(struct.pack(">I", FDT_END))

    rsvmap = b"\x00" * 16
    hdr_size = 40
    off_struct = hdr_size + len(rsvmap)
    off_strings = off_struct + len(st)
    total = off_strings + len(strings)
    hdr = struct.pack(
        ">10I",
        FDT_MAGIC,
        total,
        off_struct,
        off_strings,
        hdr_size,
        17,
        16,
        0,
        len(strings),
        len(st),
    )
    return bytes(hdr + rsvmap + st + strings)


def assert_raspi4_boot(boot: str, expect_live_fdt: bool) -> None:
    assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
    assert "entry=EL2" in boot, f"Expected EL2 entry on raspi4b:\n{boot}"
    assert "relocated image 0x200000 -> 0x80000" in boot, f"Expected downward relocation:\n{boot}"
    assert '[fdt]  model="Raspberry Pi 4 Model B"' in boot, f"Missing RPi4 model:\n{boot}"
    assert "ram=0x0+0x3c000000" in boot, f"Missing RAM at 0:\n{boot}"
    assert "uart=0xfe201000(irq 153)" in boot, f"Missing PL011 UART0 irq 153:\n{boot}"
    assert "gicv2(d=0xff841000,c=0xff842000)" in boot, f"Missing GIC-400:\n{boot}"
    assert "cpus=4" in boot, f"Missing cpus=4:\n{boot}"
    assert "virtio=0" in boot, f"Missing virtio=0:\n{boot}"
    assert "smp=spin-table" in boot, f"Missing smp=spin-table:\n{boot}"
    if expect_live_fdt:
        assert "(defaults)" not in boot, f"Expected live FDT, got defaults:\n{boot}"
    assert "[virtio] no VirtIO devices found" in boot, f"Missing graceful no-virtio message:\n{boot}"
    # Track 5: the BCM2711 SDHCI controllers are probed on every raspi4b
    # boot; without -sd they report no card, and ext2/fat find no block
    # device (the old "[ext2] no virtio-blk device" line is gone).
    assert "[sdhci] emmc at 0xfe300000 (irq 158): no card present" in boot, \
        f"Missing honest no-SD-card message:\n{boot}"
    assert "[sdhci] emmc2 at 0xfe340000 (irq 94): no card present" in boot, \
        f"Missing honest no-EMMC2-card message:\n{boot}"
    # Both card-less controllers run (and fail) card identification: that
    # path must leave no error status latched behind.
    assert "error status left latched" not in boot, \
        f"SDHCI error status survived card identification:\n{boot}"
    assert "[ext2] no block device with an ext2 filesystem" in boot, \
        f"Missing graceful no-ext2 message:\n{boot}"
    assert "[fat] no FAT partition found" in boot, \
        f"Missing graceful no-FAT message:\n{boot}"
    assert "[smp]  CPU 1 online" in boot, f"CPU 1 failed to come online:\n{boot}"
    assert "[smp]  CPU 2 online" in boot, f"CPU 2 failed to come online:\n{boot}"
    assert "[smp]  CPU 3 online" in boot, f"CPU 3 failed to come online:\n{boot}"
    assert "[smp]  4 CPUs online" in boot, f"Expected 4 CPUs online:\n{boot}"
    assert "Welcome to Malix 0.1.0" in boot, f"Missing MOTD banner:\n{boot}"


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <build-raspi4b/malix.img>", file=sys.stderr)
        return 2

    img_path = sys.argv[1]
    if not os.path.exists(img_path):
        print(f"error: raspi4b image not found: {img_path}", file=sys.stderr)
        return 2

    # Verify Image header magic
    hdr = open(img_path, "rb").read(64)
    assert hdr[0x38:0x3C] == b"ARM\x64", f"Bad ARM64 Image magic in {img_path}"

    # 1. Boot exact QEMU raspi4b command (no -dtb, uses board defaults + spin-table SMP)
    cmd_default = [
        "qemu-system-aarch64",
        "-M", "raspi4b",
        "-kernel", img_path,
        "-nographic",
        "-monitor", "none",
    ]
    sess = QemuSession(cmd_default, kernel_path=img_path)
    try:
        print("[test-raspi4] Booting Malix on QEMU raspi4b (no -dtb, board defaults)...")
        boot = sess.read_until("malix:/# ", timeout=25.0)
        assert_raspi4_boot(boot, expect_live_fdt=False)
        print("[pass] Boot banner, EL2->EL1, relocation 0x200000->0x80000, 4 CPUs (spin-table), no-virtio")

        free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))

        sess.run_cmd("uname -a", ["Malix", "SMP", "(4 CPUs)"])
        sess.run_cmd("ls /bin", ["init", "sh", "ls", "cat", "ps", "poweroff", "t1test"])
        sess.run_cmd("cat /etc/hostname", ["malix"])
        sess.run_cmd("ps", ["PID", "PPID", "CPU", "STATE", "TICKS", "NAME", "init", "sh", "ps"])
        sess.run_cmd("cat /proc/cpuinfo", [
            "processor\t: 0",
            "processor\t: 1",
            "processor\t: 2",
            "processor\t: 3",
            "online_cpus\t: 4",
        ])
        print("[pass] Interactive shell (uname -a, ls /bin, cat /etc/hostname, ps CPU col, /proc/cpuinfo)")

        sess.run_cmd("t1test", [
            "[t1test] PASS heap_and_mmap",
            "[t1test] PASS cow_fork",
            "[t1test] PASS signals_and_wnohang",
            "[t1test] ALL PASS",
        ], timeout=25.0)
        print("[pass] t1test on raspi4b (4 Cortex-A72 cores)")

        free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_before == free_after, (
            f"Memory leak detected on raspi4b: before={free_before}, after={free_after}"
        )
        print(f"[pass] Zero leaked pages on raspi4b ({free_after} free pages)")

        # Poweroff without semihosting: kernel prints halt message and silently executes WFI
        sess.send("poweroff")
        halt_out = sess.read_until("[power] System halted.", timeout=10.0)
        full = "".join(sess.transcript)
        assert "[KERNEL PANIC]" not in full, f"Kernel panic on poweroff:\n{full}"
        assert "Powering off Malix..." in full
        assert "[power] System halted." in halt_out
        print("[pass] poweroff cleanly halted CPU without panic (PSCI unavailable on raspi4b)")
    finally:
        sess.close()

    # 2. Boot QEMU raspi4b with live BCM2711 DTB + semihosting for clean exit code 0
    with tempfile.NamedTemporaryFile(suffix=".dtb", delete=False) as tf:
        dtb_path = tf.name
        tf.write(build_bcm2711_dtb())
    try:
        cmd_dtb = [
            "qemu-system-aarch64",
            "-M", "raspi4b",
            "-dtb", dtb_path,
            "-semihosting-config", "enable=on,target=native",
            "-kernel", img_path,
            "-nographic",
            "-monitor", "none",
        ]
        sess2 = QemuSession(cmd_dtb, kernel_path=img_path)
        try:
            print("[test-raspi4] Booting Malix on QEMU raspi4b with live BCM2711 -dtb + semihosting...")
            boot2 = sess2.read_until("malix:/# ", timeout=25.0)
            assert_raspi4_boot(boot2, expect_live_fdt=True)
            sess2.run_cmd("uname -a", ["Malix", "SMP", "(4 CPUs)"])
            sess2.send("poweroff")
            rc = sess2.wait_exit(timeout=10.0)
            assert rc == 0, f"Expected semihosting exit code 0, got {rc}"
            full2 = "".join(sess2.transcript)
            assert "[KERNEL PANIC]" not in full2, f"Kernel panic:\n{full2}"
            print("[pass] Live BCM2711 FDT parsed + 4 CPUs online + semihosting poweroff (exit code 0)")
        finally:
            sess2.close()
    finally:
        if os.path.exists(dtb_path):
            os.unlink(dtb_path)

    print("\nAll Malix Raspberry Pi 4B tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
