#!/bin/bash
# Builds the ESP32-C3 firmware: build-board/airplay2-receiver.bin
cd "$(dirname "$0")/.." || exit 1
command -v idf.py >/dev/null || . "${IDF_PATH:-$HOME/esp/esp-idf}/export.sh" >/dev/null 2>&1
if [ ! -f build-board/build.ninja ]; then
  idf.py -B build-board -DIDF_TARGET=esp32c3 -DSDKCONFIG=build-board/sdkconfig \
    -DSDKCONFIG_DEFAULTS="config/sdkconfig.defaults;config/sdkconfig.defaults.esp32c3" \
    reconfigure >build-board.log 2>&1 || { tail -25 build-board.log; exit 1; }
fi
ninja -C build-board all >build-board.log 2>&1
rc=$?
grep -E "error:|warning:|undefined reference|overflowed|will not fit" build-board.log | sort -u | head -40
echo "BUILD rc=$rc"
exit $rc
