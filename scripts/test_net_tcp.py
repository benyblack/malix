#!/usr/bin/env python3
"""The guest's TCP against a host whose behaviour is scripted.

Only the far end can lose a segment on purpose, hold its window shut, or
send past the window.  netwire.py is that far end: it answers DHCP and ARP,
speaks TCP as the host does, and does what a scenario needs with the
segments of one connection.  Under QEMU only: natively the far end is the
Mac's own stack.  One boot, and on it:

    a clean connection    a push of 64 KiB comes whole and once, in
                          segments of 1400 bytes; both ends close
    a segment past the window
                          the room the guest says it has is filled to 568
                          bytes of it, and a whole segment goes past the
                          edge: the guest keeps what its ring has room for
                          and says so, and no more
    eight KiB             a send of 8 KiB is at most eight segments

Runs inside the build container:  make test-net-tcp
  or directly:  python3 scripts/test_net_tcp.py <build/malix.elf>
"""

import os
import re
import sys
import threading
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import netwire  # noqa: E402
import test_net_stress as stress  # noqa: E402

PORT = int(os.environ.get("MALIX_NETWIRE_PORT", "18197"))
GATEWAY = "10.0.2.2"
PUSH = 65536
failures = 0


def check(cond, message):
    global failures
    if cond:
        print(f"[pass] {message}")
    else:
        print(f"[fail] {message}")
        failures += 1


def machine(kernel, cpus, port):
    cmd = [
        "qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a53",
        "-m", "128M", "-smp", str(cpus), "-nographic", "-monitor", "none",
        "-netdev", f"socket,id=net0,listen=127.0.0.1:{port}",
        "-device", "virtio-net-device,netdev=net0", "-kernel", kernel,
    ]
    sess = stress.Console(cmd)
    wire = netwire.Wire(port)
    return sess, wire, netwire.Host(wire)


def pushed(sess, port, nbytes, piece=None, timeout=60.0):
    """A push on the guest, and netstress's line about it: its mode, what
    follows the name, and how long the line took to come."""
    start = len(sess.text())
    sess.send(f"netstress push {GATEWAY} {port} {nbytes}" + (f" {piece}" if piece else ""))
    t0 = time.monotonic()
    deadline = t0 + timeout
    while time.monotonic() < deadline:
        lines = stress.said_since(sess, start)
        if lines:
            return lines[0], time.monotonic() - t0
        time.sleep(0.02)
    raise stress.Failure(f"{timeout:.0f} s, and netstress said nothing of its push:\n"
                         f"{sess.text(start)[-1500:]}")


def drained(sess, port, extra="", timeout=60.0):
    """The same of a drain, with what else netstress is told."""
    start = len(sess.text())
    sess.send(f"netstress drain {GATEWAY} {port}{extra}")
    t0 = time.monotonic()
    deadline = t0 + timeout
    while time.monotonic() < deadline:
        lines = stress.said_since(sess, start)
        if lines:
            return lines[0], time.monotonic() - t0
        time.sleep(0.02)
    raise stress.Failure(f"{timeout:.0f} s, and netstress said nothing of its drain:\n"
                         f"{sess.text(start)[-1500:]}")


def the_connection(host, port, timeout=10.0):
    """The connection that came to a port the host listens on."""
    host.until(lambda: port in host.listeners and host.listeners[port].conns,
               timeout, "a connection")
    return host.listeners[port].conns[0]


def closed_both_ways(conn, timeout=10.0):
    """Waits for the guest's FIN to have come in order and for ours to have
    been acknowledged."""
    host = conn.host
    host.until(lambda: conn.got_fin_at is not None and conn.fin_acked_at is not None,
               timeout, "both ends closed")


def count_line(rest, nbytes):
    return re.search(rf" {nbytes} bytes in \d+ ms$", rest) is not None


def tidy(sess, host, start, name, timeout=10.0):
    """After a scenario: a connection the host still holds, that did not
    come to its end, is reset, so that a program of the guest left waiting
    on it comes to its own end; and the shell's prompt is waited for."""
    for srv in host.listeners.values():
        for conn in srv.conns:
            if conn.fin_acked_at is None and conn.reset_at is None:
                conn.send(netwire.RST | netwire.ACK)
    try:
        sess.read_until([stress.PROMPT], timeout, start)
    except Exception as e:
        check(False, f"after {name} the shell did not come back: {type(e).__name__}: {e}"[-600:])


# --- the scenarios ---------------------------------------------------------

def clean(sess, host, port):
    host.listen(port)
    (mode, rest), took = pushed(sess, port, PUSH)
    conn = the_connection(host, port)
    closed_both_ways(conn)
    check(mode == "push" and count_line(rest, PUSH),
          f"a clean connection: the guest pushed {PUSH} bytes{rest if mode != 'push' or not count_line(rest, PUSH) else ''}")
    check(conn.total == PUSH and conn.again == 0 and not conn.lost,
          f"the host has {conn.total} bytes of {PUSH} in order, {conn.again} come again")
    want = -(-PUSH // 1400)  # 46 of 1400 bytes and one of 936
    check(len(conn.segments) == want,
          f"{len(conn.segments)} segments for {PUSH} bytes, where {want} are of 1400 and one of 936")
    check(conn.beyond == 0, "nothing went past the window the host said")
    check(took < 10.0, f"the push and the close took {took:.2f} s")


HOLD = 1500  # ms a reader holds the connection for: before its first read
            # and after the last byte, as a program with other work does


def held_download(sess, host, port, data, **what):
    """A download to a reader that holds the connection for HOLD, with
    `what` else given to netwire's download().  The connection, and the
    guest's line about the download."""
    def send_it():
        try:
            the_connection(host, port).download(data, **what)
        except Exception as e:  # said by the caller's checks
            host.unanswered.append(f"download: {type(e).__name__}: {e}")

    sender = threading.Thread(target=send_it, daemon=True)
    sender.start()
    (mode, rest), took = drained(sess, port, f" 0 {HOLD}")
    sender.join(60.0)
    conn = host.listeners[port].conns[0] if host.listeners[port].conns else None
    return conn, mode, rest


def came_whole(host, name, mode, rest, data):
    """The guest's line says the count and the sum of `data`, and the
    host's download came to its end."""
    want = zlib.crc32(data) & 0xFFFFFFFF
    m = re.search(rf" (\d+) bytes crc ([0-9a-f]{{8}}) in \d+ ms$", rest) if mode == "drain" else None
    check(m is not None and int(m.group(1)) == len(data) and m.group(2) == f"{want:08x}",
          f"{name}: the guest drained{rest}")
    stalled = "; ".join(u for u in host.unanswered if u.startswith("download"))
    check(not stalled, f"the host's download came to its end ({stalled[-300:]})")


def past_the_window(sess, host, port):
    """A segment whole past the edge of the window: the host fills the room
    the guest says it has to EDGE bytes of it, and sends a whole segment
    more, as a sender gone by an older word on the room does.  The guest
    keeps what its ring has room for and says that came, and no more; it
    never says it has more room than its ring; what it did not keep comes
    again, and the stream is whole."""
    host.listen(port)
    data = bytes((i * 31 + (i >> 9)) & 0xFF for i in range(PUSH))
    conn, mode, rest = held_download(sess, host, port, data, past=True)
    came_whole(host, "a segment past the window", mode, rest, data)
    if conn is None or conn.past_kept is None:
        room = conn.past_room if conn is not None else None
        check(False, f"no segment went past the window: the guest said it had {room} room")
        return
    check(conn.past_kept == netwire.EDGE,
          f"a segment past the window: the guest kept {conn.past_kept} of the {netwire.MSS} bytes, "
          f"where it had room for {netwire.EDGE}")
    check(conn.past_room == 0 and conn.widest <= 32768,
          f"it said it had {conn.past_room} room after, and never said more than its ring's 32768 "
          f"(the most it said: {conn.widest})")
    closed_both_ways(conn)


def eight_kib(sess, host, port):
    host.listen(port)
    (mode, rest), took = pushed(sess, port, 8192, piece=8192)
    conn = the_connection(host, port)
    closed_both_ways(conn)
    check(mode == "push" and count_line(rest, 8192),
          f"eight KiB in one send: the guest pushed 8192 bytes{rest if mode != 'push' or not count_line(rest, 8192) else ''}")
    check(conn.total == 8192 and len(conn.segments) <= 8,
          f"{len(conn.segments)} segments for the 8 KiB, {conn.total} bytes in order")


SCENARIOS = [
    ("a clean connection", clean),    ("a segment past the window", past_the_window),    ("eight KiB in one send", eight_kib),]


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    kernel = sys.argv[1]
    cpus = int(sys.argv[2]) if len(sys.argv) > 2 else 2
    only = sys.argv[3:] or None
    sess, wire, host = machine(kernel, cpus, PORT)
    try:
        sess.read_until([stress.PROMPT], timeout=30)
        lease = "DHCP lease" in sess.text()
        check(lease and not host.unanswered,
              f"the machine booted and took an address of the scripted host{'' if lease else ' (no lease)'}"
              f"{'' if not host.unanswered else ': ' + '; '.join(host.unanswered)[:300]}")
        base = 5000
        for i, (name, run) in enumerate(SCENARIOS):
            if only and name not in only and str(i) not in only:
                continue
            print(f"--- {name}")
            host.unanswered.clear()  # what went before was said with its scenario
            start = len(sess.text())
            try:
                run(sess, host, base + i)
            except Exception as e:
                why = f"{name}: {type(e).__name__}: {e}"
                if host.unanswered:
                    why += "; the host could not answer: " + "; ".join(host.unanswered)[:600]
                check(False, why)
            tidy(sess, host, start, name)
        if failures:
            print(f"[test-net-tcp] {failures} check(s) failed")
        else:
            print("[test-net-tcp] all checks passed")
    finally:
        try:
            sess.send("poweroff")
            sess.wait_exit(timeout=10)
        except Exception:
            pass
        host.close()
        wire.close()
        sess.close()
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
