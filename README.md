# airplay-esp32

AirPlay 2 speakers from cheap ESP32 boards. This project is based on
[rbouteiller/airplay-esp32](https://github.com/rbouteiller/airplay-esp32) and makes it run on boards **without
extra memory (PSRAM)**, starting with the ESP32-C3. The goal is a speaker that anyone can set up from a phone,
that plays in sync with other AirPlay speakers, and that keeps itself up to date.

| Board | State |
| --- | --- |
| ESP32-C3 "SuperMini" with a PCM5102 DAC | Works. Installs, sets up and updates as described here |
| ESP32, S2, S3, C5 and P4 boards with PSRAM | The original project's code, still here. Use [its instructions](https://github.com/rbouteiller/airplay-esp32#quick-start) |

## Build a speaker

You need an ESP32-C3 SuperMini, a purple GY-PCM5102 board, and an amplifier or powered speakers.

| GY-PCM5102 | ESP32-C3 |
| --- | --- |
| VIN | 5V |
| GND | G |
| LCK | 5 |
| DIN | 6 |
| BCK | 7 |
| SCK | G |

Install the newest firmware over USB. This erases the board:

1. Download `esp32c3-full.bin` from the [latest release](https://github.com/bryjohns/airplay-esp32/releases/latest).
2. Run `pip install esptool`, then `esptool --chip esp32c3 write-flash 0x0 esp32c3-full.bin`.
3. Unplug the board and plug it in again.

## Set it up from a phone

1. Join the Wi-Fi network called **Speaker Setup** followed by four characters. A page opens. If it does not, go to
   `http://192.168.4.1`.
2. Name the speaker, choose your Wi-Fi and type its password. Only 2.4 GHz networks work.
3. About 30 seconds later the speaker is in the AirPlay list.

If the speaker cannot join, the setup network comes back after about a minute, and the page says why. To change the
Wi-Fi later, hold the BOOT button for 3 seconds and let go. The setup network has no password, so set speakers up
where you trust the people nearby.

## Updates

Once a day, while no phone is connected, the speaker asks GitHub for the latest release of this repository and
installs it if it is newer. Releases are signed, and a version that does not start is replaced by the one before.
Nothing about you or your music is sent.

If you build your own version, change `RELEASES` and `RELEASE_KEY` in `main/network/update_online_c3.c`.

## Build from source

With ESP-IDF 6.1 or newer: `git clone --recursive`, then `c3/build.sh`. The tools for developing and testing are
described in [c3/README.md](c3/README.md). The classic AirPlay protocol is left out of the C3 build to save memory;
`CONFIG_AIRPLAY_CLASSIC=y` brings it back.

## Credits and license

Copyright © 2026 Rémi Bouteiller and the airplay-esp32 contributors. The full history of the original project is in
this repository. It builds on [Shairport Sync](https://github.com/mikebrady/shairport-sync) and
[openairplay/airplay2-receiver](https://github.com/openairplay/airplay2-receiver).

GPL-3.0-or-later, see [LICENSE](LICENSE), with an [exception](LICENSE-EXCEPTION) for Espressif's binary components.
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) lists the rest. If you give someone a speaker, the license entitles
them to the source code: pointing them to this page is enough.

Not affiliated with Apple. AirPlay is a trademark of Apple Inc.
