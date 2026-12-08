#!/usr/bin/env python3
"""The network stack on two CPUs: traffic both ways at once, and what crosses
comes through whole.

The driver's transmit and receive are reached from the interrupt handler of
CPU 0 and from threads on any other CPU.  This suite boots with two CPUs and
a network and runs netstress against a partner on the host:

  1. an echo at full speed, two downloads and a push, all at once: the
     host sends what the guest's window takes and the guest sends it back
     while the host's segments keep arriving, each answered from the
     handler of CPU 0; the host sends 4 MiB as fast as the guest's window
     lets it, to a reader at full speed, and 2 MiB to one that pauses every
     64 reads; and the guest pushes 8 MiB to the host, a byte where each
     byte belongs;
  2. numbered records over UDP, four at a time, each one datagram that
     must come back as one datagram, the same; a record that comes twice or
     broken can only be the receive queue taken by two CPUs at once, and
     one that comes cut, or two in one, is a socket that is not keeping
     datagrams whole;
  3. four processes sending on one socket at once, a round at a time: every
     record must come once, and whole, which takes the numbers of the
     socket's segments to be handed out by one CPU at a time;
  4. four processes connecting at once, round after round: each must get a
     port of its own, and its line echoed back;

and then all of it again on four CPUs.

The echo asks for no care: the host sends as much as the guest's window
takes and every byte must come back as it went, in the order it went.
The downloads go as fast as the guest's window allows, and the window is
the room the socket has: before it was, a download of 2 MiB left 8192
bytes of itself in the guest and the stream ended as if nothing were
missing.  Before the guest kept what it sent until it was acknowledged,
the echo was in lock step, a burst going when the last one came back, for
a piece lost on the way was lost for good.  The records over UDP go no
further than the guest's word that they were taken: a datagram is not
sent again.

    python3 scripts/test_net_stress.py <build/malix.elf> [--seconds 6]
           [--records 2000] [--procs 4] [--fanout-records 100] [--rounds 150]
           [--timeout 60] [--diagnose]
"""

import argparse
import os
import pty
import random
import re
import select
import socket
import struct
import subprocess
import sys
import threading
import time
import tty
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_hang  # noqa: E402

# The record netstress parses (user/bin/netstress.c): the magic, the number,
# the length of the payload, two bytes of nothing, and the payload's sum
REC_MAGIC = 0x53545231
REC_HDR = struct.Struct("<IIHHI")
SEQ_END = 0xFFFFFFFF

# A record of the fanout: the magic, who sends, its number, the length of
# the payload, the payload's sum.  One write, so one segment of the socket
# (a write of a socket is a segment of its own up to 1400 bytes), so that
# what several processes send at once interleaves by the record, never in one.
FAN_MAGIC = 0x314E4146
FAN_HDR = struct.Struct("<IIIII")
FAN_RECORD = 256

# The guest sends the echo back in pieces of this many bytes: a page, what
# one read of a socket brings.
PIECE = 4096


class Failure(Exception):
    """A phase did not hold."""


def check(cond, message):
    if not cond:
        raise Failure(message)


def take(pattern, pos, n):
    """n bytes of the pattern from pos, on past its end: the new position
    comes with them."""
    end = pos + n
    if end <= len(pattern):
        return pattern[pos:end], end % len(pattern)
    return pattern[pos:] + pattern[: end - len(pattern)], end - len(pattern)


class Partner:
    """The host's end of the exchange.  The guest connects to `host`: under
    QEMU's user network that is the gateway, and on the native machine the
    gateway of its NAT, where the servers listen on every address."""

    ECHO_SEND = 64 * 1024  # what the host puts on the echo's connection at a time
    PUSH_BYTES = 8 << 20  # what the guest pushes at the host
    DRAIN_BYTES = 4 << 20  # what a download to a reader at full speed holds
    DRAIN_SLOW_BYTES = 2 << 20  # and one to a reader that pauses
    DRAIN_PAUSE = 10  # for how many ms, every 64 reads

    def __init__(self, host, listen_on="127.0.0.1", pace=1.0, timeout=60.0):
        self.host = host
        self.listen_on = listen_on
        self.pace = pace  # what the sleeps are multiplied by: 1 under emulation
        self.timeout = timeout
        self.errors = []
        self.sent = {}

    def _listen(self, kind=socket.SOCK_STREAM):
        srv = socket.socket(socket.AF_INET, kind)
        srv.bind((self.listen_on, 0))
        if kind == socket.SOCK_STREAM:
            srv.listen(4)
        srv.settimeout(self.timeout)
        return srv

    def open(self):
        """The servers, before the guest is told to connect."""
        self.echo_srv = self._listen()
        self.drain_srv = self._listen()
        self.drain_slow_srv = self._listen()
        self.push_srv = self._listen()
        self.udp_srv = self._listen(socket.SOCK_DGRAM)
        self.echo_port = self.echo_srv.getsockname()[1]
        self.drain_port = self.drain_srv.getsockname()[1]
        self.drain_slow_port = self.drain_slow_srv.getsockname()[1]
        self.push_port = self.push_srv.getsockname()[1]
        self.udp_port = self.udp_srv.getsockname()[1]
        self.fanout_srv = self._listen()
        self.clients_srv = self._listen()
        self.fanout_port = self.fanout_srv.getsockname()[1]
        self.clients_port = self.clients_srv.getsockname()[1]

    def close_tcp(self):
        """The exchange's connections and servers: what a thread may be
        waiting on."""
        for name in ("echo_conn", "drain_conn", "drain_slow_conn", "push_conn", "fanout_conn",
                     "echo_srv", "drain_srv", "drain_slow_srv", "push_srv", "fanout_srv",
                     "clients_srv"):
            s = getattr(self, name, None)
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass

    def close(self):
        self.close_tcp()
        for name in ("echo_srv", "drain_srv", "drain_slow_srv", "push_srv", "udp_srv",
                     "fanout_srv", "clients_srv"):
            s = getattr(self, name, None)
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass

    def tcp_both_ways(self, seconds):
        """The echo in lock step for `seconds`, and two downloads, each going
        until the guest has read it whole.  Returns what went to the guest."""
        self.stop = threading.Event()
        self.sent = {}
        threads = [
            threading.Thread(target=self._drain, args=("drain_srv", self.DRAIN_BYTES, "drain"),
                             daemon=True),
            threading.Thread(target=self._drain,
                             args=("drain_slow_srv", self.DRAIN_SLOW_BYTES, "drain_slow"),
                             daemon=True),
            threading.Thread(target=self._echo, args=(seconds,), daemon=True),
            threading.Thread(target=self._push, daemon=True),
        ]
        for t in threads:
            t.start()
        deadline = time.monotonic() + seconds + self.timeout
        for t in threads:
            t.join(timeout=max(0.0, deadline - time.monotonic()))
        if any(t.is_alive() for t in threads):
            self.stop.set()
            self.close_tcp()
            for t in threads:
                t.join(timeout=5.0)
            why = str(self.errors[0]) if self.errors else "the echo or a download is still waiting"
            raise Failure(f"the exchange did not end in time: {why}")
        if self.errors:
            raise self.errors[0]
        return dict(self.sent)

    def _echo(self, seconds):
        """The echo at full speed: the host sends as much as the guest's
        window takes and goes on sending as the guest gives room, for
        `seconds`, and every byte that comes back must be the one that went,
        in the order it went.  It is the guest's window that holds the host
        back, and nothing else."""
        try:
            conn, _ = self.echo_srv.accept()
            self.echo_conn = conn
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            conn.settimeout(self.timeout)
            pattern = random.Random(0x4543484F).randbytes(1 << 20)
            sent = [0]
            deadline = time.monotonic() + seconds

            def feed():
                pos = 0
                try:
                    while time.monotonic() < deadline:
                        data, pos = take(pattern, pos, self.ECHO_SEND)
                        conn.sendall(data)  # waits when the guest's window is full
                        sent[0] += len(data)
                except OSError as e:
                    self.errors.append(Failure(f"the echo's sending: {e}"))

            feeder = threading.Thread(target=feed, daemon=True)
            feeder.start()
            got = 0
            while feeder.is_alive() or got < sent[0]:
                chunk = conn.recv(1 << 18)
                if not chunk:
                    raise Failure(f"the echo closed with {sent[0] - got} bytes still to come")
                at = got % len(pattern)
                expect = pattern[at:at + len(chunk)]
                if len(expect) < len(chunk):
                    expect += pattern[:len(chunk) - len(expect)]
                if chunk != expect:
                    i = next(k for k in range(len(chunk)) if chunk[k] != expect[k])
                    raise Failure(f"the echo came back other than it went: byte {got + i} is "
                                  f"{chunk[i]:#04x}, not {expect[i]:#04x}, after {got} bytes")
                got += len(chunk)
            self.sent["echo_bytes"] = got
            conn.shutdown(socket.SHUT_WR)
            # The guest closes once it has sent the end back
            while conn.recv(65536):
                pass
        except (OSError, Failure) as e:
            self.errors.append(Failure(f"the echo: {e}"))
        finally:
            self.stop.set()
    def _drain(self, server, nbytes, name):
        """A download of `nbytes`, as fast as the guest's window lets it, to
        the end of the stream: the guest reads it and sums it."""
        try:
            conn, _ = getattr(self, server).accept()
            self.__dict__[name + "_conn"] = conn
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            conn.settimeout(self.timeout)
            pattern = random.Random(0x44524149).randbytes(1 << 16)
            sent, crc = 0, 0
            while sent < nbytes:
                data = pattern[:min(len(pattern), nbytes - sent)]
                conn.sendall(data)
                crc = zlib.crc32(data, crc)
                sent += len(data)
            conn.shutdown(socket.SHUT_WR)
            # The guest closes once it has read the end
            while conn.recv(65536):
                pass
            self.sent[name + "_bytes"] = sent
            self.sent[name + "_crc"] = crc & 0xFFFFFFFF
        except (OSError, Failure) as e:
            self.errors.append(Failure(f"the download {name}: {e}"))

    def _push(self):
        """The guest pushes PUSH_BYTES as fast as the socket takes them: each
        byte must be the function of its place that netstress sends, and
        the guest's count must be the host's."""
        name = "push"
        try:
            conn, _ = self.push_srv.accept()
            self.push_conn = conn
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            conn.settimeout(self.timeout)
            # push_byte(off) in netstress.c: (off * 7 + (off >> 8)) & 0xFF,
            # which comes round every 65536 bytes: five rounds of it cover
            # a read of any size the socket hands over (a quarter of a MiB
            # is asked for, and a fast machine gives it)
            expect = bytes(((i * 7 + (i >> 8)) & 0xFF) for i in range(65536)) * 5
            got = 0
            t0 = time.monotonic()
            while True:
                chunk = conn.recv(1 << 18)
                if not chunk:
                    break
                at = got % len(expect)
                want = expect[at:at + len(chunk)]
                if len(want) < len(chunk):
                    want += expect[:len(chunk) - len(want)]
                if chunk != want:
                    i = next(k for k in range(len(chunk)) if chunk[k] != want[k])
                    raise Failure(f"the push came other than it went: byte {got + i} is "
                                  f"{chunk[i]:#04x}, not {want[i]:#04x}")
                got += len(chunk)
            self.sent["push_bytes"] = got
            self.sent["push_ms"] = (time.monotonic() - t0) * 1000.0
        except (OSError, Failure) as e:
            self.errors.append(Failure(f"the push: {e}"))

    UDP_BURST = 4  # records that go before their echoes must come back

    def udp_records(self, count):
        """`count` numbered records, four at a time, and then the end.  Each
        goes as one datagram and must come back as one, the same: a socket
        that cut it, or glued it to its neighbour, is caught here.  The next
        four go when the last four came back."""
        srv = self.udp_srv
        srv.settimeout(self.timeout)
        hello, peer = srv.recvfrom(16)
        if hello != b"\x01":
            raise Failure(f"the guest's first datagram is {hello!r}, not its hello")
        pattern = random.Random(0x55445021).randbytes(1 << 12)
        gone = 0
        while gone < count:
            batch = []
            for seq in range(gone, min(gone + self.UDP_BURST, count)):
                payload, _ = take(pattern, (seq * 613) % 3072, 600 + (seq % 3) * 100)
                batch.append(REC_HDR.pack(REC_MAGIC, seq, len(payload), 0, zlib.crc32(payload))
                             + payload)
            for rec in batch:
                srv.sendto(rec, peer)
            waiting = list(batch)
            while waiting:
                try:
                    back, who = srv.recvfrom(4096)
                except socket.timeout:
                    raise Failure(f"no echo back for {self.timeout:.0f} s, {len(waiting)} of a "
                                  f"burst of {len(batch)} still to come, after {gone} records")
                if who != peer:
                    raise Failure(f"an echo came from {who}, and the records went to {peer}")
                if back not in waiting:
                    raise Failure(f"an echo came {len(back)} bytes long, other than it went, "
                                  f"after {gone} records")
                waiting.remove(back)
            gone += len(batch)
        end = REC_HDR.pack(REC_MAGIC, SEQ_END, 0, 0, 0)
        srv.sendto(end, peer)
        try:
            back, _ = srv.recvfrom(4096)
            bye, _ = srv.recvfrom(16)
        except socket.timeout:
            raise Failure(f"the guest did not end its count of {count} records in "
                          f"{self.timeout:.0f} s")
        if back != end:
            raise Failure(f"the end of the records came back {back!r}, other than it went")
        if bye != b"\x02":
            raise Failure(f"the guest's last datagram is {bye!r}, not its goodbye")
        return count


    def fanout(self, procs, records):
        """`procs` processes send `records` each on one socket, let go
        together a round at a time.  Every record is echoed as it comes, and
        must come once and whole."""
        conn, _ = self.fanout_srv.accept()
        self.fanout_conn = conn
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        conn.settimeout(self.timeout)
        want = procs * records
        buf = bytearray()
        seen = set()
        good = again = broken = 0
        while good + again + broken < want:
            try:
                chunk = conn.recv(65536)
            except socket.timeout:
                break
            if not chunk:
                break
            buf += chunk
            while len(buf) >= FAN_RECORD:
                rec = bytes(buf[:FAN_RECORD])
                del buf[:FAN_RECORD]
                conn.sendall(rec)
                magic, who, seq, length, crc = FAN_HDR.unpack_from(rec)
                if (magic != FAN_MAGIC or who >= procs or seq >= records
                        or length != FAN_RECORD - FAN_HDR.size
                        or zlib.crc32(rec[FAN_HDR.size:]) != crc):
                    broken += 1
                elif (who, seq) in seen:
                    again += 1
                else:
                    seen.add((who, seq))
                    good += 1
        return dict(good=good, again=again, broken=broken, want=want)

    def clients(self, procs, rounds):
        """The server the clients come to: each is echoed its line, and
        closed."""
        srv = self.clients_srv
        srv.settimeout(self.timeout)
        came = 0
        for round_no in range(rounds):
            conns = []
            for i in range(procs):
                try:
                    conn, _ = srv.accept()
                except socket.timeout:
                    raise Failure(f"round {round_no}: {i} of {procs} connections came, "
                                  f"then none for {self.timeout:.0f} s")
                conns.append(conn)
            for conn in conns:
                conn.settimeout(self.timeout)
                line = bytearray()
                while not line.endswith(b"\n"):
                    chunk = conn.recv(256)
                    if not chunk:
                        break
                    line += chunk
                conn.sendall(bytes(line))
                conn.close()
                came += 1
        return came


class Console:
    """A machine started with `cmd`, on its serial console.  A thread of its
    own keeps reading the console, so that nothing is lost while the host is
    busy with its end of the exchange."""

    def __init__(self, cmd, gdb_port=None, kernel_elf=None):
        self.gdb_port = gdb_port
        self.kernel_elf = kernel_elf
        self.master_fd, slave_fd = pty.openpty()
        tty.setraw(slave_fd)
        self.proc = subprocess.Popen(
            cmd, stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, close_fds=True
        )
        os.close(slave_fd)
        self.chunks = []
        self.lock = threading.Lock()
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def hang_diag(self):
        if not self.gdb_port:
            return ""
        return "\n" + qemu_hang.diagnose(
            self.gdb_port, kernel_path=self.kernel_elf, proc=self.proc
        )

    def _read(self):
        while True:
            rlist, _, _ = select.select([self.master_fd], [], [])
            if not rlist:
                continue
            try:
                chunk = os.read(self.master_fd, 65536)
            except OSError:
                break
            if not chunk:
                break
            with self.lock:
                self.chunks.append(chunk.decode("utf-8", errors="replace"))

    def text(self, start=0):
        """The console so far, from `start` on."""
        with self.lock:
            return "".join(self.chunks)[start:]

    def send(self, line):
        for ch in (line + "\n").encode("utf-8"):
            try:
                os.write(self.master_fd, bytes([ch]))
            except OSError as e:
                raise Failure(f"the machine is gone: {e}")
            time.sleep(0.001)

    def read_until(self, patterns, timeout, start=0):
        """Waits until every pattern is in the console from `start` on.  A
        panic or a machine that goes away ends the wait."""
        deadline = time.monotonic() + timeout
        while True:
            text = self.text(start)
            if "[KERNEL PANIC]" in text:
                raise Failure(f"the kernel panicked:\n{text[-2000:]}")
            if all(p.search(text) for p in patterns):
                return text
            if self.proc.poll() is not None:
                raise Failure(f"the machine went away (exit {self.proc.returncode}):\n{text[-2000:]}")
            if time.monotonic() > deadline:
                names = " and ".join(p.pattern for p in patterns)
                raise Failure(f"{timeout:.0f} s, and not {names}:\n{text[-2000:]}{self.hang_diag()}")
            time.sleep(0.05)

    def wait_exit(self, timeout=15.0):
        try:
            return self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            diag = self.hang_diag()
            self.proc.kill()
            raise Failure(f"the machine did not power off in {timeout:.0f} s{diag}")

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        try:
            os.close(self.master_fd)
        except OSError:
            pass


# What netstress says: a line of its name, and then either its counts or what
# went wrong
SAID = re.compile(r"netstress: ([a-z]+)([^\r\n]*)")
COUNT = {
    "echo": re.compile(r" (\d+) bytes in (\d+) pieces$"),
    "push": re.compile(r" (\d+) bytes in (\d+) ms$"),
    "drain": re.compile(r" (\d+) bytes crc ([0-9a-f]{8}) in (\d+) ms$"),
    "udp": re.compile(r" (\d+) records, (\d+) again, (\d+) broken, (\d+) stray, (\d+) lost$"),
    "fanout": re.compile(r" (\d+) records by (\d+) processes, (\d+) came back$"),
    "clients": re.compile(r" (\d+) rounds of (\d+): (\d+) failed of (\d+)$"),
}


def said_since(sess, start):
    """The lines of netstress on the console from `start` on, as its mode and
    what follows the name.  A line still on its way is left out: the console
    comes in pieces, a piece ends anywhere, and half of a count is no count."""
    text = sess.text(start)
    whole = text[:text.rfind("\n") + 1]
    return [(m.group(1), m.group(2)) for m in SAID.finditer(whole)]


def went_wrong(lines):
    """The first line of netstress that is not a count, if there is one."""
    for mode, rest in lines:
        if mode not in COUNT or not COUNT[mode].search(rest):
            return f"netstress {mode}{rest}"
    return None


PROMPT = re.compile(r"malix:/# ")


def console_state(sess, start):
    """For a phase that did not end: whether the console still answers, and
    its last lines."""
    mark = len(sess.text())
    sess.send("")
    try:
        sess.read_until([PROMPT], timeout=3.0, start=mark)
        answers = "still answers"
    except Failure:
        answers = "does not answer any more"
    return f"the console {answers}; its last lines:\n{sess.text(start)[-700:]}"


def while_watching(sess, start, work, timeout):
    """Runs work() with the console watched from `start` on: a line of
    netstress that is not a count, or a panic, ends the wait.  The phase
    holds no longer than `timeout` either way."""
    done = threading.Event()
    outcome = {}

    def run():
        try:
            outcome["result"] = work()
        except (Failure, OSError) as e:
            outcome["error"] = e
        finally:
            done.set()

    threading.Thread(target=run, daemon=True).start()
    deadline = time.monotonic() + timeout
    while not done.wait(0.05):
        wrong = went_wrong(said_since(sess, start))
        if wrong is None and "[KERNEL PANIC]" in sess.text(start):
            wrong = "the kernel panicked:\n" + sess.text(start)[-1500:]
        if wrong is not None:
            raise Failure(wrong)
        if time.monotonic() > deadline:
            raise Failure(f"the phase did not end in {timeout:.0f} s: "
                          f"{console_state(sess, start)}{sess.hang_diag()}")
    if "error" in outcome:
        raise outcome["error"]
    return outcome["result"]


def read_counts(sess, mode, how_many, timeout, start):
    """The counts of the first `how_many` lines of netstress's `mode`, in
    the order they came."""
    deadline = time.monotonic() + timeout
    while True:
        found = []
        for said_mode, rest in said_since(sess, start):
            if said_mode != mode:
                continue
            m = COUNT[mode].search(rest)
            if not m:
                raise Failure(f"netstress {mode}{rest}")
            found.append(m.groups())
        if len(found) >= how_many:
            return found[:how_many]
        if "[KERNEL PANIC]" in sess.text(start):
            raise Failure("the kernel panicked:\n" + sess.text(start)[-1500:])
        if time.monotonic() > deadline:
            raise Failure(f"{how_many} counts from netstress {mode} in {timeout:.0f} s, "
                          f"and {len(found)} came:\n{sess.text(start)[-1500:]}{sess.hang_diag()}")
        time.sleep(0.05)


def read_count(sess, mode, timeout, start):
    """The counts of netstress's first line for `mode`, from the console."""
    return read_counts(sess, mode, 1, timeout, start)[0]


def qemu(kernel_elf, ncpus, dump=None):
    """QEMU with the kernel, `ncpus` CPUs and a user network, whose gateway
    is the host."""
    gdb_port = qemu_hang.pick_gdb_port()
    cmd = [
        "qemu-system-aarch64",
        "-M", "virt,gic-version=2",
        "-cpu", "cortex-a53",
        "-m", "128M",
        "-smp", str(ncpus),
        "-nographic",
        "-monitor", "none",
        *qemu_hang.gdb_args(gdb_port),
        "-netdev", "user,id=net0",
        "-device", "virtio-net-device,netdev=net0",
        "-kernel", kernel_elf,
    ]
    if dump:
        # everything that crossed, in the format of tcpdump
        cmd += ["-object", f"filter-dump,id=dump0,netdev=net0,file={dump}"]
    return Console(cmd, gdb_port=gdb_port, kernel_elf=kernel_elf)


def phase_tcp(sess, partner, seconds, timeout):
    """The echo, two downloads and a push at once: the guest's numbers are
    the host's."""
    start = len(sess.text())
    sess.send(f"netstress echo {partner.host} {partner.echo_port} {PIECE} &")
    sess.send(f"netstress drain {partner.host} {partner.drain_port} &")
    sess.send(f"netstress drain {partner.host} {partner.drain_slow_port} {Partner.DRAIN_PAUSE} &")
    sess.send(f"netstress push {partner.host} {partner.push_port} {Partner.PUSH_BYTES} &")
    try:
        sent = while_watching(sess, start, lambda: partner.tcp_both_ways(seconds),
                              seconds + 2 * timeout)
    except Failure as e:
        if "did not end in time" in str(e):
            raise Failure(f"{e}; {console_state(sess, start)}")
        raise
    echo_bytes, pieces = read_count(sess, "echo", timeout, start)
    drains = read_counts(sess, "drain", 2, timeout, start)
    check(int(echo_bytes) == sent["echo_bytes"],
          f"the guest echoed {echo_bytes} bytes, and {sent['echo_bytes']} went to it")
    for name, reader in (("drain", "a reader at full speed"), ("drain_slow", "a reader that pauses")):
        want = (str(sent[name + "_bytes"]), f"{sent[name + '_crc']:08x}")
        check(any(line[:2] == want for line in drains),
              f"a download of {want[0]} bytes to {reader} summed {want[1]}, and the guest said {drains}")
    pushed, push_ms = read_count(sess, "push", timeout, start)
    check(int(pushed) == sent["push_bytes"] == Partner.PUSH_BYTES,
          f"the guest pushed {pushed} bytes, and {sent['push_bytes']} came to the host, each where it belongs")
    rate = sent["echo_bytes"] / max(seconds, 0.001) / 1e6
    return (f"echo {sent['echo_bytes']} bytes back at {rate:.1f} MB/s in {pieces} pieces; "
            f"downloads of {sent['drain_bytes']} bytes to a reader at full speed and of "
            f"{sent['drain_slow_bytes']} to one that pauses came whole; a push of "
            f"{sent['push_bytes']} bytes came right, in {push_ms} ms")


def phase_udp(sess, partner, count, timeout):
    """Numbered records: none twice, none broken, none lost."""
    start = len(sess.text())
    sess.send(f"netstress udp {partner.host} {partner.udp_port} &")
    sent = while_watching(sess, start, lambda: partner.udp_records(count), timeout)
    good, again, broken, stray, lost = (int(x) for x in read_count(sess, "udp", timeout, start))
    check(again == 0, f"{again} records came twice, of {sent}")
    check(broken == 0, f"{broken} records came broken, of {sent}")
    check(stray == 0, f"{stray} bytes came that belong to no record, of {sent} records")
    check(lost == 0, f"{lost} records did not come, of {sent}")
    check(good == sent, f"{good} records came, and {sent} went")
    return f"{sent} records over UDP: none twice, none broken, none lost"


def gateway_of(boot):
    """Where the boot says the gateway of the network is, which under a NAT
    is the host.  None when the boot names none."""
    m = re.search(r"DHCP lease \S+/\S+ gw (\d+\.\d+\.\d+\.\d+)", boot)
    return m.group(1) if m else None


def phase_fanout(sess, partner, procs, records, timeout):
    """Several processes on one socket at once: each record once, and whole."""
    start = len(sess.text())
    sess.send(f"netstress fanout {partner.host} {partner.fanout_port} {procs} {records} &")
    got = while_watching(sess, start, lambda: partner.fanout(procs, records), timeout)
    total, each, back = (int(x) for x in read_count(sess, "fanout", timeout, start))
    check(got["broken"] == 0, f"{got['broken']} records came broken, of {got['want']}")
    check(got["again"] == 0, f"{got['again']} records came twice, of {got['want']}")
    check(got["good"] == got["want"], f"{got['good']} records came once, and {got['want']} went")
    check(back == total == got["want"],
          f"the guest had {back} of {total} back, and the host echoed {got['want']}")
    return f"{each} processes sent {total} records on one socket: each came once, and whole"


def phase_clients(sess, partner, procs, rounds, timeout):
    """Several processes connecting at once, round after round."""
    start = len(sess.text())
    sess.send(f"netstress clients {partner.host} {partner.clients_port} {procs} {rounds} &")
    came = while_watching(sess, start, lambda: partner.clients(procs, rounds), timeout)
    did, each, failed, tried = (int(x) for x in read_count(sess, "clients", timeout, start))
    check(failed == 0 and tried == procs * rounds,
          f"{failed} of {tried} connections failed ({did} rounds of {each})")
    check(came == tried, f"the host took {came} connections, and the guest made {tried}")
    return f"{did} rounds of {each} connecting at once: {came} connections, each echoed its line"


def run_on(sess, cpus, args):
    """Every phase on a machine that is starting, and its poweroff.  True
    when all held.  With no `host` given, the gateway of the boot is the
    host."""
    ok = True
    try:
        print(f"[net-stress] The machine starts, with {cpus} CPUs and a network...")
        boot = sess.read_until([re.compile(r"malix:/# ")], timeout=40.0)
        if cpus > 1:
            check(f"[smp]  {cpus} CPUs online" in boot, f"not {cpus} CPUs online:\n{boot[-1500:]}")
        check("[net]  virtio-net ready" in boot, f"no network:\n{boot[-1500:]}")
        check("[net]  DHCP lease" in boot, f"no lease from the network's server:\n{boot[-1500:]}")
        host = args.host or gateway_of(boot)
        check(host is not None, f"the boot names no gateway, and none was given:\n{boot[-1500:]}")
        print(f"[pass] {cpus} CPUs online, the network ready, the host at {host}")
        partner = Partner(host, listen_on=args.listen_on, pace=args.pace, timeout=args.timeout)
        partner.open()

        phases = [
            ("echo", "an echo at full speed, two downloads and a push at once",
             lambda: phase_tcp(sess, partner, args.seconds, args.timeout)),
            ("records", "records over UDP",
             lambda: phase_udp(sess, partner, args.records, args.timeout)),
            ("fanout", "processes on one socket",
             lambda: phase_fanout(sess, partner, args.procs, args.fanout_records, args.timeout)),
            ("clients", "processes connecting at once",
             lambda: phase_clients(sess, partner, args.procs, args.rounds, args.timeout)),
        ]
        for key, name, run in phases:
            if args.only and args.only != key:
                continue
            try:
                print(f"[pass] {cpus} CPUs, {name}: {run()}")
            except (Failure, OSError) as e:
                ok = False
                print(f"[fail] {cpus} CPUs, {name}: {e}", file=sys.stderr)
                if args.diagnose:
                    print(f"[console] ...{sess.text()[-1200:]}", file=sys.stderr)
                if not args.diagnose:
                    break

        if ok or args.diagnose:
            sess.send("poweroff")
            rc = sess.wait_exit()
            check(rc == 0, f"the machine left with {rc}")
            check("[KERNEL PANIC]" not in sess.text(), "the kernel panicked")
            print(f"[pass] {cpus} CPUs: clean poweroff")
    finally:
        sess.close()
        partner.close()
    return ok


def run_once(kernel_elf, cpus, args):
    """One boot of QEMU."""
    sess = qemu(kernel_elf, cpus, dump=args.dump)
    try:
        return run_on(sess, cpus, args)
    finally:
        sess.close()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("kernel_elf")
    ap.add_argument("--host", default="10.0.2.2", help="where the guest finds the host")
    ap.add_argument("--listen-on", default="127.0.0.1", help="the address the servers of the host take")
    ap.add_argument("--pace", type=float, default=1.0, help="what the sleeps are multiplied by")
    ap.add_argument("--seconds", type=float, default=6.0, help="how long the echo goes")
    ap.add_argument("--records", type=int, default=2000, help="how many records go over UDP")
    ap.add_argument("--procs", type=int, default=4, help="how many processes share a socket or connect at once")
    ap.add_argument("--fanout-records", type=int, default=250, help="how many records each of them sends")
    ap.add_argument("--rounds", type=int, default=60, help="how many rounds of connections go")
    ap.add_argument("--timeout", type=float, default=60.0, help="how long a wait may be")
    ap.add_argument("--diagnose", action="store_true", help="go on after a phase that did not hold")
    ap.add_argument("--only", choices=["echo", "records", "fanout", "clients"],
                    help="one phase on its own")
    ap.add_argument("--dump", help="write what crossed the network to this file, as tcpdump does")
    ap.add_argument("--cpus", type=int, nargs="*", default=[2, 4], help="the boots to make")
    args = ap.parse_args()

    if not os.path.exists(args.kernel_elf):
        print(f"error: kernel binary not found: {args.kernel_elf}", file=sys.stderr)
        return 2

    rc = 0
    for cpus in args.cpus:
        if not run_once(args.kernel_elf, cpus, args):
            rc = 1
            if not args.diagnose:
                break
    if rc == 0:
        print("\nAll network stress tests passed!")
    return rc


if __name__ == "__main__":
    sys.exit(main())
