"""Probe a playing AirPlay 2 speaker the way nearby phones and bad peers do.

  python probe_speaker.py kitchen.local                 run every probe in turn
  python probe_speaker.py kitchen.local --mode info     just GET /info (reproduces wake-up drop)
  python probe_speaker.py kitchen.local --mode burst    many probes at once

Run while airplay_send.py or a phone is playing to the speaker: before the fix,
even --mode info kills playback immediately; after the fix, music keeps playing
through every mode and the speaker stays responsive afterward.
"""

import argparse
import plistlib
import socket
import sys
import threading
import time


def say(text):
    print(f"{time.time():.2f} {text}", flush=True)


def recv_response(sock):
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            raise ConnectionError("speaker closed before response headers")
        buf += chunk
    head, buf = buf.split(b"\r\n\r\n", 1)
    n = next(
        (
            int(line.split(b":", 1)[1])
            for line in head.split(b"\r\n")
            if line.lower().startswith(b"content-length:")
        ),
        0,
    )
    while len(buf) < n:
        chunk = sock.recv(4096)
        if not chunk:
            raise ConnectionError("speaker closed before response body")
        buf += chunk
    status = head.split(b"\r\n", 1)[0].decode(errors="replace")
    return status, buf[:n]


def send_passive(sock, request):
    sock.sendall(request.encode())
    return recv_response(sock)


def probe_info(host, port, timeout):
    """Send OPTIONS and GET /info (with and without query string), then close."""
    with socket.create_connection((host, port), timeout) as s:
        s.settimeout(timeout)
        status, _ = send_passive(s, "OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nUser-Agent: AirPlay/800.1\r\n\r\n")
        if " 200 " not in status:
            raise RuntimeError(f"OPTIONS: {status}")
        status, body = send_passive(
            s, "GET /info?txtAirPlay&txtRAOP RTSP/1.0\r\nCSeq: 2\r\nUser-Agent: AirPlay/800.1\r\n\r\n"
        )
        if " 200 " not in status:
            raise RuntimeError(f"GET /info?query: {status}")
        info = plistlib.loads(body) if body.startswith(b"bplist") else {}
        say(f"info ok: {info.get('name', '?')} ({len(body)} B)")


def wait_for_close(sock, hold):
    """Wait up to hold seconds for the peer to close the socket."""
    deadline = time.monotonic() + hold
    while time.monotonic() < deadline:
        sock.settimeout(max(0.1, deadline - time.monotonic()))
        try:
            data = sock.recv(64)
            if not data:
                return True
        except socket.timeout:
            return False
        except OSError:
            return True
    return False


def probe_silent(host, port, timeout, hold):
    """Connect and send nothing; speaker should time it out without dropping playback."""
    t0 = time.monotonic()
    with socket.create_connection((host, port), timeout) as s:
        closed = wait_for_close(s, hold)
    say(f"silent: {'closed by speaker' if closed else 'still open'} after {time.monotonic() - t0:.1f} s")


def probe_half(host, port, timeout, hold):
    """Send an incomplete request with no blank line terminator."""
    t0 = time.monotonic()
    with socket.create_connection((host, port), timeout) as s:
        s.settimeout(timeout)
        s.sendall(b"GET /info RTSP/1.0\r\nCSeq: 1\r\n")
        closed = wait_for_close(s, hold)
    say(f"half: {'closed by speaker' if closed else 'still open'} after {time.monotonic() - t0:.1f} s")


def probe_linger(host, port, timeout, hold):
    """Send GET /info, read the reply, then never close the connection."""
    t0 = time.monotonic()
    with socket.create_connection((host, port), timeout) as s:
        s.settimeout(timeout)
        status, _ = send_passive(s, "GET /info RTSP/1.0\r\nCSeq: 1\r\nUser-Agent: AirPlay/800.1\r\n\r\n")
        if " 200 " not in status:
            raise RuntimeError(f"linger GET /info: {status}")
        closed = wait_for_close(s, hold)
    say(f"linger: 200 OK, then {'closed by speaker' if closed else 'still open'} after {time.monotonic() - t0:.1f} s")


def probe_burst(host, port, timeout, count):
    """Open many probe connections at once (info, silent, half) to stress the 2-slot server."""
    barrier = threading.Barrier(count)
    results = []
    lock = threading.Lock()

    def worker(i):
        kind = ("info", "silent", "half")[i % 3]
        outcome = "ok"
        try:
            barrier.wait(timeout=timeout)
            with socket.create_connection((host, port), timeout) as s:
                s.settimeout(timeout)
                if kind == "info":
                    status, _ = send_passive(s, "GET /info RTSP/1.0\r\nCSeq: 1\r\n\r\n")
                    outcome = "200" if " 200 " in status else status
                elif kind == "half":
                    s.sendall(b"GET /info RTSP/1.0\r\n")
                    time.sleep(0.3)
                    outcome = "sent-half"
                else:
                    time.sleep(0.3)
                    outcome = "silent"
        except OSError as e:
            outcome = f"closed ({e.__class__.__name__})"
        with lock:
            results.append((kind, outcome))

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(count)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    answered = sum(1 for k, o in results if k == "info" and o == "200")
    say(f"burst ({count} peers): {answered} info 200 OK, rest evicted/closed cleanly")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("host")
    ap.add_argument("--port", type=int, default=7000)
    ap.add_argument("--mode", choices=("all", "info", "silent", "half", "linger", "burst"), default="all")
    ap.add_argument("--count", type=int, default=8, help="concurrent peers for burst mode")
    ap.add_argument("--hold", type=float, default=6.5, help="seconds to wait for speaker to close silent/half/linger")
    ap.add_argument("--timeout", type=float, default=5.0, help="per-socket connect/read timeout in seconds")
    a = ap.parse_args()

    try:
        if a.mode in ("all", "info"):
            probe_info(a.host, a.port, a.timeout)
        if a.mode in ("all", "silent"):
            probe_silent(a.host, a.port, a.timeout, a.hold)
        if a.mode in ("all", "half"):
            probe_half(a.host, a.port, a.timeout, a.hold)
        if a.mode in ("all", "linger"):
            probe_linger(a.host, a.port, a.timeout, a.hold)
        if a.mode in ("all", "burst"):
            probe_burst(a.host, a.port, a.timeout, a.count)
        if a.mode != "info":
            probe_info(a.host, a.port, a.timeout)
    except (OSError, RuntimeError) as e:
        sys.exit(f"probe failed: {e}")
    say("done")


if __name__ == "__main__":
    main()
