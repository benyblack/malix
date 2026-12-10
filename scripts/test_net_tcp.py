#!/usr/bin/env python3
"""The sender of the guest's TCP, against a host whose behaviour is scripted.

Only the far end can make a segment disappear on purpose, or hold its
window shut.  netwire.py is that far end: it answers DHCP and ARP, speaks
TCP as the host does, and does what a scenario needs with the segments of
one connection.  Under QEMU only: natively the far end is the Mac's own
stack.  One boot, and on it:

    a clean connection    a push of 64 KiB comes whole and once, in
                          segments of 1400 bytes; both ends close
    a segment lost        the third data segment is lost on the way: it
                          goes again within a second of its own accord,
                          and the stream is whole and once
    an answer lost        the host hears the first segments and keeps their
                          acknowledgements to itself: one goes again, though
                          the host had it, and the host's word that it had
                          it is the end of that
    a window shut         the host has room for 4 KiB and reads nothing
                          for two seconds: nothing goes past the window
                          but a probe now and then, and the rest goes as
                          the host reads
    a FIN lost            the guest's FIN is lost: it goes again, and the
                          connection closes
    a SYN lost            the SYN is lost: it goes again, and connect
                          does not fail
    a segment twice       once the guest has had a download and has gone
                          quiet, the host sends its last segment again: the
                          guest answers, and the bytes are not in the
                          stream a second time
    a segment past the window
                          the room the guest says it has is filled to 568
                          bytes of it, and a whole segment goes past the
                          edge: the guest keeps what its ring has room for
                          and says so, and no more
    a FIN twice           the host closes first and, the guest gone quiet,
                          sends its FIN again: the guest, still holding the
                          connection, answers
    a silent peer         after the handshake the host acknowledges
                          nothing: the guest gives the connection up with
                          -ETIMEDOUT, in ten to thirty seconds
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
import qemu_hang  # noqa: E402
import test_net_stress as stress  # noqa: E402

PORT = int(os.environ.get("MALIX_NETWIRE_PORT", "18197"))
GATEWAY = "10.0.2.2"
PUSH = 65536
ETIMEDOUT = 110

failures = 0


def check(cond, message):
    global failures
    if cond:
        print(f"[pass] {message}")
    else:
        print(f"[fail] {message}")
        failures += 1


def machine(kernel, cpus, port):
    gdb_port = qemu_hang.pick_gdb_port()
    cmd = [
        "qemu-system-aarch64", "-M", "virt,gic-version=2", "-cpu", "cortex-a53",
        "-m", "128M", "-smp", str(cpus), "-nographic", "-monitor", "none",
        *qemu_hang.gdb_args(gdb_port),
        "-netdev", f"socket,id=net0,listen=127.0.0.1:{port}",
        "-device", "virtio-net-device,netdev=net0", "-kernel", kernel,
    ]
    sess = stress.Console(cmd, gdb_port=gdb_port, kernel_elf=kernel)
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
                         f"{sess.text(start)[-1500:]}{sess.hang_diag()}")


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
                         f"{sess.text(start)[-1500:]}{sess.hang_diag()}")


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


def segment_lost(sess, host, port):
    state = {"n": 0}

    def third(conn, seg):
        state["n"] += 1
        return state["n"] == 3

    policy = netwire.Policy()
    policy.drop = third
    host.listen(port, policy)
    (mode, rest), took = pushed(sess, port, PUSH)
    conn = the_connection(host, port)
    closed_both_ways(conn)
    check(mode == "push" and count_line(rest, PUSH),
          f"a segment lost: the guest pushed {PUSH} bytes{rest if mode != 'push' or not count_line(rest, PUSH) else ''}")
    check(len(conn.lost) == 1, f"the policy lost one segment ({len(conn.lost)})")
    check(conn.total == PUSH and conn.again == 0,
          f"the host has {conn.total} bytes of {PUSH} in order, {conn.again} came again with nothing new")
    if conn.lost:
        (lost_at, number, _) = conn.lost[0]
        again = [t for t, seq, _ in conn.segments if seq == number and t > lost_at]
        check(len(again) == 1, f"the lost segment went again, {len(again)} time(s)")
        if again:
            after = again[0] - lost_at
            check(0.15 <= after <= 1.0, f"it went again {after:.2f} s after it was lost")
    check(took < 5.0, f"the whole push took {took:.2f} s")


def answer_lost(sess, host, port):
    """The host hears what came and, for a moment, says nothing of it: the
    guest sends the oldest again, though the host had it; and the host's
    word that it had it is the end of that."""
    policy = netwire.Policy()
    policy.silent_for = 0.15  # the first segments come, and their acknowledgements are kept
    host.listen(port, policy)
    (mode, rest), took = pushed(sess, port, PUSH)
    conn = the_connection(host, port)
    closed_both_ways(conn)
    check(mode == "push" and count_line(rest, PUSH),
          f"an answer lost: the guest pushed {PUSH} bytes{rest if mode != 'push' or not count_line(rest, PUSH) else ''}")
    check(conn.total == PUSH, f"the host has {conn.total} bytes of {PUSH} in order")
    check(conn.again == 1,
          f"a segment went again though the host had it, {conn.again} time(s), and the host's word that it had it was the end of it")
    check(took < 5.0, f"the whole push took {took:.2f} s")


def window_shut(sess, host, port):
    policy = netwire.Policy()
    policy.window = 4096
    policy.reads_at_once = False  # nothing is read for two seconds
    host.listen(port, policy)
    start = len(sess.text())
    sess.send(f"netstress push {GATEWAY} {port} {PUSH}")
    conn = the_connection(host, port)
    host.until(lambda: conn.total >= 4096, 10.0, "the 4 KiB the host has room for")
    time.sleep(2.0)  # the host reads nothing for two seconds
    check(conn.total == 4096, f"a window shut: {conn.total} bytes came of the 4096 the host has room for")
    check(conn.beyond == len(conn.probes),
          f"nothing went past the window but the probes: {conn.beyond} bytes beyond it, "
          f"{len(conn.probes)} probe(s)")
    check(len(conn.probes) >= 1, f"the guest asked whether the window was open: {len(conn.probes)} probe(s)")
    t0 = time.monotonic()
    while conn.total < PUSH and time.monotonic() - t0 < 20.0:
        conn.read(4096)
        time.sleep(0.1)
    lines = stress.said_since(sess, start)
    mode, rest = lines[0] if lines else ("nothing", "")
    check(conn.total == PUSH, f"the host read, and the rest came: {conn.total} bytes of {PUSH}")
    check(mode == "push" and count_line(rest, PUSH),
          f"the guest's push came to its end{rest if mode == 'push' and count_line(rest, PUSH) else ''}")
    closed_both_ways(conn)


def fin_lost(sess, host, port):
    policy = netwire.Policy()
    policy.drop_fin = True
    host.listen(port, policy)
    (mode, rest), took = pushed(sess, port, PUSH)
    conn = the_connection(host, port)
    closed_both_ways(conn)
    check(mode == "push" and count_line(rest, PUSH),
          f"a FIN lost: the guest pushed {PUSH} bytes{rest if mode != 'push' or not count_line(rest, PUSH) else ''}")
    check(len(conn.fin_lost) == 1 and len(conn.fins) == 2,
          f"the FIN came again: {len(conn.fins)} came, {len(conn.fin_lost)} lost")


def syn_lost(sess, host, port):
    policy = netwire.Policy()
    policy.drop_syn = True
    host.listen(port, policy)
    (mode, rest), took = pushed(sess, port, PUSH, timeout=20.0)
    srv = host.listeners[port]
    conn = srv.conns[0] if srv.conns else None
    check(len(srv.syns) == 2, f"a SYN lost: {len(srv.syns)} SYN(s) came")
    if len(srv.syns) == 2:
        after = srv.syns[1] - srv.syns[0]
        check(0.15 <= after <= 1.0, f"the SYN went again {after:.2f} s after the first")
    check(mode == "push" and count_line(rest, PUSH),
          f"and connect was made: the guest pushed {PUSH} bytes{rest if mode != 'push' or not count_line(rest, PUSH) else ''}")
    if conn is not None:
        closed_both_ways(conn)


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


def answered_then(conn, number):
    """How many acknowledgements of `number` the guest sent from the moment
    what went twice went the second time, before its own FIN came: then
    each is an answer to that, and to nothing else."""
    if conn.again_at is None:
        return 0
    until = conn.got_fin_at if conn.got_fin_at is not None else float("inf")
    return len([1 for t, n in conn.acks_in if t >= conn.again_at and t < until and n == number])


def segment_twice(sess, host, port):
    """What goes twice comes once: the last segment again, to a guest whose
    program is still there, is answered, and its bytes are not in the
    stream a second time."""
    host.listen(port)
    data = bytes((i * 31 + (i >> 9)) & 0xFF for i in range(PUSH))
    conn, mode, rest = held_download(sess, host, port, data, twice="last")
    came_whole(host, "a segment twice", mode, rest, data)
    if conn is None or conn.again_at is None:
        check(False, "the host did not send a segment twice")
        return
    the_end = (conn.fin_seq + 1) % netwire.M32  # past the last byte and the FIN
    host.until(lambda: answered_then(conn, the_end) or conn.got_fin_at, 3.0,
               "an answer to the segment come again")
    check(answered_then(conn, the_end) >= 1,
          f"the segment come again was answered: {answered_then(conn, the_end)} acknowledgement(s) of it")
    closed_both_ways(conn)


def fin_twice(sess, host, port):
    """The host closes first and, once the guest has had its FIN and has
    gone quiet, sends the FIN again: as a host whose acknowledgement of the
    guest's answer was lost does.  The guest's program is still there,
    holding the connection it has read to the end of: the FIN come again is
    answered then, and not only once the program has closed."""
    host.listen(port)
    data = bytes((i * 13) & 0xFF for i in range(20000))
    conn, mode, rest = held_download(sess, host, port, data, twice="fin")
    came_whole(host, "a FIN twice", mode, rest, data)
    if conn is None or conn.again_at is None:
        check(False, "the host did not send its FIN twice")
        return
    the_end = (conn.fin_seq + 1) % netwire.M32
    host.until(lambda: answered_then(conn, the_end) or conn.got_fin_at, 3.0,
               "an answer to the FIN come again")
    check(answered_then(conn, the_end) >= 1,
          f"the FIN come again was answered, the guest still holding: "
          f"{answered_then(conn, the_end)} acknowledgement(s) of it")
    closed_both_ways(conn)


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


def silent_peer(sess, host, port):
    policy = netwire.Policy()
    policy.never_ack = True
    host.listen(port, policy)
    (mode, rest), took = pushed(sess, port, PUSH, timeout=45.0)
    m = re.search(rf": send said -{ETIMEDOUT} after (\d+) bytes, in (\d+) ms$", rest)
    check(mode == "push" and m is not None,
          f"a silent peer: the guest said{rest}")
    check(10.0 <= took <= 30.0, f"it gave the connection up after {took:.1f} s")
    conn = host.listeners[port].conns[0] if host.listeners[port].conns else None
    if conn is not None:
        numbers = {seq for _, seq, _ in conn.segments}
        check(len(conn.segments) > len(numbers),
              f"what was not acknowledged went again: {len(conn.segments)} segments for {len(numbers)}")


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
    ("a clean connection", clean),
    ("a segment lost", segment_lost),
    ("an answer lost", answer_lost),
    ("a window shut", window_shut),
    ("a FIN lost", fin_lost),
    ("a SYN lost", syn_lost),
    ("a segment twice", segment_twice),
    ("a segment past the window", past_the_window),
    ("a FIN twice", fin_twice),
    ("eight KiB in one send", eight_kib),
    ("a silent peer", silent_peer),
]


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    kernel = sys.argv[1]
    cpus = int(sys.argv[2]) if len(sys.argv) > 2 else qemu_hang.default_cpus()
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
        try:
            sess.send("poweroff")
            rc = sess.wait_exit(timeout=10)
            check(rc == 0, f"clean poweroff (exit {rc})")
        except Exception as e:
            check(False, f"poweroff failed: {e}")
        if failures:
            print(f"[test-net-tcp] {failures} check(s) failed")
        else:
            print("[test-net-tcp] all checks passed")
    finally:
        host.close()
        wire.close()
        sess.close()
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
