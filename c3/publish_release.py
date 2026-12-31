#!/usr/bin/env python3
"""Build, sign and publish the version in version.txt as a GitHub release.

  python c3/publish_release.py --key release.key      or --key - to read it from standard input

Speakers with an older version install it within a day, so test it on a real speaker first.
"""

import argparse
import hashlib
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build-board"
CHIP = "esp32c3"
SLOT_BYTES = 0x1E0000


def run(*command):
    r = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"{' '.join(map(str, command[:3]))} failed:\n{r.stdout[-2000:]}{r.stderr[-2000:]}")
    return r.stdout.strip()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("--key", required=True)
    ap.add_argument("--notes", default="")
    ap.add_argument("--dry-run", action="store_true", help="everything but publishing")
    a = ap.parse_args()
    key_hex = sys.stdin.read() if a.key == "-" else Path(a.key).read_text()
    key = Ed25519PrivateKey.from_private_bytes(bytes.fromhex(key_hex.strip()))

    version = (ROOT / "version.txt").read_text().strip()
    commit = run("git", "rev-parse", "HEAD")
    run("git", "checkout", "dependencies.lock")  # a build writes its chip into it
    if run("git", "status", "--porcelain"):
        sys.exit("Commit your changes first.")
    run("git", "fetch", "origin", "main")
    if commit != run("git", "rev-parse", "origin/main"):
        sys.exit("The release must be what is on main. Push first.")

    print(run("bash", "c3/build.sh"))
    image = (BUILD / "airplay2-receiver.bin").read_bytes()
    built = image[48:80].rstrip(b"\0").decode()
    if built != f"{version}-g{run('git', 'rev-parse', '--short', 'HEAD')}":
        sys.exit(f"The build calls itself {built}. Delete build-board and try again.")
    if len(image) > SLOT_BYTES:
        sys.exit("The image does not fit.")

    public = ", ".join(f"0x{b:02X}" for b in key.public_key().public_bytes_raw())
    source = (ROOT / "main/network/update_online_c3.c").read_text()
    if public not in " ".join(source.split()):
        sys.exit("This key does not match RELEASE_KEY: no speaker would accept the release.")
    text = f"{CHIP} {version} {len(image)} {hashlib.sha256(image).hexdigest()}"
    text += f" {key.sign(text.encode()).hex()}\n"

    with tempfile.TemporaryDirectory() as folder:
        out = Path(folder)
        (out / f"{CHIP}.bin").write_bytes(image)
        (out / f"{CHIP}.txt").write_text(text)
        flash_args = (BUILD / "flash_args").read_text().split()
        merged = [BUILD / x if x.endswith(".bin") else x for x in flash_args]
        run(
            *(sys.executable, "-m", "esptool", "--chip", CHIP, "merge-bin"),
            *("-o", out / f"{CHIP}-full.bin", *merged),
        )
        files = sorted(out.iterdir())
        for f in files:
            print(f"{f.name}: {f.stat().st_size} bytes")
        if a.dry_run:
            return
        notes = f"{a.notes}\n\nSource: this repository at tag `v{version}`, under GPL-3.0-or-later."
        # A draft until every file is there, as speakers may look at any moment.
        repo = re.search(r"github\.com/([^/]+/[^/]+)/releases", source)[1]
        release = (f"v{version}", "--repo", repo)
        run("gh", "release", "create", *release, *files, "--draft", "--target", commit, "--notes", notes.strip())
        run("gh", "release", "edit", *release, "--draft=false", "--latest")
    print(f"Published v{version}")


if __name__ == "__main__":
    main()
