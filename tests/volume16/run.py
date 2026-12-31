#!/usr/bin/env python3
"""Compare the software volume with plain truncation, on what the ear hears.

Needs a C compiler and numpy.
"""

import subprocess, tempfile
from pathlib import Path

import numpy as np

AUDIO = Path(__file__).resolve().parents[2] / "main/audio"
RATE = 44100
HARNESS = """
#include <stdio.h>
#include <stdlib.h>
#include "volume16.h"
int main(int, char **argv) {
  const int32_t gain = atoi(argv[1]);
  volume16_t state = {0};
  int16_t sample;
  int32_t worst = 0;
  while (fread(&sample, sizeof(sample), 1, stdin) == 1) {
    sample = volume16_sample(&state, sample, gain);
    fwrite(&sample, sizeof(sample), 1, stdout);
    worst = abs(state.err[0]) > worst ? abs(state.err[0]) : worst;
  }
  return worst > 1 << 14;
}
"""


def hearing(f):
    """Sensitivity of the ear by Terhardt's threshold, 1 at 1 kHz."""
    k = np.maximum(f, 30) / 1000
    threshold = 3.64 * k**-0.8 - 6.5 * np.exp(-0.6 * (k - 3.3) ** 2) + 1e-3 * k**4
    return 10 ** ((3.37 - threshold) / 10)


def measure(error, tone):
    """Heard noise and the loudest harmonic of the tone, in dB of full scale."""
    n = len(error)
    power = np.abs(np.fft.rfft((error - error.mean()) * np.hanning(n))) ** 2 * 2 / n**2 / 0.375
    f = np.fft.rfftfreq(n, 1 / RATE)
    harmonics = [power[np.abs(f - tone * k) < 3].sum() for k in (2, 3, 5, 7)]
    return 10 * np.log10([(power * hearing(f)).sum(), max(harmonics)])


with tempfile.TemporaryDirectory(prefix="volume16-tests-") as temporary:
    program = Path(temporary) / "volume16"
    subprocess.run(
        [
            "cc",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=undefined",
            "-fno-sanitize-recover",
            "-I",
            AUDIO,
            "-x",
            "c",
            "-",
            "-o",
            program,
        ],
        input=HARNESS.encode(),
        check=True,
    )

    def volume16(samples, gain):
        out = subprocess.run(
            [program, str(gain)],
            input=samples.astype("<i2").tobytes(),
            capture_output=True,
            check=True,
        ).stdout
        return np.frombuffer(out, "<i2").astype(int)

    t = np.arange(6 * RATE) / RATE
    for level in (-40, -15):
        tone = np.round(32767 * 10 ** (level / 20) * np.sin(2 * np.pi * 997 * t)).astype(int)
        for slider in (0.0625, 0.2, 0.5):
            gain = int(slider**2 * 32768)
            exact = tone * gain / 32768
            old = measure(((tone * gain >> 15) - exact) / 32768, 997)
            new = measure((volume16(tone, gain) - exact) / 32768, 997)
            print(
                f"{level} dB tone, volume {slider:.0%}: noise {old[0]:.0f} -> {new[0]:.0f} dB,"
                f" harmonics {old[1]:.0f} -> {new[1]:.0f} dB"
            )
            assert new[0] < old[0] - 6 and new[1] < -115

    extremes = np.random.default_rng(1).choice([-32768, 32767], len(t))
    assert (np.sign(volume16(extremes, 32767)) == np.sign(extremes)).all()
    print("all passed")
