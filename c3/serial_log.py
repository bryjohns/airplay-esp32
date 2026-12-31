import sys
import time

import serial

port, secs, out = sys.argv[1], float(sys.argv[2]), sys.argv[3]
s = serial.serial_for_url(port, 115200, timeout=1, do_not_open=True)
s.dtr = s.rts = False
s.open()
e = time.time() + secs
with open(out, "w", encoding="utf-8") as f:
    while time.time() < e:
        l = s.readline().decode("utf-8", "replace").rstrip()
        if l:
            f.write(f"{time.time():.2f} {l}\n")
            f.flush()
