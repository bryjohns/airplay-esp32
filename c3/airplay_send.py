"""Play a 44.1 kHz stereo file on a speaker the way an iPhone does.

  python airplay_send.py kitchen.local test-audio/tones.aac --seconds 40     buffered mode
  python airplay_send.py kitchen.local test-audio/tones.alac --seconds 40    live mode, as Plexamp uses

An .alac file is a run of 352-frame ALAC packets, each after its 16-bit length.
"""

import argparse
import hashlib
import os
import plistlib
import random
import socket
import struct
import sys
import threading
import time

from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
from cryptography.hazmat.primitives.kdf.hkdf import HKDF

N = int(
    """FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020BBEA63B139B22514A08798E3404DD
EF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED
EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF0598DA48361C55D39A69163FA8FD24CF5F
83655D23DCA3AD961C62F356208552BB9ED529077096966D670C354E4ABC9804F1746C08CA18217C32905E462E36CE3B
E39E772C180E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6955817183995497CEA956AE515D2261898FA0510
15728E5A8AAAC42DAD33170D04507A33A85521ABDF1CBA64ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7
ABF5AE8CDB0933D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864D87602733EC86A64521F2B18177B200C
BBE117577A615D6C770988C0BAD946E208E24FA074E5AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF""".replace(
        "\n", ""
    ),
    16,
)
H = lambda *p: hashlib.sha512(b"".join(p)).digest()
big = lambda n: n.to_bytes((n.bit_length() + 7) // 8, "big")
pad = lambda n: n.to_bytes(384, "big")


def say(text):
    print(f"{time.time():.2f} {text}", flush=True)


def tlv(*items):
    out = b""
    for tag, value in items:
        while True:
            out += bytes([tag, len(value[:255])]) + value[:255]
            value = value[255:]
            if not value:
                break
    return out


def untlv(data):
    out, i, last = {}, 0, None
    while i < len(data):
        tag, n = data[i], data[i + 1]
        out[tag] = (out[tag] if tag == last else b"") + data[i + 2 : i + 2 + n]
        last, i = tag, i + 2 + n
    return out


class Rtsp:
    def __init__(self, host):
        self.sock = socket.create_connection((host, 7000), 5)
        self.sock.settimeout(15)
        self.keys, self.seq, self.buf = None, 0, b""
        self.lock = threading.Lock()

    def recv_exact(self, n):
        d = b""
        while len(d) < n:
            c = self.sock.recv(n - len(d))
            if not c:
                raise ConnectionError("speaker closed the control connection")
            d += c
        return d

    def fill(self):
        if self.keys:
            head = self.recv_exact(2)
            body = self.recv_exact(struct.unpack("<H", head)[0] + 16)
            self.buf += self.keys[1].decrypt(struct.pack("<4xQ", self.rx), body, head)
            self.rx += 1
        else:
            c = self.sock.recv(4096)
            if not c:
                raise ConnectionError("speaker closed the control connection")
            self.buf += c

    def ask(self, method, path, body=b"", kind="application/x-apple-binary-plist"):
        with self.lock:
            self.seq += 1
            msg = (
                f"{method} {path} RTSP/1.0\r\nCSeq: {self.seq}\r\nUser-Agent: AirPlay/800.1\r\n"
                f"X-Apple-HKP: 4\r\nContent-Type: {kind}\r\nContent-Length: {len(body)}\r\n\r\n"
            ).encode() + body
            if self.keys:
                out = b""
                for i in range(0, len(msg), 1024):
                    part = msg[i : i + 1024]
                    head = struct.pack("<H", len(part))
                    out += head + self.keys[0].encrypt(struct.pack("<4xQ", self.tx), part, head)
                    self.tx += 1
                msg = out
            t = time.monotonic()
            self.sock.sendall(msg)
            while b"\r\n\r\n" not in self.buf:
                self.fill()
            head, self.buf = self.buf.split(b"\r\n\r\n", 1)
            n = next(
                (
                    int(l.split(b":")[1])
                    for l in head.split(b"\r\n")
                    if l.lower().startswith(b"content-length")
                ),
                0,
            )
            while len(self.buf) < n:
                self.fill()
            reply, self.buf = self.buf[:n], self.buf[n:]
            status = head.split(b"\r\n")[0].decode()
            if " 200 " not in status:
                raise RuntimeError(f"{method} {path}: {status}")
            self.ms = (time.monotonic() - t) * 1000
            return reply

    def plist(self, method, path, obj):
        r = self.ask(method, path, plistlib.dumps(obj, fmt=plistlib.FMT_BINARY))
        return plistlib.loads(r) if r.startswith(b"bplist") else r

    def pair(self):
        kind = "application/octet-stream"
        r = untlv(self.ask("POST", "/pair-setup", tlv((0, b"\0"), (6, b"\1"), (0x13, b"\x10")), kind))
        t1, salt, B = self.ms, r[2], int.from_bytes(r[3], "big")
        a = int.from_bytes(os.urandom(32), "big")
        A = pow(5, a, N)
        u = int.from_bytes(H(pad(A), pad(B)), "big")
        k = int.from_bytes(H(pad(N), pad(5)), "big")
        x = int.from_bytes(H(salt, H(b"Pair-Setup:3939")), "big")
        K = H(big(pow(B - k * pow(5, x, N), a + u * x, N)))
        mix = bytes(p ^ q for p, q in zip(H(big(N)), H(b"\5")))
        M1 = H(mix, H(b"Pair-Setup"), salt.lstrip(b"\0"), big(A), big(B), K)
        r = untlv(self.ask("POST", "/pair-setup", tlv((6, b"\3"), (3, pad(A)), (4, M1)), kind))
        if r.get(4) != H(big(A), M1, K):
            raise RuntimeError(f"pairing refused: {r}")
        key = lambda info: ChaCha20Poly1305(HKDF(hashes.SHA512(), 32, b"Control-Salt", info).derive(K))
        self.keys = key(b"Control-Write-Encryption-Key"), key(b"Control-Read-Encryption-Key")
        self.rx = self.tx = 0
        say(f"paired: {t1:.0f} + {self.ms:.0f} ms")


CLOCK = 0x1122334455667788
now_ptp = lambda: time.perf_counter_ns() + 10**15


def ptp(a, stop):
    s, seq = socket.socket(socket.AF_INET, socket.SOCK_DGRAM), 0

    def msg(kind, ns):
        return (
            struct.pack(">BBHBBHqI", kind, 2, 44, 0, 0, 0x0200 if kind == 0 else 0, 0, 0)
            + struct.pack(">QHHBb", clock, 1, seq, 0, -3)
            + struct.pack(">HII", 0, ns // 10**9, ns % 10**9)
        )

    while not stop.is_set():
        clock, shift = a.master  # keep SYNC and FOLLOW_UP on the same clock
        t = now_ptp() + shift * 10**9
        s.sendto(msg(0, 0), (a.host, 319))
        time.sleep(0.002)
        s.sendto(msg(8, t), (a.host, 320))
        seq = (seq + 1) & 0xFFFF
        stop.wait(0.123)


def frames_of(path):
    data, out, i = open(path, "rb").read(), [], 0
    while i + 7 <= len(data):
        n = ((data[i + 3] & 3) << 11) | (data[i + 4] << 3) | (data[i + 5] >> 5)
        header = 7 if data[i + 1] & 1 else 9
        if data[i] != 0xFF or n <= header:
            sys.exit(f"{path} is not AAC with ADTS headers at byte {i}")
        out.append(data[i + header : i + n])
        i += n
    return out


def alac_packets_of(path):
    data, out, i = open(path, "rb").read(), [], 0
    while i < len(data):
        n = data[i] << 8 | data[i + 1]
        out.append(data[i + 2 : i + 2 + n])
        i += 2 + n
    return out


class Live:
    """Live mode: UDP packets that play 2 s later, clock packets, and resends on request."""

    EARLY, LATENCY = 77175, 11025  # frames; measured from an iPhone 14 Pro Max

    def __init__(self, c, a, packets, stop):
        self.a, host, freeze, stall, loss = a, a.host, a.freeze, a.stall, a.loss / 100
        self.data = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.ctrl = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.ctrl.bind(("", 0))
        self.ctrl.settimeout(0.2)
        self.packets, self.loss, self.freeze, self.stop = packets, loss, freeze or stall, stop
        self.holds, self.held = bool(stall), []  # a stall delivers late and all at once; a freeze loses
        shk = os.urandom(32)
        self.box = ChaCha20Poly1305(shk)
        r = c.plist(
            "SETUP",
            "rtsp://x/1",
            {
                "streams": [
                    {
                        "type": 96,
                        "ct": 2,
                        "sr": 44100,
                        "spf": 352,
                        "audioFormat": 0x40000,
                        "latencyMin": 11025,
                        "latencyMax": 88200,
                        "shk": shk,
                        "controlPort": self.ctrl.getsockname()[1],
                        "audioMode": "default",
                        "supportsDynamicStreamID": True,
                        "isMedia": True,
                    }
                ]
            },
        )["streams"][0]
        self.to, self.to_ctrl = (host, r["dataPort"]), (host, r["controlPort"])
        self.sent = self.lost = self.asked = self.requests = 0
        self.frozen = False

    def packet(self, k):
        head = struct.pack(">BBHII", 0x80, 0x60, k & 0xFFFF, (44100 + k * 352) & 0xFFFFFFFF, 0)
        nonce = struct.pack("<Q", k)
        return (
            head
            + self.box.encrypt(b"\0" * 4 + nonce, self.packets[k % len(self.packets)], head[4:12])
            + nonce
        )

    def dropped(self):
        if (self.frozen and not self.holds) or random.random() < self.loss:
            self.lost += 1
            return True
        return False

    def put(self, sock, data, to):
        if self.frozen and self.holds:
            self.held.append((sock, data, to))
        else:
            sock.sendto(data, to)

    def frame_now(self):
        """The frame the anchor says plays now. Playback itself is LATENCY later."""
        return (now_ptp() - self.start) * 44100 // 10**9 + 44100 - self.EARLY

    def run(self):
        self.start, self.k, last, freeze_at = now_ptp(), 0, 0, time.monotonic() + 10
        threading.Thread(target=self.serve, daemon=True).start()
        while not self.stop.is_set():
            if self.freeze:
                t = time.monotonic()
                if t > freeze_at + self.freeze:
                    self.frozen, freeze_at = False, t + 10
                    for sock, data, to in self.held:
                        sock.sendto(data, to)
                    self.held = []
                elif t > freeze_at and not self.frozen:
                    self.frozen = True
                    say(f"{'stall' if self.holds else 'freeze'} {self.freeze}s")
            if time.monotonic() - last > 1:
                last = time.monotonic()
                ns = now_ptp()
                f = self.frame_now() & 0xFFFFFFFF
                clock, shift = self.a.anchor
                if not self.frozen:
                    self.ctrl.sendto(
                        struct.pack(">BBHIQIQ", 0x80, 0xD7, 7, f, ns + shift * 10**9, (f + self.EARLY) & 0xFFFFFFFF, clock),
                        self.to_ctrl,
                    )
            while 44100 + self.k * 352 <= self.frame_now() + self.EARLY:
                if not self.dropped():
                    self.put(self.data, self.packet(self.k), self.to)
                self.k += 1
                self.sent += 1
            time.sleep(0.004)

    def serve(self):
        while not self.stop.is_set():
            try:
                d, _ = self.ctrl.recvfrom(100)
            except OSError:
                continue
            if len(d) >= 8 and d[1] & 0x7F == 0x55 and not self.frozen:
                first, count = struct.unpack(">HH", d[4:8])
                self.requests += 1
                for i in range(count):
                    k = self.k - ((self.k - first - i) & 0xFFFF)
                    if k >= 0:
                        self.asked += 1
                        if not self.dropped():
                            self.ctrl.sendto(
                                struct.pack(">BBH", 0x80, 0xD6, (first + i) & 0xFFFF) + self.packet(k),
                                self.to_ctrl,
                            )


def hand_over(c, a):
    """Move PTP to another master. Both send from this PC."""
    c.plist("SETPEERS", "rtsp://x/1", [c.sock.getsockname()[0]])
    a.master = (CLOCK + 1 if a.handover == "peer" else CLOCK, 31 * 60)
    say(f"PTP handover: {a.master[0]:016x}, +31 min")


def play_live(c, a, stop):
    live = Live(c, a, alac_packets_of(a.file), stop)
    c.ask("RECORD", "rtsp://x/1")
    c.ask("SET_PARAMETER", "rtsp://x/1", f"volume: {a.volume:.6f}\r\n".encode(), "text/parameters")
    say(f"live stream open, port {live.to[1]}")
    threading.Thread(target=live.run, daemon=True).start()
    end, tick = time.monotonic() + a.seconds + 2, 0
    while time.monotonic() < end:
        time.sleep(0.1)
        tick += 1
        if tick % 20 == 0:
            c.ask("POST", "/feedback")
        left = end - time.monotonic()
        if a.handover and not a.master[1] and left < a.seconds * 2 / 3:
            hand_over(c, a)
            if a.handover == "jump":
                a.anchor = a.master
        if a.handover and a.anchor != a.master and left < a.seconds / 3:
            a.anchor = a.master
            say("anchors now name the new master")
        if tick % 100 == 0:
            say(
                f"playing {tick / 10 - 2:5.1f} s, sent {live.sent}, lost {live.lost}, resend requests {live.requests} for {live.asked}"
            )
    stop.set()


def play_buffered(c, a, stop):
    frames = frames_of(a.file)
    shk = os.urandom(32)
    r = c.plist(
        "SETUP",
        "rtsp://x/1",
        {
            "streams": [
                {
                    "type": 103,
                    "ct": 4,
                    "sr": 44100,
                    "spf": 1024,
                    "audioFormat": 0x400000,
                    "audioMode": "default",
                    "shk": shk,
                    "supportsDynamicStreamID": False,
                    "isMedia": True,
                }
            ]
        },
    )["streams"][0]
    audio = socket.create_connection((a.host, r["dataPort"]), 5)
    audio.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 16384)
    audio.settimeout(30)
    if not a.record_first:
        c.ask("RECORD", "rtsp://x/1")
    if a.stale:
        c.ask("FLUSHBUFFERED", "rtsp://x/1")
    c.ask("SET_PARAMETER", "rtsp://x/1", f"volume: {a.volume:.6f}\r\n".encode(), "text/parameters")
    say(f"stream open, port {r['dataPort']}, speaker buffer {r.get('audioBufferSize')}")

    lead = {"now": 0.0, "min": 99.0}

    def sender():
        box, k = ChaCha20Poly1305(shk), 0
        next_freeze = time.monotonic() + 8
        try:
            while not stop.is_set():
                if a.freeze and time.monotonic() > next_freeze:
                    say(f"freeze {a.freeze}s")
                    time.sleep(a.freeze)
                    next_freeze = time.monotonic() + 8
                rtp = 44100 + (k - a.stale) * 1024 if k >= a.stale else 1104651904 + k * 1024
                head = struct.pack(">BBHII", 0x80, k >> 16 & 255, k & 0xFFFF, rtp, 0)
                nonce = struct.pack("<Q", k)
                pkt = head + box.encrypt(b"\0" * 4 + nonce, frames[k % len(frames)], head[4:12]) + nonce
                audio.sendall(struct.pack(">H", len(pkt) + 2) + pkt)
                k += 1
                lead["now"] = (k - a.stale) * 1024 / 44100
        except OSError as e:
            if not stop.is_set():
                say(f"AUDIO CONNECTION FAILED: {e}")
                stop.set()

    threading.Thread(target=sender, daemon=True).start()

    def play(rtp):
        clock, shift = a.master
        sec = now_ptp() // 10**9 + 2
        c.plist(
            "SETRATEANCHORTIME",
            "rtsp://x/1",
            {
                "networkTimeTimelineID": clock,
                "networkTimeSecs": sec + shift,
                "networkTimeFrac": 0,
                "rtpTime": rtp,
                "rate": 1,
            },
        )
        return sec

    time.sleep(0.2 if a.stale else 0)
    start = play(44100)
    end, tick, paused = time.monotonic() + a.seconds + 2, 0, False
    while time.monotonic() < end and not stop.is_set():
        time.sleep(0.1)
        at = now_ptp() / 1e9 - start
        tick += 1
        if tick % 20 == 0:
            c.ask("POST", "/feedback")
        if at > 2:
            lead["min"] = min(lead["min"], lead["now"] - at)
        if tick % 100 == 0:
            say(
                f"playing {at:5.1f} s, sent ahead {lead['now'] - at:5.2f} s, lowest {lead['min']:5.2f} s, reply {c.ms:.0f} ms"
            )
        if a.handover and not a.master[1] and at > a.seconds / 3:
            hand_over(c, a)  # no new anchor until pause/play
        if a.pause and not paused and at > a.seconds / 2:
            paused, rtp = True, 44100 + int(at * 44100)
            c.plist("SETRATEANCHORTIME", "rtsp://x/1", {"rate": 0})
            say("paused")
            time.sleep(3)
            start = play(rtp) - (rtp - 44100) / 44100
            say("resumed")
            end += 5
    stop.set()
    say(f"lowest lead {lead['min']:.2f} s")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("host")
    ap.add_argument("file")
    ap.add_argument("--seconds", type=float, default=40)
    ap.add_argument("--volume", type=float, default=-20, help="dB, 0 is full, -144 is mute")
    ap.add_argument("--freeze", type=float, default=0, help="stop sending for this long every 8 to 10 s")
    ap.add_argument(
        "--stall",
        type=float,
        default=0,
        help="live mode: every 10 s hold everything for this many seconds, then deliver it at once",
    )
    ap.add_argument("--loss", type=float, default=0, help="live mode: lose this %% of packets")
    ap.add_argument("--live-first", metavar="ALAC", help="play this live for 6 s, then change to FILE without stopping")
    ap.add_argument("--stale", type=int, default=0, help="buffered mode: first send this many packets of an old position, as Pandora does")
    ap.add_argument("--record-first", action="store_true", help="buffered mode: RECORD before the stream is set up, as an iPhone does")
    ap.add_argument("--pause", action="store_true", help="pause for 3 s halfway through")
    ap.add_argument("--handover", choices=("peer", "jump"),
                    help="move PTP ahead 31 min under a new (peer) or the same (jump) clock ID")
    a = ap.parse_args()
    a.master = a.anchor = (CLOCK, 0)
    stop = threading.Event()
    live = a.file.endswith(".alac")

    c = Rtsp(a.host)
    info = plistlib.loads(c.ask("GET", "/info"))
    say(f"speaker: {info.get('name')} {info.get('model')}")
    c.pair()
    me = c.sock.getsockname()[0]
    r = c.plist(
        "SETUP",
        "rtsp://x/1",
        {
            "deviceID": "02:00:00:00:00:01",
            "sessionUUID": "0" * 8,
            "timingProtocol": "PTP",
            "timingPeerInfo": {"Addresses": [me], "ID": me},
            "timingPeerList": [{"Addresses": [me], "ID": me}],
            "name": "airplay_send",
            "isMultiSelectAirPlay": True,
            "groupContainsGroupLeader": False,
        },
    )
    event = socket.create_connection((a.host, r["eventPort"]), 5)
    threading.Thread(target=ptp, args=(a, stop), daemon=True).start()
    c.plist("SETPEERS", "rtsp://x/1", [me])
    if a.record_first:
        c.ask("RECORD", "rtsp://x/1")
    if a.live_first:
        play_live(c, argparse.Namespace(**{**vars(a), "file": a.live_first, "seconds": 4}), threading.Event())
        say("changing to buffered")
    (play_live if live else play_buffered)(c, a, stop)
    try:
        c.plist("TEARDOWN", "rtsp://x/1", {"streams": [{"type": 96 if live else 103}]})
        c.ask("TEARDOWN", "rtsp://x/1", b"")
    except (OSError, RuntimeError) as e:
        sys.exit(f"stopping failed: {e}")
    event.close()
    say("done")


if __name__ == "__main__":
    main()
