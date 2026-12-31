"""Update speakers over Wi-Fi.

python update_speakers.py            update every speaker set up on this PC
python update_speakers.py Kitchen    update one, by name or IP address
python update_speakers.py --status   show what each one is running
"""

import argparse
import hashlib
import hmac
import json
import socket
import struct
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
FIRMWARE = HERE / "firmware" / "airplay2-receiver.bin"
KEY_FILE = HERE / "update.key"
SPEAKERS = HERE / "speakers.json"
PORT = 3232


class Failed(Exception):
    pass


def update_key():
    """The secret shared with every speaker."""
    if not KEY_FILE.exists():
        raise Failed(f"{KEY_FILE} is missing: without it, speakers can only be updated over USB")
    return bytes.fromhex(KEY_FILE.read_text().strip())


def load_speakers():
    return json.loads(SPEAKERS.read_text("utf-8")) if SPEAKERS.exists() else {}


def remember_speaker(name, addresses):
    SPEAKERS.write_text(
        json.dumps(load_speakers() | {name: addresses}, indent=2, ensure_ascii=False), "utf-8"
    )


def app_version(image):
    """Check this is an ESP32-C3 AirPlay image and return its build hash."""
    if len(image) < 288 or image[0] != 0xE9 or struct.unpack_from("<H", image, 12)[0] != 5:
        raise Failed("the firmware file is not for an ESP32-C3")
    if image[80:112].rstrip(b"\0") != b"airplay2-receiver":
        raise Failed("the firmware file is not the AirPlay speaker")
    return image[176:208].hex()


class Speaker:
    def __init__(self, address):
        try:
            self.sock = socket.create_connection((address, PORT), 5)
        except OSError as e:
            raise Failed(f"cannot reach {address} ({e})") from None
        self.lines = self.sock.makefile("rb")
        try:
            hello = self.lines.readline().decode("utf-8", "replace").rstrip("\n")
            magic, nonce, self.version, self.slot, playing, health, self.name = hello.split(" ", 6)
            if magic != "C3UP2":
                raise ValueError(magic)
            self.nonce, self.playing = bytes.fromhex(nonce), playing == "1"
            self.health = {k: int(v) for k, v in (x.split("=") for x in health.split(","))}
        except (OSError, ValueError):
            self.__exit__()
            raise Failed(f"{address} did not answer like one of these speakers") from None

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.lines.close()
        self.sock.close()

    def answer(self, wanted):
        try:
            line = self.lines.readline().decode("utf-8", "replace").strip()
        except OSError as e:
            raise Failed(f"the speaker stopped answering ({e})") from None
        if line != wanted:
            raise Failed(f"the speaker said: {line.removeprefix('NO ') or 'nothing'}")

    def send(self, image, key, progress=lambda share: None):
        what = struct.pack(">I", len(image)) + hashlib.sha256(image).digest()
        self.sock.settimeout(30)
        self.sock.sendall(what + hmac.digest(key, self.nonce + what, "sha256"))
        self.answer("GO")
        try:
            for i in range(0, len(image), 16384):
                self.sock.sendall(image[i : i + 16384])
                progress(min(1, (i + 16384) / len(image)))
        except OSError:
            pass  # the speaker's answer says why
        self.answer("OK")


def connect(name, addresses):
    """The speaker at the first address that has it. Routers hand out new IPs, so there may be several."""
    for address in addresses:
        try:
            speaker = Speaker(address)
        except Failed as e:
            error = e
            continue
        if name in (speaker.name, address):
            return speaker
        speaker.__exit__()
        error = Failed(f"{address} is now {speaker.name}")
    raise error


def update(name, addresses, image, key):
    wanted = app_version(image)
    with connect(name, addresses) as s:
        if s.version == wanted:
            return "already up to date"
        if s.playing:
            raise Failed("music is playing, try again when it stops")
        s.send(image, key, lambda p: print(f"\r  sending {p:4.0%}", end="", flush=True))
    print("\r  sent, restarting", flush=True)
    deadline = time.time() + 180
    while time.time() < deadline:
        time.sleep(3)
        try:
            with connect(name, addresses) as s:
                version = s.version
        except Failed:
            continue
        if version != wanted:
            raise Failed("the new version did not start, so the speaker went back to the old one")
        return "updated"
    raise Failed("the speaker has not come back on Wi-Fi")


def describe(h):
    signal = h["signal"]
    word = "strong" if signal >= -60 else "good" if signal >= -67 else "weak" if signal >= -75 else "poor"
    return (
        f"Wi-Fi {word} ({signal} dBm, channel {h['channel']}), dropped {h['drops']} times; "
        f"{h['lost']} live packets missed at first, {h['gap_ms'] / 1000:.2f} s of music missing; "
        f"lowest memory {h['memory'] / 1000:.1f} KB; on for {h['up'] // 3600}h{h['up'] % 3600 // 60:02d}m"
    )


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("speaker", nargs="*", help="speaker name or IP address (default: all)")
    ap.add_argument("--status", action="store_true", help="only show what is running")
    ap.add_argument("--firmware", type=Path, default=FIRMWARE)
    a = ap.parse_args()
    known = load_speakers()
    targets = {n: known.get(n, [n]) for n in a.speaker} or known
    if not targets:
        sys.exit("No speakers yet. Set one up with setup_board.py, or give an IP address.")
    image = a.firmware.read_bytes()
    current = app_version(image)
    failed = False
    for name, addresses in targets.items():
        print(name, flush=True)
        try:
            if a.status:
                with connect(name, addresses) as s:
                    new = "current" if s.version == current else "update available"
                    print(f"  {new}, {'playing' if s.playing else 'idle'} ({s.version[:8]}, {s.slot})")
                    print("  " + describe(s.health))
            else:
                print(f"  {update(name, addresses, image, update_key())}")
        except Failed as e:
            failed = True
            print(f"  FAILED: {e}")
    sys.exit(failed)


if __name__ == "__main__":
    main()
