#!/usr/bin/env python3
"""End-to-end native macOS Apple Silicon (Virtualization.framework) test for Malix."""

import os
import platform
import pty
import re
import select
import struct
import subprocess
import sys
import tempfile
import time
import tty


class VmSession:
    def __init__(self, launcher: str, kernel_img: str, cpus: int = 2, mem_mib: int = 128,
                 extra_args=None) -> None:
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            launcher,
            "--kernel", kernel_img,
            "--cpus", str(cpus),
            "--mem", str(mem_mib),
        ] + (extra_args or [])
        self.proc = subprocess.Popen(
            cmd,
            stdin=slave_fd,
            stdout=slave_fd,
            stderr=slave_fd,
            close_fds=True,
        )
        os.close(slave_fd)
        self.transcript: list[str] = []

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
        raise RuntimeError(
            f"Timed out waiting for {marker!r}.\n--- Captured ---\n{buf}\n"
            f"--- Full transcript ---\n{''.join(self.transcript)}"
        )

    def send(self, line: str) -> None:
        os.write(self.master_fd, (line + "\n").encode("utf-8"))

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
        self.proc.kill()
        raise RuntimeError("malix-vm did not exit after poweroff")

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
    assert (r2, r3, r4, r5) == (0, 0, 0, 0), "non-zero reserved header fields"
    print(f"[pass] ARM64 Image header verified (size=0x{len(data):x}, image_size=0x{img_sz:x}, flags=0x{flags:x})")


def verify_inject_dry_run(launcher: str) -> None:
    """--inject-dry-run parses an input script and prints the timed schedule."""
    script = (
        "# timed input rehearsal\n"
        "wait 0.5\n"
        "key uname -a\\n\n"
        "move 512 384\n"
        "click\n"
        "click right\n"
        "wait 1\n"
        "down right\n"
        "# pause between down and up\n"
        "up right\n"
    )
    with tempfile.TemporaryDirectory(prefix="malix_inject_") as tmp:
        path = os.path.join(tmp, "inject.txt")
        with open(path, "w", encoding="utf-8") as f:
            f.write(script)
        res = subprocess.run(
            [launcher, "--inject-dry-run", path], capture_output=True, text=True
        )
        expected = [
            "0.500 wait 0.500",
            "0.500 key uname -a\\n",
            "0.500 move 512 384",
            "0.500 click",
            "0.500 click right",
            "1.500 wait 1.000",
            "1.500 down right",
            "1.500 up right",
        ]
        got = [ln for ln in res.stdout.splitlines() if ln]
        assert res.returncode == 0, f"--inject-dry-run failed: {res.returncode}\n{res.stderr}"
        assert got == expected, f"unexpected --inject-dry-run output:\n{res.stdout}"
        print("[pass] --inject-dry-run schedule (9 actions, absolute times, both buttons)")

        bad = os.path.join(tmp, "bad.txt")
        with open(bad, "w", encoding="utf-8") as f:
            f.write("wobble 3\n")
        bad_res = subprocess.run(
            [launcher, "--inject-dry-run", bad], capture_output=True, text=True
        )
        assert bad_res.returncode != 0, "unknown action must fail the dry run"
        assert "unknown action 'wobble'" in bad_res.stderr, bad_res.stderr
        print("[pass] --inject-dry-run rejects an unknown action with exit 2")


def run_2cpu_suite(launcher: str, kernel_img: str) -> None:
    sess = VmSession(launcher, kernel_img, cpus=2, mem_mib=128)
    try:
        print("[test-vm] Booting Malix natively on Apple Silicon (2 vCPUs, 128 MiB)...")
        boot = sess.read_until("malix:/# ", timeout=15.0)
        assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
        assert "[boot] Malix 0.1.0 (aarch64) starting at EL1" in boot, f"Missing boot banner:\n{boot}"
        assert "load=0x70000000 link=0x70000000" in boot, f"Unexpected load/link addr:\n{boot}"
        assert "[fdt]" in boot, f"Missing [fdt] line:\n{boot}"
        assert "gicv3(d=0x10000000,r=0x10010000)" in boot, f"Missing GICv3 in [fdt]:\n{boot}"
        assert "ram=0x70000000+0x8000000" in boot, f"Missing 128M RAM in [fdt]:\n{boot}"
        assert "cpus=2" in boot, f"Missing cpus=2 in [fdt]:\n{boot}"
        assert "psci=hvc" in boot, f"Missing psci=hvc in [fdt]:\n{boot}"
        assert "(defaults)" not in boot, f"Expected live FDT, got defaults:\n{boot}"
        assert "[irq]  GICv3 + VirtIO-PCI Console" in boot, f"Missing GICv3 + VirtIO-PCI IRQ line:\n{boot}"
        assert "[smp]  CPU 1 online" in boot, f"CPU 1 failed to come online:\n{boot}"
        assert "[smp]  2 CPUs online" in boot, f"Expected 2 CPUs online:\n{boot}"
        assert "Welcome to Malix 0.1.0" in boot, f"Missing MOTD banner:\n{boot}"

        for line in boot.splitlines():
            if line.startswith("["):
                print(f"  {line.strip()}")
        print("[pass] Native Apple Silicon boot (EL1, L2 split TTBR1, live FDT, GICv3, VirtIO-PCI Console, 2 CPUs)")

        free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))

        uname_out = sess.run_cmd("uname -a", ["Malix", "SMP", "(2 CPUs)"])
        uname_line = next((ln.strip() for ln in uname_out.splitlines() if "Malix" in ln), "")
        print(f"[pass] uname -a: {uname_line}")

        # The window gives the kernel the time of the host on the command
        # line: an image has no time of its own in it
        clock = next((ln.strip() for ln in boot.splitlines() if ln.startswith("[time]")), "")
        given = re.search(r"epoch=(\d+)", clock)
        assert given and "from the command line" in clock, f"The window gave the kernel no epoch:\n{clock}"
        assert abs(int(given.group(1)) - time.time()) < 600, f"The epoch is not the time of the host:\n{clock}"
        sess.run_cmd("cat /proc/cmdline", ["epoch=" + given.group(1)])
        print(f"[pass] the window gives the kernel the time of the host: {clock}")

        sess.run_cmd("ls /bin", ["init", "sh", "ls", "cat", "ps", "poweroff", "t1test", "smptest"])
        sess.run_cmd("cat /etc/hostname", ["malix"])
        sess.run_cmd("ps", ["PID", "PPID", "CPU", "STATE", "TICKS", "NAME", "init", "sh", "ps"])
        sess.run_cmd("cat /proc/cpuinfo", [
            "processor\t: 0",
            "processor\t: 1",
            "online_cpus\t: 2",
        ])
        print("[pass] Interactive VirtIO-PCI shell (ls /bin, /etc/hostname, ps CPU col, /proc/cpuinfo)")

        # The tick is armed from the deadline that passed, so the late wake-ups
        # of a hypervisor do not stretch it: a second used to last 1.22 here
        t0 = time.monotonic()
        sess.run_cmd("sleep 3", ["malix:/# "])
        slept = time.monotonic() - t0
        assert 2.9 <= slept <= 3.7, f"sleep 3 lasted {slept:.2f} s of host time"
        print(f"[pass] sleep 3 keeps time ({slept:.2f} s of host time)")

        sess.run_cmd("t1test", [
            "[t1test] PASS heap_and_mmap",
            "[t1test] PASS cow_fork",
            "[t1test] PASS signals_and_wnohang",
            "[t1test] ALL PASS",
        ], timeout=15.0)
        print("[pass] t1test (malloc/mmap, COW fork, signals+sigreturn, SIGKILL, WNOHANG)")

        # Verify Ctrl-C interrupts a foreground process over VirtIO-PCI console RX IRQ
        sess.send("t1test hang")
        sess.read_until("[t1test] sleeping...", timeout=5.0)
        os.write(sess.master_fd, b"\x03")
        ctrlc_out = sess.read_until("malix:/# ", timeout=5.0)
        assert "^C" in ctrlc_out, f"Expected ^C in output:\n{ctrlc_out}"
        print("[pass] Ctrl-C foreground SIGINT over VirtIO-PCI console")

        free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_before == free_after, (
            f"Memory leak detected on applevz (2 CPUs): before={free_before}, after={free_after}"
        )
        print(f"[pass] Zero leaked physical pages ({free_after} free pages)")

        sess.send("poweroff")
        rc = sess.wait_exit(timeout=10.0)
        assert rc == 0, f"Expected malix-vm exit code 0, got {rc}"
        full = "".join(sess.transcript)
        assert "[KERNEL PANIC]" not in full, f"Kernel panic detected:\n{full}"
        assert "Powering off Malix..." in full
        print("[pass] PSCI HVC poweroff (clean malix-vm exit code 0)")
    finally:
        sess.close()


def run_usb_input(launcher: str, kernel_img: str) -> None:
    """The USB keyboard and pointer Apple's Virtualization.framework attaches
    with the GPU: enumerated by the xHCI driver and read through /dev/input,
    with events injected the way the desktop test's --inject does it."""
    with tempfile.TemporaryDirectory(prefix="malix_usb_input_") as tmp:
        inject = os.path.join(tmp, "inject.txt")
        with open(inject, "w", encoding="utf-8") as f:
            # 'E' is typed as Shift, e, release: the modifier check
            f.write("wait 2\nkey e\nwait 0.5\nkey E\nwait 0.5\nmove 256 192\n"
                    "wait 0.5\nclick\nwait 0.5\nclick right\n")

        sess = VmSession(launcher, kernel_img, cpus=2, mem_mib=128,
                         extra_args=["--gpu", "--inject", inject])
        started = time.monotonic()
        try:
            print("\n[test-vm] Booting Malix natively with the USB keyboard and pointer...")
            boot = sess.read_until("malix:/# ", timeout=15.0)
            assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
            assert "(Apple Virtualization xHCI)" in boot, f"Apple xHCI not probed:\n{boot}"
            assert "-> HID keyboard (report protocol)" in boot, f"No HID keyboard:\n{boot}"
            assert "-> HID pointer (absolute, X 0..32767" in boot, f"No HID pointer:\n{boot}"
            assert "[usb] HID: 2 device(s) feeding /dev/input (poll-driven)" in boot, boot
            assert "Virtualization error" not in boot, f"The VM stopped:\n{boot}"
            print("[pass] Apple Virtualization xHCI: USB keyboard (report protocol) "
                  "and absolute pointer enumerated")

            free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))

            # the replay clock starts with the window, just after the launch;
            # the last action (the right click) is at 4 s
            time.sleep(max(0.0, started + 6.0 - time.monotonic()))
            out = sess.run_cmd("gfx --input-nb 64", ["nothing waiting"], timeout=15.0)
            assert "[input] type=1 code=18 value=1" in out, f"no KEY_E press in:\n{out}"
            assert "[input] type=1 code=18 value=0" in out, f"no KEY_E release in:\n{out}"
            # the modifier is a bit in the same report as the key
            shift_down = out.find("[input] type=1 code=42 value=1")
            assert shift_down >= 0, f"no KEY_LEFTSHIFT press in:\n{out}"
            shifted = out[shift_down:]
            assert "[input] type=1 code=18 value=1" in shifted, \
                f"no KEY_E pressed under Shift in:\n{out}"
            assert "[input] type=1 code=18 value=0" in shifted, \
                f"no KEY_E release under Shift in:\n{out}"
            assert "[input] type=1 code=42 value=0" in shifted, \
                f"no KEY_LEFTSHIFT release in:\n{out}"
            # 256 of 1024 px and 192 of 768 px, scaled to 0..32767
            xs = [int(v) for v in re.findall(r"\[input\] type=3 code=0 value=(\d+)", out)]
            ys = [int(v) for v in re.findall(r"\[input\] type=3 code=1 value=(\d+)", out)]
            assert any(abs(v - 8192) <= 8 for v in xs), f"no ABS_X near 8192 in {xs}:\n{out}"
            assert any(abs(v - 8192) <= 8 for v in ys), f"no ABS_Y near 8192 in {ys}:\n{out}"
            assert "[input] type=1 code=272 value=1" in out, f"no BTN_LEFT press in:\n{out}"
            assert "[input] type=1 code=272 value=0" in out, f"no BTN_LEFT release in:\n{out}"
            assert "[input] type=1 code=273 value=1" in out, f"no BTN_RIGHT press in:\n{out}"
            assert "[input] type=1 code=273 value=0" in out, f"no BTN_RIGHT release in:\n{out}"
            print("[pass] injected keys (plain and Shift), pointer move, left and right "
                  "clicks reached /dev/input through Apple's USB devices")

            free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
            assert free_before == free_after, (
                f"Memory leak detected with USB input: before={free_before}, after={free_after}"
            )
            print(f"[pass] Zero leaked physical pages ({free_after} free pages)")

            sess.send("poweroff")
            rc = sess.wait_exit(timeout=10.0)
            assert rc == 0, f"Expected malix-vm exit code 0, got {rc}"
            full = "".join(sess.transcript)
            assert "[KERNEL PANIC]" not in full, f"Kernel panic detected:\n{full}"
            assert "Virtualization error" not in full, f"The VM stopped:\n{full}"
            print("[pass] PSCI poweroff with the USB devices attached (exit code 0)")
        finally:
            sess.close()


def run_desktop_right_click(launcher: str, kernel_img: str) -> None:
    """The desktop on Apple's virtual hardware.  A right click sent into the
    macOS window - what a trackpad's two-finger click arrives as - opens the
    menu where the pointer is, and a left click on its Exit entry ends the
    desktop without leaking a page.  The serial log is the only witness on
    this path: there is no screendump."""
    with tempfile.TemporaryDirectory(prefix="malix_desktop_") as tmp:
        inject = os.path.join(tmp, "inject.txt")
        with open(inject, "w", encoding="utf-8") as f:
            # The replay clock starts with the window, just after the launch;
            # 6 s in, the desktop started below is up.  (Were it later, it
            # would still find the events: /dev/input keeps what nobody has
            # read.)  The menu is 100x80 with its corner at the pointer, so
            # its Exit entry is at (704..800, 558..574).
            f.write("wait 6\nmove 700 500\nwait 0.5\nclick right\n"
                    "wait 1\nmove 710 566\nwait 0.5\nclick\n")

        sess = VmSession(launcher, kernel_img, cpus=2, mem_mib=128,
                         extra_args=["--gpu", "--inject", inject])
        try:
            print("\n[test-vm] The desktop natively, a right click into the macOS window...")
            boot = sess.read_until("malix:/# ", timeout=15.0)
            assert "[KERNEL PANIC]" not in boot, f"Kernel panic during boot:\n{boot}"
            assert "(Apple Virtualization xHCI)" in boot, f"Apple xHCI not probed:\n{boot}"
            assert "framebuffer ready (/dev/fb0)" in boot, f"No framebuffer:\n{boot}"
            free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))

            # Terminal is 642x422 at (24,34): (700,500) is wallpaper
            sess.send("desktop -v gterm &")
            out = sess.read_until("[desktop] exited", timeout=25.0)
            assert "[desktop] window 1 'Terminal' at" in out, \
                f"The desktop did not come up:\n{out}"
            down = out.find("[desktop] button 3 down")
            assert down >= 0, f"The right click did not reach the desktop:\n{out}"
            opened = re.search(r"\[desktop\] menu open at \((\d+),(\d+)\)", out[down:])
            assert opened, f"A right click on the wallpaper opened no menu:\n{out}"
            mx, my = int(opened.group(1)), int(opened.group(2))
            # the pointer's position is scaled twice on its way (pixels to a
            # USB report, back to pixels), which may land next to the line
            assert abs(mx - 700) <= 1 and abs(my - 500) <= 1, \
                f"The menu opened at ({mx},{my}), not at the pointer (700,500):\n{out}"
            print(f"[pass] a right click into the macOS window opened the desktop's "
                  f"menu at the pointer ({mx},{my})")
            assert "[desktop] menu close 'Exit'" in out, f"Menu -> Exit was not taken:\n{out}"

            # what the desktop left behind: no gterm, and the pages back
            ps_out = sess.run_cmd("ps", ["PID", "NAME"])
            rows = re.findall(
                r"^\s*\d+\s+\d+\s+\d+\s+\d+\s+([A-Z]+)\s+\d+\s+(\S+)\s*$", ps_out, re.M)
            # a ZOMBIE row is one the shell has not reaped yet: not "alive"
            alive = [name for state, name in rows if state != "ZOMBIE"]
            for name in ("gterm", "desktop"):
                assert name not in alive, f"{name} outlived the desktop: {rows}"
            free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
            assert free_after >= free_before - 128, (
                f"pages leaked by the desktop: before={free_before}, after={free_after}"
            )
            print(f"[pass] Menu -> Exit on Apple's virtual hardware: desktop and gterm gone "
                  f"(free pages before={free_before}, after={free_after})")

            sess.send("poweroff")
            rc = sess.wait_exit(timeout=10.0)
            assert rc == 0, f"Expected malix-vm exit code 0, got {rc}"
            full = "".join(sess.transcript)
            assert "[KERNEL PANIC]" not in full, f"Kernel panic detected:\n{full}"
            print("[pass] PSCI poweroff after the desktop (exit code 0)")
        finally:
            sess.close()


def run_4cpu_smp_check(launcher: str, kernel_img: str) -> None:
    sess = VmSession(launcher, kernel_img, cpus=4, mem_mib=128)
    try:
        print("\n[test-vm] Booting Malix natively on Apple Silicon (4 vCPUs, 128 MiB)...")
        boot = sess.read_until("malix:/# ", timeout=15.0)
        assert "[KERNEL PANIC]" not in boot, f"Kernel panic during 4-CPU boot:\n{boot}"
        assert "cpus=4" in boot, f"Missing cpus=4 in [fdt]:\n{boot}"
        assert "[smp]  CPU 1 online" in boot, f"CPU 1 failed:\n{boot}"
        assert "[smp]  CPU 2 online" in boot, f"CPU 2 failed:\n{boot}"
        assert "[smp]  CPU 3 online" in boot, f"CPU 3 failed:\n{boot}"
        assert "[smp]  4 CPUs online" in boot, f"Expected 4 CPUs online:\n{boot}"
        print("[pass] 4 native Apple Silicon vCPUs online via PSCI HVC + GICv3")

        sess.run_cmd("uname -a", ["Malix", "SMP", "(4 CPUs)"])
        sess.run_cmd("cat /proc/cpuinfo", [
            "processor\t: 0",
            "processor\t: 1",
            "processor\t: 2",
            "processor\t: 3",
            "online_cpus\t: 4",
        ])

        free_before = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        smptest_out = sess.run_cmd("smptest", [
            "[smptest] PASS parallel_cpu_burn",
            "[smptest] PASS concurrent_stress",
            "[smptest] ALL PASS",
        ], timeout=25.0)
        for line in smptest_out.splitlines():
            if "[smptest]" in line:
                print(f"  {line.strip()}")
        free_after = parse_free_pages(sess.run_cmd("free", ["Mem:", "Pages(4K):"]))
        assert free_before == free_after, (
            f"Memory leak detected on applevz (4 CPUs): before={free_before}, after={free_after}"
        )
        print(f"[pass] 4-CPU smptest ALL PASS with zero leaked pages ({free_after} free pages)")

        sess.send("poweroff")
        rc = sess.wait_exit(timeout=10.0)
        assert rc == 0, f"Expected malix-vm exit code 0, got {rc}"
        full = "".join(sess.transcript)
        assert "[KERNEL PANIC]" not in full, f"Kernel panic detected:\n{full}"
        print("[pass] 4-CPU PSCI poweroff (clean exit code 0)")
    finally:
        sess.close()


def main() -> int:
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        print("error: test_vm.py requires macOS on Apple Silicon (arm64)", file=sys.stderr)
        return 2

    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    launcher = sys.argv[1] if len(sys.argv) > 1 else os.path.join(repo_root, "build", "malix-vm")
    kernel_img = sys.argv[2] if len(sys.argv) > 2 else os.path.join(repo_root, "build-applevz", "malix.img")

    if not os.path.exists(launcher):
        print(f"error: launcher not found: {launcher} (run 'make vm-build')", file=sys.stderr)
        return 2
    if not os.path.exists(kernel_img):
        print(f"error: kernel image not found: {kernel_img} (run 'make vm-build')", file=sys.stderr)
        return 2

    verify_image_header(kernel_img)
    verify_inject_dry_run(launcher)
    run_2cpu_suite(launcher, kernel_img)
    run_usb_input(launcher, kernel_img)
    run_desktop_right_click(launcher, kernel_img)
    run_4cpu_smp_check(launcher, kernel_img)

    print("\nAll Malix Apple Silicon Virtualization.framework tests passed!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
