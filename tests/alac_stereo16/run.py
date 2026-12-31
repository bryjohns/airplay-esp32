#!/usr/bin/env python3
"""Compare the 16-bit stereo ALAC decoder with the reference Apple published.

Needs a C and C++ compiler and a copy of https://github.com/macosforge/alac:
    python3 tests/alac_stereo16/run.py PATH_TO_ALAC [more .raw or .alac files]
A .raw file is 16-bit stereo; an .alac file is packets, each after its length.
"""

import math, random, struct, subprocess, sys, tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
AUDIO = HERE.parents[1] / "main/audio"
CODEC = Path(sys.argv[1]) / "codec"
SAN = ["-g", "-O1", "-fsanitize=address,undefined"]
random.seed(1)

SIGNALS = {
    "noise": lambda i: (random.randint(-32768, 32767), random.randint(-32768, 32767)),
    "square": lambda i: (32767, -32768) if i // 50 % 2 else (-32768, 32767),
    "quiet": lambda i: (
        random.choice([0, 0, 0, 0, 0, 1, -1]) if i // 3000 % 2 else 0,
        random.choice([0] * 40 + [1]),
    ),
    "bursts": lambda i: (
        20000 * math.sin(i / 9) * (i // 700 % 3 == 0),
        15000 * math.sin(i / 7 + 1) * (i // 900 % 2),
    ),
    "silence": lambda i: (0, 0),
}
with tempfile.TemporaryDirectory(prefix="alac-tests-") as temporary:
    build = Path(temporary)
    files = []
    for name, signal in SIGNALS.items():
        files.append(build / f"{name}.raw")
        files[-1].write_bytes(
            b"".join(struct.pack("<hh", *(int(v) for v in signal(i))) for i in range(60001))
        )
    subprocess.run(
        [
            "cc",
            "-Wall",
            "-Wextra",
            "-Werror",
            *SAN,
            "-c",
            str(AUDIO / "alac_stereo16.c"),
            "-o",
            str(build / "mine.o"),
        ],
        check=True,
    )
    for c in CODEC.glob("*.c"):
        subprocess.run(
            ["cc", "-O2", "-w", "-fwrapv", "-c", str(c), "-o", str(build / (c.stem + ".o"))],
            check=True,
        )
    subprocess.run(
        [
            "c++",
            "-w",
            *SAN,
            "-I",
            str(CODEC),
            "-I",
            str(AUDIO),
            str(HERE / "compare_with_apple.cpp"),
            *map(str, CODEC.glob("*.cpp")),
            *map(str, build.glob("*.o")),
            "-o",
            str(build / "test"),
        ],
        check=True,
    )
    subprocess.run([str(build / "test"), *map(str, files), *sys.argv[2:]], check=True)
    print("all passed")
