#!/usr/bin/env python3
"""End-to-end Apple Silicon VirtIO-PCI (--disk, --net, --gpu) test for Malix."""

import os
import platform
import pty
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time
import tty


DOCKER_IMAGE = "malix-dev"


class FullVmSession:
    def __init__(
        self,
        launcher: str,
        kernel_img: str,
        disk_img: str,
        cpus: int = 2,
        mem_mib: int = 128,
    ) -> None:
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        cmd = [
            launcher,
            "--kernel", kernel_img,
            "--cpus", str(cpus),
            "--mem", str(mem_mib),
            "--disk", disk_img,
            "--net",
            "--gpu",
        ]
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
        raise RuntimeError(
            f"Timed out waiting for {marker!r}.\n--- Captured ---\n{buf}\n"
            f"--- Full transcript ---\n{''.join(self.transcript)}"
        )

    def send(self, line: str) -> None:
        os.write(self.master_fd, (line + "\n").encode("utf-8"))

    def run_cmd(
        self,
        cmd: str,
        expect: list[str],
        prompt: str = "malix:/# ",
        timeout: float = 20.0,
    ) -> str:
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


def parse_ls_size(ls_output: str, filename: str) -> int:
    m = re.search(rf"-\s+(\d+)\s+{re.escape(filename)}\b", ls_output)
    if not m:
        raise AssertionError(f"Could not find file {filename!r} in ls output:\n{ls_output}")
    return int(m.group(1))


def create_ext2_disk(disk_path: str) -> None:
    subprocess.run(
        ["dd", "if=/dev/zero", f"of={disk_path}", "bs=1M", "count=16", "status=none"],
        check=True,
    )
    disk_dir = os.path.dirname(os.path.abspath(disk_path))
    disk_name = os.path.basename(disk_path)
    # Stage unmodified Debian bash/dash + glibc onto the disk so the native
    # Apple Silicon run also exercises dynamically linked ELF (PT_INTERP).
    stage = os.path.join(disk_dir, "malix_dyn_stage")
    shutil.rmtree(stage, ignore_errors=True)
    os.makedirs(os.path.join(stage, "bin"))
    os.makedirs(os.path.join(stage, "lib/aarch64-linux-gnu"))
    docker_stage = subprocess.run(
        [
            "docker", "run", "--rm",
            "-v", f"{stage}:/stage",
            DOCKER_IMAGE,
            "sh", "-c",
            "cp /bin/bash /bin/dash /bin/busybox /stage/bin/ && "
            "cp /lib/aarch64-linux-gnu/libc.so.6 /lib/aarch64-linux-gnu/libm.so.6 "
            "/stage/lib/aarch64-linux-gnu/ && "
            "cp /lib/aarch64-linux-gnu/libtinfo.so.6.5 /stage/lib/aarch64-linux-gnu/libtinfo.so.6 && "
            "printf '#!/disk/bin/bash\\necho script-shebang-ok\\n' > /stage/t1.sh && "
            "chmod 755 /stage/t1.sh",
        ],
        capture_output=True, text=True,
    )
    assert docker_stage.returncode == 0, docker_stage.stderr
    if shutil.which("mke2fs"):
        subprocess.run(
            ["mke2fs", "-t", "ext2", "-b", "4096", "-d", stage, "-F", "-q", disk_path],
            check=True,
        )
    else:
        subprocess.run(
            [
                "docker", "run", "--rm",
                "-v", f"{disk_dir}:/work",
                "-v", f"{stage}:/stage",
                DOCKER_IMAGE,
                "mke2fs", "-t", "ext2", "-b", "4096", "-d", "/stage",
                "-F", "-q", f"/work/{disk_name}",
            ],
            check=True,
        )


def run_e2fsck(disk_path: str, label: str) -> None:
    disk_dir = os.path.dirname(os.path.abspath(disk_path))
    disk_name = os.path.basename(disk_path)
    if shutil.which("e2fsck"):
        res = subprocess.run(["e2fsck", "-fn", disk_path], capture_output=True, text=True)
    else:
        res = subprocess.run(
            [
                "docker", "run", "--rm",
                "-v", f"{disk_dir}:/work",
                DOCKER_IMAGE,
                "e2fsck", "-fn", f"/work/{disk_name}",
            ],
            capture_output=True,
            text=True,
        )
    if res.stdout:
        print(res.stdout.rstrip())
    if res.stderr:
        print(res.stderr.rstrip(), file=sys.stderr)
    assert res.returncode == 0, f"e2fsck ({label}) failed with exit code {res.returncode}"
    print(f"[pass] e2fsck -fn clean ({label})")


def verify_cli_flags(launcher: str) -> None:
    res = subprocess.run([launcher, "--gui", "--help"], capture_output=True, text=True, check=True)
    assert "--gpu" in res.stdout and "--gui" in res.stdout, res.stdout
    assert "--disk" in res.stdout and "--net" in res.stdout, res.stdout
    print("[pass] malix-vm --gui --help verified (--disk, --net, --gpu, --gui flags present)")


def main() -> int:
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        print("error: test_vm_full.py requires macOS on Apple Silicon (arm64)", file=sys.stderr)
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

    verify_cli_flags(launcher)

    tmpdir = tempfile.mkdtemp(prefix="malix_vm_full_")
    disk_img = os.path.join(tmpdir, "disk.img")
    try:
        print(f"[test-vm-full] Creating fresh 16 MiB ext2 disk image: {disk_img}")
        create_ext2_disk(disk_img)

        # --- BOOT 1: PCI discovery, ext2 R/W + indirect blocks + exec, GPU /bin/gfx, Net DHCP + ping ---
        print("[test-vm-full] Boot 1: Apple Silicon (2 vCPUs, 128 MiB, --disk --net --gpu)...")
        sess1 = FullVmSession(launcher, kernel_img, disk_img, cpus=2, mem_mib=128)
        try:
            boot1 = sess1.read_until("malix:/# ", timeout=20.0)
            assert "[KERNEL PANIC]" not in boot1, f"Kernel panic during Boot 1:\n{boot1}"
            assert "did=0x1041 dev=1" in boot1, f"Missing virtio-net PCI device:\n{boot1}"
            assert "did=0x1042 dev=2" in boot1, f"Missing virtio-blk PCI device:\n{boot1}"
            assert "did=0x1050 dev=16" in boot1, f"Missing virtio-gpu PCI device:\n{boot1}"
            assert "[virtio] discovered " in boot1 and "PCI device(s)" in boot1, boot1
            assert "[virtio-blk] ready:" in boot1, boot1
            assert "[ext2] mounted /disk" in boot1, boot1
            assert "[net]  virtio-net ready" in boot1, boot1
            # The launcher offers a 1024x768 scanout; the guest kernel still
            # caps its own framebuffer at 640x480 (kernel/drivers/virtio_gpu.c).
            # Tighten this to exactly (1024, 768) once that cap is lifted.
            gpu_m = re.search(
                r"\[gpu\]  virtio-gpu (\d+)x(\d+)x32 BGRA framebuffer ready \(/dev/fb0\)",
                boot1,
            )
            assert gpu_m is not None, f"Missing virtio-gpu framebuffer line:\n{boot1}"
            gpu_res = (int(gpu_m.group(1)), int(gpu_m.group(2)))
            assert gpu_res in ((1024, 768), (640, 480)), (
                f"Unexpected guest framebuffer {gpu_res[0]}x{gpu_res[1]}:\n{boot1}"
            )
            assert "[smp]  2 CPUs online" in boot1, boot1

            for ln in boot1.splitlines():
                if ln.startswith("["):
                    print(f"  {ln.strip()}")

            dhcp_m = re.search(
                r"\[net\]\s+DHCP lease (\d+\.\d+\.\d+\.\d+)/(\d+\.\d+\.\d+\.\d+) gw (\d+\.\d+\.\d+\.\d+)",
                boot1,
            )
            assert dhcp_m is not None, f"Expected DHCP lease on Apple VZ NAT:\n{boot1}"
            guest_ip, netmask, gw_ip = dhcp_m.group(1), dhcp_m.group(2), dhcp_m.group(3)
            print(f"[pass] Boot 1: VirtIO-PCI blk + net (DHCP {guest_ip}/{netmask} gw {gw_ip}) + gpu ({gpu_res[0]}x{gpu_res[1]})")

            free_b1_before = parse_free_pages(sess1.run_cmd("free", ["Mem:", "Pages(4K):"]))

            # 1. ext2 writes, dirs, O_TRUNC, >64 KiB indirect-block file, ELF exec from /disk
            sess1.run_cmd("ls /disk", ["lost+found/"])
            sess1.run_cmd("mkdir /disk/notes", [])
            sess1.run_cmd("echo apple_silicon_ext2 > /disk/notes/hi.txt", [])
            sess1.run_cmd("echo persisted_line2 >> /disk/notes/hi.txt", [])
            sess1.run_cmd("cat /disk/notes/hi.txt", ["apple_silicon_ext2", "persisted_line2"])
            sess1.run_cmd("cat /bin/sh > /disk/sh_copy", [], timeout=20.0)
            sess1.run_cmd(
                "cat /bin/sh /bin/sh /bin/vi /bin/t1test /bin/ls /bin/ps > /disk/big.bin",
                [],
                timeout=30.0,
            )
            ls_b1 = sess1.run_cmd("ls /disk", ["notes/", "sh_copy", "big.bin", "lost+found/"])
            sh_size = parse_ls_size(ls_b1, "sh_copy")
            big_size = parse_ls_size(ls_b1, "big.bin")
            assert big_size > 65536, f"Expected /disk/big.bin > 64 KiB, got {big_size}"

            sess1.run_cmd("/disk/sh_copy", [])

            # 1b. unmodified Debian bash + dash (dynamic, PT_INTERP -> ld.so)
            sess1.run_cmd(
                "/disk/bin/bash -c 'echo \"vmfull-bash-$BASH_VERSION\"; echo $((3*7))'",
                ["vmfull-bash-5.", "21"],
                timeout=40.0,
            )
            print("[pass] Boot 1: unmodified Debian bash (glibc 2.41) via PT_INTERP")
            sess1.run_cmd(
                "/disk/bin/dash -c 'echo dash-on-applevz'",
                ["dash-on-applevz"],
                timeout=40.0,
            )
            sess1.run_cmd("/disk/t1.sh", ["script-shebang-ok"], timeout=40.0)
            print("[pass] Boot 1: dash + kernel shebang re-exec")
            sess1.run_cmd("echo exec_on_applevz_ext2_ok", ["exec_on_applevz_ext2_ok"])
            sess1.run_cmd("exit", [])
            print(f"[pass] Boot 1: ext2 R/W, /disk/big.bin ({big_size} B indirect blocks), ELF exec (/disk/sh_copy {sh_size} B)")

            # 2. VirtIO-GPU PCI: /bin/gfx renders desktop + 3D raycaster to /dev/fb0
            # at the framebuffer size the guest kernel negotiated (see the [gpu]
            # check above: 640x480 today, 1024x768 once the kernel cap is lifted).
            gfx_out = sess1.run_cmd("gfx", [], timeout=15.0)
            gfx_m = re.search(
                r"\[gfx\] rendered (\d+)x(\d+)x32 desktop \+ 3D raycaster to /dev/fb0",
                gfx_out,
            )
            assert gfx_m is not None, f"Missing [gfx] rendered line:\n{gfx_out}"
            gfx_res = (int(gfx_m.group(1)), int(gfx_m.group(2)))
            assert gfx_res == gpu_res, (
                f"[gfx] rendered {gfx_res[0]}x{gfx_res[1]}, framebuffer is "
                f"{gpu_res[0]}x{gpu_res[1]}"
            )
            print(f"[pass] Boot 1: VirtIO-GPU PCI /bin/gfx rendered {gfx_res[0]}x{gfx_res[1]}x32 frame cleanly")

            # 3. VirtIO-Net PCI: ICMP ping macOS NAT gateway
            sess1.run_cmd(
                f"ping {gw_ip} 2",
                [f"40 bytes from {gw_ip}: icmp_seq=1", "2 transmitted, 2 received"],
                timeout=15.0,
            )
            print(f"[pass] Boot 1: VirtIO-Net PCI ICMP ping {gw_ip} (2/2 received)")

            free_b1_after = parse_free_pages(sess1.run_cmd("free", ["Mem:", "Pages(4K):"]))
            assert free_b1_before == free_b1_after, (
                f"Boot 1 page leak: before={free_b1_before}, after={free_b1_after}"
            )
            print(f"[pass] Boot 1: zero leaked pages ({free_b1_after} free pages)")

            sess1.send("poweroff")
            rc1 = sess1.wait_exit(timeout=10.0)
            assert rc1 == 0, f"Boot 1 poweroff exit code {rc1}"
            print("[pass] Boot 1: clean PSCI poweroff (exit code 0)")
        finally:
            sess1.close()

        run_e2fsck(disk_img, "after Boot 1 with live files/dirs/indirect blocks")

        # --- BOOT 2: Reboot with same --disk image, verify persistence & cleanup ---
        print("\n[test-vm-full] Boot 2: verifying ext2 persistence across reboot on Apple Silicon...")
        sess2 = FullVmSession(launcher, kernel_img, disk_img, cpus=2, mem_mib=128)
        try:
            boot2 = sess2.read_until("malix:/# ", timeout=20.0)
            assert "[KERNEL PANIC]" not in boot2, f"Kernel panic during Boot 2:\n{boot2}"
            assert "[ext2] mounted /disk" in boot2, boot2

            free_b2_before = parse_free_pages(sess2.run_cmd("free", ["Mem:", "Pages(4K):"]))

            sess2.run_cmd("cat /disk/notes/hi.txt", ["apple_silicon_ext2", "persisted_line2"])
            ls_b2 = sess2.run_cmd("ls /disk", ["notes/", "sh_copy", "big.bin"])
            assert parse_ls_size(ls_b2, "sh_copy") == sh_size, "sh_copy size mismatch after reboot"
            assert parse_ls_size(ls_b2, "big.bin") == big_size, "big.bin size mismatch after reboot"

            sess2.run_cmd("/disk/sh_copy", [])
            sess2.run_cmd("echo persisted_exec_ok", ["persisted_exec_ok"])
            sess2.run_cmd("exit", [])
            print("[pass] Boot 2: files, indirect-block big.bin, and ELF binary persisted intact")

            sess2.run_cmd("rm /disk/notes", ["cannot remove"])
            sess2.run_cmd("rm /disk/notes/hi.txt", [])
            sess2.run_cmd("rm /disk/notes", [])
            sess2.run_cmd("rm /disk/sh_copy", [])
            sess2.run_cmd("rm /disk/big.bin", [])

            ls_clean = sess2.run_cmd("ls /disk", ["lost+found/"])
            for gone in ("notes", "sh_copy", "big.bin"):
                assert gone not in ls_clean, f"Expected {gone!r} removed:\n{ls_clean}"
            print("[pass] Boot 2: cleanup verified")

            free_b2_after = parse_free_pages(sess2.run_cmd("free", ["Mem:", "Pages(4K):"]))
            assert free_b2_before == free_b2_after, (
                f"Boot 2 page leak: before={free_b2_before}, after={free_b2_after}"
            )
            print(f"[pass] Boot 2: zero leaked pages ({free_b2_after} free pages)")

            sess2.send("poweroff")
            rc2 = sess2.wait_exit(timeout=10.0)
            assert rc2 == 0, f"Boot 2 poweroff exit code {rc2}"
            print("[pass] Boot 2: clean PSCI poweroff (exit code 0)")
        finally:
            sess2.close()

        run_e2fsck(disk_img, "after Boot 2 cleanup")
        print("\nAll Malix Apple Silicon VirtIO-PCI full tests passed!")
        return 0
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
