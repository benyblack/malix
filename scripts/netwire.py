#!/usr/bin/env python3
"""A host at the other end of the guest's wire, scripted.

scripts/test_net_unbound.py put a socket where the guest's network is and
was itself what sat at the other end, to send the guest one datagram.
Here that end is a host with more to it: it answers DHCP and ARP, and it
speaks TCP as the gateway does when the guest connects to it.  What it
does with each segment is the test's to say, for each connection: a
segment dropped here is a segment lost on the way, a window kept shut
here is a peer that reads no more, and silence here is an answer that
never comes.  Each shows what the guest's stack does about it.

The frames are Ethernet, IPv4 and TCP with nothing optional.  Nothing of
the guest's is verified here: no checksum is checked and no option read.
"""

import queue
import socket
import struct
import threading
import time

GUEST_MAC = bytes.fromhex("525400123456")
GUEST_IP = bytes([10, 0, 2, 15])
HOST_IP = bytes([10, 0, 2, 2])  # the gateway, as under the user network of QEMU
HOST_MAC = bytes.fromhex("0a0002020202")
NETMASK = bytes([255, 255, 255, 0])
BROADCAST_MAC = b"\xff" * 6
BROADCAST_IP = b"\xff\xff\xff\xff"

ETH_IPV4 = b"\x08\x00"
ETH_ARP = b"\x08\x06"
IP_TCP, IP_UDP = 6, 17

SYN, FIN, RST, PSH, ACK = 0x02, 0x01, 0x04, 0x08, 0x10

M32 = 1 << 32

QUIET = 0.3  # seconds without a segment from the guest, before what went
             # once goes again on purpose: then what comes is an answer to it
MSS = 1400  # what a segment carries at the most
EDGE = 568  # the room left of a window when a segment goes whole past it


def checksum(data):
    """The sum of the Internet protocols, of all of `data`."""
    if len(data) % 2:
        data += b"\0"
    total = sum(struct.unpack(f">{len(data) // 2}H", data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


def seq_before(a, b):
    """Whether the TCP number `a` is before `b`, across the wrap."""
    return ((a - b) % M32) >= M32 // 2


def seq_after(a, b):
    return seq_before(b, a)


def frame(dst_mac, src_mac, etype, body):
    return dst_mac + src_mac + etype + body


def ipv4_packet(src, dst, proto, payload):
    head = struct.pack(">BBHHHBBH4s4s", 0x45, 0, 20 + len(payload), 0, 0, 64, proto, 0, src, dst)
    return head[:10] + struct.pack(">H", checksum(head)) + head[12:] + payload


def tcp_segment(src_ip, dst_ip, sport, dport, seq, ack, flags, window, data=b""):
    head = struct.pack(">HHIIBBHHH", sport, dport, seq, ack, 5 << 4, flags, window, 0, 0)
    pseudo = src_ip + dst_ip + struct.pack(">BBH", 0, IP_TCP, 20 + len(data))
    csum = checksum(pseudo + head + data) or 0xFFFF
    return head[:16] + struct.pack(">H", csum) + head[18:] + data


def arp_reply(asker_mac, asker_ip, wanted_ip):
    """Says where `wanted_ip` is."""
    arp = struct.pack(">HHBBH", 1, 0x0800, 6, 4, 2)
    arp += HOST_MAC + wanted_ip + asker_mac + asker_ip
    return frame(asker_mac, HOST_MAC, ETH_ARP, arp)


def dhcp_reply(request, msg_type, offer_ip):
    """A BOOTP reply to the guest's `request`, its first 240 bytes: the
    message type, the address offered, the mask, the gateway, and a lease
    of an hour."""
    head = bytearray(request[:240])
    head[0] = 2  # BOOTREPLY
    head[16:20] = offer_ip  # yiaddr
    head[20:24] = HOST_IP  # siaddr
    opts = bytes([53, 1, msg_type])
    opts += bytes([1, 4]) + NETMASK
    opts += bytes([3, 4]) + HOST_IP
    opts += bytes([54, 4]) + HOST_IP
    opts += bytes([51, 4]) + struct.pack(">I", 3600)
    opts += bytes([255])
    body = bytes(head) + opts
    body += b"\0" * (max(0, 300 - len(body)))
    udp = struct.pack(">HHHH", 67, 68, 8 + len(body), 0) + body
    return frame(BROADCAST_MAC, HOST_MAC, ETH_IPV4,
                 ipv4_packet(HOST_IP, BROADCAST_IP, IP_UDP, udp))


def describe(fr):
    """A few words on a frame, for a test to say what it saw."""
    if len(fr) < 14:
        return f"short frame of {len(fr)} bytes"
    etype, body = fr[12:14], fr[14:]
    if etype == ETH_ARP and len(body) >= 28:
        oper = "request" if struct.unpack(">H", body[6:8])[0] == 1 else "reply"
        spa, tpa = body[14:18], body[24:28]
        return f"ARP {oper} from {'.'.join(map(str, spa))} for {'.'.join(map(str, tpa))}"
    if etype == ETH_IPV4 and len(body) >= 20:
        proto, src, dst = body[9], body[12:16], body[16:20]
        text = f"IPv4 {'.'.join(map(str, src))} to {'.'.join(map(str, dst))}"
        ihl = (body[0] & 0x0F) * 4
        payload = body[ihl:]
        if proto == IP_UDP and len(payload) >= 8:
            sport, dport = struct.unpack(">HH", payload[:4])
            kind = ""
            if dport == 67 and len(payload) >= 8 + 243:
                kind = {1: " DISCOVER", 3: " REQUEST"}.get(dhcp_kind(payload[8:]), "")
            text += f", UDP {sport} to {dport}{kind}"
        elif proto == IP_TCP and len(payload) >= 20:
            sport, dport, seq, ack, off_flags, flags, window = struct.unpack(">HHIIBBH", payload[:16])
            length = struct.unpack(">H", body[2:4])[0] - ihl - (off_flags >> 4) * 4
            text += f", TCP {sport} to {dport} {flags} seq {seq} ack {ack} win {window} len {length}"
        return text
    return f"frame of {len(fr)} bytes, type {etype.hex()}"


def dhcp_kind(request):
    """The message type of a DHCP packet, from its options; 0 without one."""
    i = 240
    while i + 1 < len(request):
        opt, n = request[i], request[i + 1]
        if opt == 255:
            break
        if opt == 0:
            i += 1
            continue
        if opt == 53 and n >= 1:
            return request[i + 2]
        i += 2 + n
    return 0


class Segment:
    """A TCP segment as it came, its numbers in the order of this host."""

    def __init__(self, raw):
        (self.sport, self.dport, self.seq, self.ack, off_flags, self.flags,
         self.window, _, _) = struct.unpack(">HHIIBBHHH", raw[:20])
        self.data = raw[(off_flags >> 4) * 4:]
        self.length = len(self.data)
        self.syn = bool(self.flags & SYN)
        self.fin = bool(self.flags & FIN)
        self.rst = bool(self.flags & RST)
        self.ack_flag = bool(self.flags & ACK)


class Wire:
    """The guest's end of a QEMU socket network device: a TCP stream of
    frames, each with its length in four bytes before it.  A thread of its
    own keeps reading, so that nothing is lost while the test is busy with
    the guest's console."""

    def __init__(self, port, timeout=10.0):
        deadline = time.monotonic() + timeout
        while True:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=2)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.02)
        # The timeout was for the connecting: a machine that says nothing
        # for a while must not look like one that went away
        self.sock.settimeout(None)
        self.frames = queue.Queue()
        self.lock = threading.Lock()
        self.closed = False
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        buf = b""
        while True:
            try:
                chunk = self.sock.recv(65536)
            except OSError:
                break
            if not chunk:
                break
            buf += chunk
            while True:
                if len(buf) < 4:
                    break
                size = struct.unpack(">I", buf[:4])[0]
                if len(buf) < 4 + size:
                    break
                self.frames.put(buf[4:4 + size])
                buf = buf[4 + size:]
        self.closed = True

    def send(self, frame):
        with self.lock:
            self.sock.sendall(struct.pack(">I", len(frame)) + frame)

    def next_frame(self, timeout):
        """The next frame, or None when `timeout` went by without one."""
        try:
            return self.frames.get(timeout=timeout)
        except queue.Empty:
            return None

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


class Policy:
    """What the host does with the segments of one connection.  A test
    sets what it needs; the rest is a well-behaved peer.

      drop(conn, segment)   True to lose a data segment on the way
      drop_syn              True to lose the SYN that opens the connection
      drop_fin              True to lose the first FIN of the guest
      silent_for           Seconds from the connection's start in which
                           nothing is acknowledged
      never_ack            True: nothing is ever acknowledged
      ack_lost             How many acknowledgements more are lost on the
                           way (the host heard, and does not say so)
      window                The room the host has for the guest's bytes
                           until the test reads them (read())
    """

    def __init__(self):
        self.drop = None
        self.drop_syn = False
        self.drop_fin = False
        self.silent_for = 0.0
        self.never_ack = False
        self.ack_lost = 0
        self.window = 65535
        self.reads_at_once = True  # False: nothing is read, as in the window shut

    def answers(self, conn, now):
        if self.never_ack:
            return False
        return now - conn.opened >= self.silent_for


class Listener:
    """A port the host listens on: each SYN makes a connection."""

    def __init__(self, policy=None):
        self.policy = policy or Policy()
        self.conns = []
        self.syns = []  # when each SYN came


class Connection:
    """One connection, as the host at this end keeps it: what came of the
    guest's bytes, in order, and a note of every segment, kept or lost.
    What came and was not read yet takes room; read() gives it back, and
    tells the guest so."""

    def __init__(self, host, guest_port, port, policy):
        self.host = host
        self.guest_port = guest_port
        self.port = port
        self.policy = policy
        self.opened = time.monotonic()
        self.rcv_nxt = 0  # the next number expected of the guest
        self.isn = host.next_isn  # the number our SYN takes when it goes
        self.snd_una = host.next_isn
        self.snd_nxt = host.next_isn
        host.next_isn = (host.next_isn + 64000) % M32
        self.stream = bytearray()  # what came, in order, and was not read
        self.total = 0  # bytes that came, in order, read or not
        self.ahead = {}  # what came before what goes before it, by number
        self.room = policy.window
        self.right_edge = None  # the number the guest may send up to, as last told
        self.segments = []  # (time, number, length) of each data segment
        self.lost = []  # (time, number, length) of what the policy lost
        self.again = 0  # segments that came again, with nothing new in them
        self.again_log = []  # (time, number, length) of each of those
        self.acks_in = []  # (time, the number) of each acknowledgement of ours
        self.windows = []  # (time, the room) the guest said it had with each
        self.widest = 0  # the most room the guest ever said it had
        self.retry_at = None  # when what went unanswered may go again
        self.unacked = []  # (number, bytes) of ours the guest has not said came
        self.past_kept = None  # of a segment sent past the window, what the guest said came
        self.past_room = None  # and the room it said it had in that answer
        self.fins = []  # (time, number) of each FIN
        self.fin_lost = []  # the FINs the policy lost
        self.syn_again = []  # when the SYN came again
        self.fin_at = None
        self.fin_seq = None
        self.fin_acked_at = None
        self.got_fin_at = None
        self.reset_at = None
        self.beyond = 0  # bytes past the room the host last said it had
        self.told = []  # (time, the room) each time the host said it
        self.acks_swallowed = []  # (time, the number) of the acknowledgements lost
        self.peer_wnd = 0  # the room the guest last said it has for ours
        self.peer_wnd0 = 0  # the room it said it had at the start: its ring
        self.probes = []  # (time, the number) of each byte sent at a shut window's edge
        self.sent = []  # (time, number, length) of each data segment of ours
        self.again_at = None  # when what went twice went the second time

    def send(self, flags, data=b""):
        seq = self.snd_nxt
        seg = tcp_segment(HOST_IP, GUEST_IP, self.port, self.guest_port,
                          seq, self.rcv_nxt, flags, self.room, data)
        self.right_edge = (self.rcv_nxt + self.room) % M32
        self.told.append((time.monotonic(), self.room))
        if flags & FIN:
            self.fin_at = time.monotonic()
            self.fin_seq = self.snd_nxt
        self.host.wire.send(frame(GUEST_MAC, HOST_MAC, ETH_IPV4,
                                  ipv4_packet(HOST_IP, GUEST_IP, IP_TCP, seg)))
        if data:
            self.sent.append((time.monotonic(), seq, len(data)))
        # The SYN and the FIN each take a number, as a byte does
        self.snd_nxt = (self.snd_nxt + len(data) + (1 if flags & (SYN | FIN) else 0)) % M32

    def send_at(self, seq, flags, data=b""):
        """A segment from a number given, moving none of ours: an answer
        repeated, or a segment sent twice on purpose."""
        was, fin_at = self.snd_nxt, self.fin_at
        self.snd_nxt = seq
        self.send(flags, data)
        self.snd_nxt = was
        self.fin_at = fin_at  # send() noted the FIN as new; it was not

    def read(self, count=None):
        """Takes what came, as a program on the host would, and says so to
        the guest when that made room."""
        count = len(self.stream) if count is None else min(count, len(self.stream))
        del self.stream[:count]
        was = self.room
        self.room += count
        if self.room > was:
            self.send(ACK)
        return count

    def _take(self, seq, data):
        """Keeps what is new in `data` at the number `seq`: in order, as
        far as it goes, and what is ahead of its turn until what goes
        before it has come, as a receiver that can keeps it.  Says how many
        bytes were new to this host, in order or ahead; 0 of a segment
        that came again.  What is new takes room, in order or ahead."""
        end = (seq + len(data)) % M32
        if seq_before(end, self.rcv_nxt) or end == self.rcv_nxt:
            return 0
        if seq_before(seq, self.rcv_nxt):
            data = data[(self.rcv_nxt - seq) % M32:]
            seq = self.rcv_nxt
        have = self.ahead.get(seq, b"")
        fresh = 0
        if len(data) > len(have):
            fresh = len(data) - len(have)
            self.ahead[seq] = data
        while self.rcv_nxt in self.ahead:
            piece = self.ahead.pop(self.rcv_nxt)
            self.stream += piece
            self.total += len(piece)
            self.rcv_nxt = (self.rcv_nxt + len(piece)) % M32
        self.room = max(0, self.room - fresh)
        return fresh

    def on_segment(self, seg):
        now = time.monotonic()
        if seg.rst:
            self.reset_at = now
            return
        if seg.syn:
            # The SYN again: the guest has not seen the answer to it, which
            # goes again with the number it had
            self.syn_again.append(now)
            self.send_at(self.isn, SYN | ACK)
            return
        if seg.ack_flag:
            self.acks_in.append((now, seg.ack))
            self.windows.append((now, seg.window))
            if not seq_before(seg.ack, self.snd_una) and not seq_after(seg.ack, self.snd_nxt):
                self.snd_una = seg.ack
                self.peer_wnd = seg.window  # the newest word on the room it has
                self.widest = max(self.widest, seg.window)
                if not self.peer_wnd0:
                    self.peer_wnd0 = seg.window  # a new socket's ring, all of it free
                self.retry_at = now + QUIET
                self._kept_ours()
                if self.fin_at and not seq_before(seg.ack, (self.fin_seq + 1) % M32):
                    self.fin_acked_at = now
        if seg.length:
            self.segments.append((now, seg.seq, seg.length))
            end = (seg.seq + seg.length) % M32
            outside = False
            if self.right_edge is not None:
                if seq_after(seg.seq, self.right_edge):
                    self.beyond += seg.length
                    outside = True
                elif seg.seq == self.right_edge:
                    # At the edge of a shut window with one byte: the sender
                    # asking whether it is open yet
                    self.beyond += seg.length
                    outside = True
                    if seg.length == 1:
                        self.probes.append((now, seg.seq))
                elif seq_after(end, self.right_edge):
                    self.beyond += (end - self.right_edge) % M32
            if outside:
                pass  # the window said no: kept by nobody, as on the way
            elif self.policy.drop and self.policy.drop(self, seg):
                self.lost.append((now, seg.seq, seg.length))
            elif self._take(seg.seq, seg.data) == 0:
                self.again += 1
                self.again_log.append((now, seg.seq, seg.length))
            if self.policy.reads_at_once:
                self.room = self.policy.window  # a program that reads as it comes
        if seg.fin:
            self.fins.append((now, seg.seq))
            if self.policy.drop_fin:
                self.policy.drop_fin = False
                self.fin_lost.append(now)
            elif ((seg.seq + seg.length) % M32) == self.rcv_nxt:
                self.rcv_nxt = (self.rcv_nxt + 1) % M32
                self.got_fin_at = now
        if (seg.length or seg.fin) and self.policy.answers(self, now):
            if self.policy.ack_lost > 0:
                self.policy.ack_lost -= 1
                self.acks_swallowed.append((now, seg.seq + seg.length + (1 if seg.fin else 0)))
            else:
                self.send(ACK)
        if self.got_fin_at and not self.fin_at:
            # Our FIN goes with the acknowledgement of the guest's
            self.send(FIN | ACK)

    def _wait_read(self, timeout=10.0):
        """Waits until the guest says it has all the room it had at the
        start, which is once its program has read all of ours, and then
        until it has gone quiet: what goes again after this is answered for
        itself, and no window update of the program's reading is taken for
        the answer."""
        deadline = time.monotonic() + timeout
        while self.peer_wnd0 and self.peer_wnd < self.peer_wnd0:
            if time.monotonic() > deadline:
                raise TimeoutError("the guest never said its program had read all of ours")
            time.sleep(0.01)
        while self.acks_in and time.monotonic() - self.acks_in[-1][0] < QUIET:
            time.sleep(0.01)

    def _kept_ours(self):
        """What the guest's last word covers goes off the list of ours it
        has not said came; a segment it covered in part stays on it, from
        where the word ends."""
        left = []
        for seq, data in self.unacked:
            if not seq_after((seq + len(data)) % M32, self.snd_una):
                continue
            if seq_before(seq, self.snd_una):
                data = data[(self.snd_una - seq) % M32:]
                seq = self.snd_una
            left.append((seq, data))
        self.unacked = left

    def _again(self):
        """Sends again the oldest of ours the guest has not said came, once
        it has gone unanswered for QUIET: as much of it as the room the
        guest last said it has takes, or one byte where it said none."""
        if not self.unacked or self.retry_at is None or time.monotonic() < self.retry_at:
            return
        seq, data = self.unacked[0]
        self.send_at(seq, ACK, data[:max(1, min(len(data), MSS, self.peer_wnd))])
        self.retry_at = time.monotonic() + QUIET

    def acknowledged(self, timeout, what="all of ours"):
        """Waits until the guest has said that `what` came, sending again
        what has gone unanswered for QUIET, as a host's stack does."""
        deadline = time.monotonic() + timeout
        while self.unacked:
            if time.monotonic() > deadline:
                raise TimeoutError(f"{timeout:.0f} s, and the guest did not say that {what} came: "
                                   f"{len(self.unacked[0][1])} bytes of ours have waited")
            self._again()
            time.sleep(0.002)

    def past_edge(self, piece, timeout=10.0):
        """Sends `piece`, a whole segment, when the guest has said it has
        EDGE bytes of room, on purpose: what a sender that went by an older
        word on the room does.  A guest that keeps to its ring takes what
        fits, and says that came and no more: what it says came is
        `past_kept`, and the room it says it has in that answer is
        `past_room`.  What it did not keep is sent again from here, once
        the guest says it has room, and this returns once the guest has
        said it came."""
        self.acknowledged(timeout, "what went before the segment past the window")
        if self.peer_wnd >= len(piece):
            self.past_room = self.peer_wnd  # it has room for the whole of it: none went past
            return
        went = time.monotonic()
        seq = self.snd_nxt
        self.send(ACK, piece)
        self.unacked.append((seq, piece))
        deadline = time.monotonic() + timeout
        while self.past_kept is None:
            if time.monotonic() > deadline:
                raise TimeoutError("the guest said nothing of the segment past the window")
            for i, (t, number) in enumerate(self.acks_in):
                if t >= went and number != seq:
                    self.past_kept = (number - seq) % M32
                    self.past_room = self.windows[i][1]
                    break
            time.sleep(0.002)
        self.acknowledged(timeout, "the rest of the segment past the window")

    def download(self, data, twice=None, fin=True, timeout=30.0, past=False):
        """Sends `data` to the guest as a program on the host would: in
        segments of at most MSS bytes, within the room the guest says it
        has, and waits until it says all of it came, sending again what has
        gone unanswered.  The segment number `twice` (from 0) is sent twice
        on purpose, the second right behind the first.  "last" and "fin"
        send the last data segment, or the FIN, again once the guest's
        program has read all of it and the guest has gone quiet: what a
        host whose answer to that was lost does.  When that went is
        `again_at`.  With `past`, the room the guest says it has is filled
        to a segment and EDGE bytes of it once, and the segment after that
        goes whole past the edge (past_edge).  Returns how long the guest
        took to say the last of it came."""
        pos = 0
        number = 0
        last = None  # the number and the bytes of the last data segment
        filled = False
        started = time.monotonic()
        while pos < len(data):
            flight = (self.snd_nxt - self.snd_una) % M32
            room = self.peer_wnd - flight
            if flight >= self.peer_wnd:
                # No room said of: an acknowledgement with more is waited
                # for, and what went unanswered goes again while waiting
                deadline = time.monotonic() + timeout
                while (self.snd_nxt - self.snd_una) % M32 >= self.peer_wnd:
                    if time.monotonic() > deadline:
                        raise TimeoutError(f"the guest said it had no more room for ours, "
                                           f"{len(data) - pos} bytes to go")
                    self._again()
                    time.sleep(0.002)
                continue
            size = min(MSS, room)
            if past and not filled and room > MSS + EDGE:
                size = min(MSS, room - MSS - EDGE)
            piece = bytes(data[pos:pos + size])
            seq = self.snd_nxt
            self.send(ACK, piece)
            self.unacked.append((seq, piece))
            if number == twice:
                self.send_at(seq, ACK, piece)
            number += 1
            last = (seq, piece)
            pos += len(piece)
            if past and not filled and room <= MSS + EDGE:
                # A segment and EDGE of the room went, or less: the next goes
                # whole past the edge
                over = bytes(data[pos:pos + MSS])
                self.past_edge(over)
                last = ((seq + len(piece)) % M32, over)
                pos += len(over)
                filled = True
        if fin:
            self.send(FIN | ACK)
        deadline = time.monotonic() + timeout
        while True:
            done = (self.fin_acked_at is not None) if fin else (self.snd_una == self.snd_nxt)
            if done:
                break
            if time.monotonic() > deadline:
                raise TimeoutError("the guest did not say that all of ours came")
            time.sleep(0.002)
        came = time.monotonic() - started
        if twice == "fin":
            self._wait_read()
            self.send_at(self.fin_seq, FIN | ACK)
            self.again_at = time.monotonic()
        elif twice == "last":
            self._wait_read()
            self.send_at(last[0], ACK, last[1])
            self.again_at = time.monotonic()
        return came


class Host:
    """Answers what the guest asks of its network, and keeps its
    connections.  A thread of its own deals with the frames as they come."""

    def __init__(self, wire):
        self.wire = wire
        self.listeners = {}
        self.connections = {}
        self.next_isn = 0x10203040
        self.dhcp = []  # what the guest asked for, and when
        self.datagrams = []  # (time, port, port, payload) of each UDP datagram
        self.seen = []  # (time, a few words) of each frame that came
        self.unanswered = []
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def listen(self, port, policy=None):
        self.listeners[port] = Listener(policy)

    def _serve(self):
        while not self.stop.is_set():
            fr = self.wire.next_frame(0.1)
            if fr is not None:
                try:
                    self.on_frame(fr)
                except Exception as e:  # the test reads it and says so
                    self.unanswered.append(f"{type(e).__name__}: {e}")

    def on_frame(self, fr):
        if len(fr) < 14:
            return
        etype = fr[12:14]
        body = fr[14:]
        self.seen.append((time.monotonic(), describe(fr)))
        if etype == ETH_ARP and len(body) >= 28 and struct.unpack(">H", body[6:8])[0] == 1:
            if body[24:28] == HOST_IP:
                self.wire.send(arp_reply(fr[6:12], body[14:18], HOST_IP))
            return
        if etype != b"\x08\x00" or len(body) < 20:
            return
        ihl = (body[0] & 0x0F) * 4
        total = struct.unpack(">H", body[2:4])[0]
        proto = body[9]
        src, dst = body[12:16], body[16:20]
        payload = body[ihl:total]
        if proto == IP_UDP and len(payload) >= 8:
            sport, dport, ulen, _ = struct.unpack(">HHHH", payload[:8])
            udp = payload[8:ulen]
            if dport == 67 and len(udp) >= 240:
                self._dhcp(udp)
            else:
                self.datagrams.append((time.monotonic(), sport, dport, udp))
        elif proto == IP_TCP and len(payload) >= 20:
            self._tcp(src, payload)

    def _dhcp(self, request):
        kind = dhcp_kind(request)
        self.dhcp.append((time.monotonic(), kind))
        if kind == 1:  # DISCOVER
            self.wire.send(dhcp_reply(request, 2, GUEST_IP))  # OFFER
        elif kind == 3:  # REQUEST
            self.wire.send(dhcp_reply(request, 5, GUEST_IP))  # ACK

    def _tcp(self, src_ip, raw):
        seg = Segment(raw)
        if seg.syn and not seg.ack_flag:
            srv = self.listeners.get(seg.dport)
            if srv is None:
                return
            srv.syns.append(time.monotonic())
            conn = self.connections.get(seg.sport)
            if conn is not None:
                conn.on_segment(seg)
                return
            if srv.policy.drop_syn:
                srv.policy.drop_syn = False
                return
            conn = Connection(self, seg.sport, seg.dport, srv.policy)
            conn.rcv_nxt = (seg.seq + 1) % M32
            self.connections[seg.sport] = conn
            srv.conns.append(conn)
            conn.send(SYN | ACK)
            return
        conn = self.connections.get(seg.sport)
        if conn is None:
            return
        conn.on_segment(seg)

    def until(self, condition, timeout, what="the condition"):
        """Waits until `condition()` holds, looking at nothing else."""
        deadline = time.monotonic() + timeout
        while not condition():
            if time.monotonic() > deadline:
                raise TimeoutError(f"{timeout:.1f} s, and still not {what}")
            time.sleep(0.01)

    def idle(self, seconds):
        """Lets the frames of the next `seconds` come."""
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            time.sleep(0.05)

    def close(self):
        self.stop.set()
