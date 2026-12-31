"""Look for gaps, clicks and noise in a recording of test-audio/tones.aac (1000 Hz left, 1500 Hz right).

python check_recording.py file.wav [start second] [length in seconds]
"""

import sys
import wave

import numpy as np

w = wave.open(sys.argv[1])
r = w.getframerate()
start, length = (float(sys.argv[i]) if len(sys.argv) > i else v for i, v in ((2, 0), (3, w.getnframes() / r)))
w.setpos(min(w.getnframes(), int(start * r)))
d = np.frombuffer(w.readframes(int(length * r)), "<i2").reshape(-1, 2) / 32768
db = lambda v: 20 * np.log10(v + 1e-9)
print(f"{len(d) / r:.1f} s, clipped samples {(abs(d) > 0.995).sum()}")
for c, f in ((0, 1000), (1, 1500)):
    x, n = d[:, c], r // 200  # 5 ms windows
    t = np.arange(len(x)) / r
    z = 2 * (x * np.exp(-2j * np.pi * f * t))[: len(x) // n * n].reshape(-1, n).mean(1)
    level = np.median(abs(z))
    on = abs(z) > level / 2
    idx = np.flatnonzero(on)
    a, b = idx[0], idx[-1]
    gaps, i = [], a
    while i < b:
        if not on[i]:
            j = i
            while not on[j]:
                j += 1
            gaps.append(f"{i * 0.005:.2f}s for {(j - i) * 5} ms")
            i = j
        i += 1
    ph = np.unwrap(np.angle(z[a:b]))
    drift = np.polyfit(np.arange(b - a), ph, 1)
    jumps = np.abs(np.diff(ph) - drift[0]) / (2 * np.pi * f) * 1e6
    good = np.flatnonzero(on[a : b - 1] & on[a + 1 : b])
    # noise: a clean 6 s stretch with the tone taken out
    s = x[(a * n + r) : (a * n + 7 * r)]
    h = np.hanning(len(s))
    S = abs(np.fft.rfft(s * h)) ** 2
    F = np.fft.rfftfreq(len(s), 1 / r)
    band = (F > 20) & (F < 20000)
    tone = abs(F - f) < 8
    harm = sum(S[abs(F - f * k) < 8].sum() for k in range(2, 10))
    T = S[tone].sum()
    other = 1500 if f == 1000 else 1000
    print(
        f"{'LR'[c]} {f} Hz: level {db(level):.1f} dB, playing {a * 0.005:.2f}-{b * 0.005:.2f} s, gaps {f'{len(gaps)}: {gaps[:8]}' if gaps else 'none'}, "
        f"largest time jump {jumps[good].max():.0f} us, speed {drift[0] / 0.005 / (2 * np.pi * f) * 1e6:+.0f} ppm, "
        f"noise+distortion {10 * np.log10(S[band & ~tone].sum() / T):.1f} dB, harmonics {10 * np.log10(harm / T):.1f} dB, "
        f"other channel {10 * np.log10(S[abs(F - other) < 8].sum() / T):.1f} dB"
    )
