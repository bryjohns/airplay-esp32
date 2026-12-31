"""Set up a speaker over USB: install the firmware and save its Wi-Fi details.

  python setup_board.py --name Kitchen --ssid "My Wi-Fi"
  python setup_board.py --name Kitchen --phone-setup    choose the Wi-Fi later, on a phone
  python setup_board.py --firmware-only     reinstall, keep the saved settings

Asks for the Wi-Fi password, or reads it from --password-file.
"""

import argparse
import csv
import getpass
import re
import secrets
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import serial
from serial.tools import list_ports

from update_speakers import HERE, KEY_FILE, remember_speaker, update_key

C3_USB = (0x303A, 0x1001)
NVS_OFFSET, NVS_SIZE = 0x9000, 0x4000
IMAGES = {
    0x0: "bootloader.bin",
    0x8000: "partition-table.bin",
    0xD000: "ota_data_initial.bin",
    0x10000: "airplay2-receiver.bin",
}
PLAYS = ["both", "left", "right"]  # in the order of audio_channel_mode_t
# Codes from esp_wifi_types_generic.h
REASONS = {
    201: "cannot find that Wi-Fi name (the C3 only sees 2.4 GHz networks)",
    15: "the Wi-Fi password looks wrong",
    204: "the Wi-Fi password looks wrong",
    202: "the router refused the login, check the password",
    210: "the router's security type is not supported",
    211: "the router's security is too old (it needs WPA2 or WPA3)",
}


def find_port():
    ports = [p.device for p in list_ports.comports() if (p.vid, p.pid) == C3_USB]
    if len(ports) == 1:
        return ports[0]
    if ports:
        sys.exit(f"Several boards are plugged in ({', '.join(ports)}). Choose one with --port.")
    sys.exit(
        "No ESP32-C3 found. Use a USB cable that carries data. If that does not help,\n"
        "hold the BOOT button while you plug the board in, then run this again."
    )


def check_details(name, ssid, password):
    if not 1 <= len(name.encode()) <= 63:
        sys.exit("The speaker name must be 1 to 63 bytes long.")
    if ssid is None:
        return
    if not 1 <= len(ssid.encode()) <= 32:
        sys.exit("The Wi-Fi name must be 1 to 32 bytes long.")
    if password and not (8 <= len(password.encode()) <= 63 or re.fullmatch("[0-9a-fA-F]{64}", password)):
        sys.exit("A Wi-Fi password is 8 to 63 characters long.")


def make_settings(folder, name, ssid, password, plays, key):
    """Build the settings partition the firmware reads at boot."""
    rows = [
        ("key", "type", "encoding", "value"),
        ("airplay", "namespace", "", ""),
        ("device_name", "data", "string", name),
        ("update_key", "data", "hex2bin", key.hex()),
        ("chan_mode", "data", "u8", PLAYS.index(plays)),
    ]
    if ssid:
        rows.append(("wifi_ssid", "data", "string", ssid))
    if password:
        rows.append(("wifi_pass", "data", "string", password))
    source, image = Path(folder, "settings.csv"), Path(folder, "settings.bin")
    with source.open("w", newline="", encoding="utf-8") as f:
        csv.writer(f).writerows(rows)
    r = subprocess.run(
        [
            sys.executable,
            "-X",
            "utf8",
            "-m",
            "esp_idf_nvs_partition_gen",
            "generate",
            source,
            image,
            hex(NVS_SIZE),
        ],
        capture_output=True,
        text=True,
    )
    if r.returncode or not image.exists():
        sys.exit("Could not build the settings image.")  # its output may hold the password
    return image


def flash(port, files):
    args = [str(x) for offset, path in files.items() for x in (hex(offset), path)]
    r = subprocess.run(
        [
            sys.executable,
            "-m",
            "esptool",
            "--chip",
            "esp32c3",
            "--port",
            port,
            "--baud",
            "460800",
            "write-flash",
            "--flash-mode",
            "dio",
            "--flash-size",
            "4MB",
            "--flash-freq",
            "80m",
            *args,
        ]
    )
    if r.returncode:
        sys.exit("Installing failed. Hold the BOOT button while you plug the board in, then try again.")


def open_log(port):
    link = serial.serial_for_url(port, 115200, timeout=1, do_not_open=True)
    link.dtr = link.rts = False  # these lines can reset the chip
    link.open()
    return link


def watch_boot(port, phone_setup=False, seconds=90):
    """Follow the log until the speaker is ready. Returns its addresses, or its set-up network."""
    ip, host, reason, link, end = None, None, None, None, time.time() + seconds
    while time.time() < end:
        try:
            link = link or open_log(port)
            line = link.readline().decode("utf-8", "replace")
        except (OSError, serial.SerialException):
            if link:
                link.close()
            link = None  # the USB port drops for a moment when the chip restarts
            time.sleep(0.3)
            continue
        if m := re.search(r"Got IP: ([\d.]+)", line):
            ip = m[1]
            print(f"  on Wi-Fi at {ip}")
        elif m := re.search(r"Not connected: reason (\d+)", line):
            if int(m[1]) != reason:
                reason = int(m[1])
                print(f"  not on Wi-Fi yet: {REASONS.get(reason, f'reason {reason}')}")
        elif m := re.search(r"mDNS hostname: (\S+\.local)", line):
            host = m[1]
        elif m := re.search(r'WIFI SETUP: join "(.+)"', line):
            if phone_setup:
                return m[1]
            sys.exit(f'The speaker is not on Wi-Fi. Run this again, or join "{m[1]}" with a phone.')
        elif "AIRPLAY READY" in line or "MEM running" in line:  # the second repeats
            return [a for a in (host, ip) if a]
    sys.exit(
        "The speaker is installed but did not get ready in time. "
        "Fix the problem shown above and run this again."
    )


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--name", help="speaker name shown on your phone, different for each speaker")
    ap.add_argument("--ssid", help="Wi-Fi name (2.4 GHz)")
    ap.add_argument("--password-file", type=Path)
    ap.add_argument("--plays", choices=PLAYS, default="both", help="one side only, for a stereo pair")
    ap.add_argument("--phone-setup", action="store_true", help="leave the Wi-Fi to be chosen on a phone")
    ap.add_argument("--firmware-only", action="store_true")
    ap.add_argument("--firmware", type=Path, default=HERE / "firmware", help=argparse.SUPPRESS)
    ap.add_argument("--port")
    a = ap.parse_args()

    files = {offset: a.firmware / f for offset, f in IMAGES.items()}
    if missing := [str(p) for p in files.values() if not p.exists()]:
        sys.exit(f"Missing firmware files: {', '.join(missing)}")
    port = a.port or find_port()

    with tempfile.TemporaryDirectory() as folder:
        if not a.firmware_only:
            name = a.name or input("Speaker name: ").strip()
            ssid = password = None
            if not a.phone_setup:
                ssid = a.ssid or input("Wi-Fi name: ").strip()
                password = (
                    a.password_file.read_text("utf-8").rstrip("\r\n")
                    if a.password_file
                    else getpass.getpass("Wi-Fi password (empty if none): ")
                )
            check_details(name, ssid, password)
            if not KEY_FILE.exists():
                KEY_FILE.write_text(secrets.token_hex(32))
            files[NVS_OFFSET] = make_settings(folder, name, ssid, password, a.plays, update_key())
        print(f"Installing on {port}", flush=True)
        flash(port, files)
    print("Starting the speaker", flush=True)
    addresses = watch_boot(port, a.phone_setup)
    if a.phone_setup:
        print(f'Ready. Join "{addresses}" on a phone: a page opens to choose the Wi-Fi.')
        return
    if not a.firmware_only:
        if not addresses:
            sys.exit("The speaker is running, but its address was missed. Run this again.")
        remember_speaker(name, addresses)
    print("Ready. It should now show up in the AirPlay list on your phone.")


if __name__ == "__main__":
    main()
