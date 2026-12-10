#!/usr/bin/env python3
"""A datagram nobody reads, from an address the guest has to find first.

The receive path answers a UDP datagram to a port nothing is bound to with
ICMP port unreachable, and a TCP segment to a closed port with a reset.
The answer goes to the sender, or to the gateway when the sender is on
another network, and for that the guest needs its Ethernet address.  A
frame the guest receives is dealt with under the network lock with the
interrupts masked, so an answer made there cannot wait for an ARP reply:
it would poll the queue of frames under the lock it holds, for a clock
that stands still.  That was a hang at boot on the native VM, where the
NAT gateway's mDNS packets arrive while the lease is asked for.

Here the other end of the guest's network is a socket, and this script is
it.  It sends one datagram of that kind, to a port nothing is bound to and
from a host on another network, expects the guest to ask for the
gateway's address and to go on running, then answers the question and
expects the next such datagram to be answered.
    python3 test_net_unbound.py <build/malix.elf>"""

import os
import pty
import select
import socket
import struct
import subprocess
import sys
import time
import tty

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402

GUEST_MAC = bytes.fromhex("525400123456")
GUEST_IP = bytes([10, 0, 2, 15])
GATEWAY_IP = bytes([10, 0, 2, 2])
GATEWAY_MAC = bytes.fromhex("0a0002020202")
SENDER_IP = bytes([192, 168, 64, 1])
SENDER_MAC = bytes.fromhex("0a0002010101")
PORT = 18089


def checksum(data):
    if len(data) % 2:
        data += b"\0"
    total = 0
    for i in range(0, len(data), 2):
        total += (data[i] << 8) | data[i + 1]
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


def stray_datagram():
    """A datagram to the guest's own address, to a port nothing is bound
    to, as mDNS packets come to a host that answers them by name: from a
    sender on another network, so the answer goes by the gateway"""
    payload = b"\x000\x01\x00\x00\x00\x00\x00\x00\x00\x00\x07malix\x05local\x00\x00\x01\x00\x01"
    udp = struct.pack(">HHHH", 5353, 5353, 8 + len(payload), 0) + payload
    ip = struct.pack(">BBHHHBBH", 0x45, 0, 20 + len(udp), 0x1234, 0, 64, 17, 0)
    ip = ip[:10] + struct.pack(">H", checksum(ip + SENDER_IP + GUEST_IP)) + SENDER_IP + GUEST_IP
    return GUEST_MAC + SENDER_MAC + b"\x08\x00" + ip + udp


def arp_reply():
    """The gateway says where it is"""
    arp = struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2)
    arp += GATEWAY_MAC + GATEWAY_IP + GUEST_MAC + GUEST_IP
    return GUEST_MAC + GATEWAY_MAC + b"\x08\x06" + arp


def describe(frame):
    if len(frame) < 14:
        return "short frame of %d bytes" % len(frame)
    etype = frame[12:14]
    body = frame[14:]
    if etype == b"\x08\x06" and len(body) >= 28:
        oper, spa, tpa = struct.unpack(">H", body[6:8])[0], body[14:18], body[24:28]
        return "ARP %s %s for %s" % ("request" if oper == 1 else "reply", ".".join(map(str, spa)),
                                     ".".join(map(str, tpa)))
    if etype == b"\x08\x00" and len(body) >= 20:
        proto, src, dst = body[9], body[12:16], body[16:20]
        text = "IPv4 %s to %s, protocol %d" % (".".join(map(str, src)), ".".join(map(str, dst)), proto)
        if proto == 1 and len(body) >= 24:
            text += ", ICMP type %d code %d" % (body[20], body[21])
        return text
    return "Ethernet frame of %d bytes, type %s" % (len(frame), etype.hex())


class Wire:
    """The guest's end of a QEMU socket network device: a TCP stream of
    frames, each with its length in four bytes before it"""

    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.sock.settimeout(0.2)
        self.buffer = b""

    def send(self, frame):
        self.sock.sendall(struct.pack(">I", len(frame)) + frame)

    def heard(self, seconds):
        """The frames of the next seconds, in their order"""
        frames = []
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if len(self.buffer) >= 4:
                size = struct.unpack(">I", self.buffer[:4])[0]
                if len(self.buffer) >= 4 + size:
                    frames.append(self.buffer[4:4 + size])
                    self.buffer = self.buffer[4 + size:]
                    continue
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                continue
            if not chunk:
                break
            self.buffer += chunk
        return frames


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
        "-nographic",
        "-monitor", "none",
        *qemu_hang.gdb_args(gdb_port),
        "-netdev", f"socket,id=net0,listen=127.0.0.1:{PORT}",
        "-device", "virtio-net-device,netdev=net0",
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

    wire = None
    try:
        print("[test-net-unbound] Booting Malix with virtio-net on a socket...")
        boot = read_until("malix:/# ", timeout=15.0)
        assert "[net]  virtio-net ready" in boot, boot
        assert "[net]  IPv4 stack initialized" in boot, boot
        wire = Wire(PORT)
        print("[pass] virtio-net + IPv4 stack initialized")

        # 1. A datagram from a host on another network: nobody in the guest
        #    reads port 5353.  The guest has never talked to its gateway,
        #    and asks for its address now instead of waiting.
        wire.send(stray_datagram())
        frames = wire.heard(2.0)
        print("   the guest said: " + "; ".join(describe(f) for f in frames))
        assert any(
            len(f) >= 42 and f[12:14] == b"\x08\x06" and f[14 + 6:14 + 8] == b"\x00\x01"
            and f[14 + 24:14 + 28] == GATEWAY_IP
            for f in frames
        ), [describe(f) for f in frames]
        print("[pass] a datagram nobody reads: the gateway's address is asked for")

        # 2. The guest goes on: the answer cost no wait
        send("ls /etc/motd")
        alive = read_until("malix:/# ", timeout=8.0)
        assert "/etc/motd" in alive, alive
        print("[pass] the guest goes on after it")

        # 3. The gateway answers; the next such datagram is answered in turn,
        #    through the gateway
        wire.send(arp_reply())
        time.sleep(0.3)
        wire.heard(0.5)
        wire.send(stray_datagram())
        frames = wire.heard(3.0)
        print("   the guest said: " + "; ".join(describe(f) for f in frames))
        unreachable = [
            f for f in frames
            if len(f) >= 42 and f[12:14] == b"\x08\x00" and f[14 + 9] == 1 and f[14 + 20] == 3
            and f[14 + 12:14 + 16] == GUEST_IP and f[14 + 16:14 + 20] == SENDER_IP
        ]
        assert unreachable, [describe(f) for f in frames]
        assert unreachable[0][:6] == GATEWAY_MAC, unreachable[0][:6].hex()
        print("[pass] the address known, the datagram is answered: ICMP unreachable, through the gateway")

        send("poweroff")
        try:
            proc.wait(timeout=10.0)
        except subprocess.TimeoutExpired:
            raise RuntimeError(qemu_hang.format_timeout(
                "QEMU did not exit after poweroff",
                gdb_port, kernel_path=kernel_elf, proc=proc,
            ))
        assert proc.returncode == 0
        print("[pass] clean PSCI poweroff")
        print("\nAll tests of an unanswered datagram passed!")
        return 0
    finally:
        if wire is not None:
            wire.sock.close()
        if proc.poll() is None:
            proc.kill()
        os.close(master_fd)


if __name__ == "__main__":
    sys.exit(main())
