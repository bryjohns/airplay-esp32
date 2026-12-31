# airplay-esp32

[![Latest release](https://img.shields.io/github/v/release/bryjohns/airplay-esp32)](https://github.com/bryjohns/airplay-esp32/releases/latest)
[![CI](https://github.com/bryjohns/airplay-esp32/actions/workflows/ci.yml/badge.svg)](https://github.com/bryjohns/airplay-esp32/actions/workflows/ci.yml)

Turn a cheap ESP32-C3 board and a small DAC into an AirPlay 2 speaker. Give it to someone, and they set it up from
their phone: no app, no account, no computer.

- **AirPlay 2 without PSRAM.** Every other ESP32 project we found needs a board with extra memory for AirPlay 2. This
  one fits in the 400 KB of an ESP32-C3. [How?](#how-it-fits-without-psram)
- **Set up from a phone.** The speaker makes its own Wi-Fi network and opens a page to name it and choose your Wi-Fi.
- **Updates itself.** Releases are signed, never installed while music plays, and undone if they do not start.
- **Keeps playing on poor Wi-Fi.** It asks again for lost packets and catches up after short dropouts.

This project is based on [rbouteiller/airplay-esp32](https://github.com/rbouteiller/airplay-esp32), which does much
more on boards that have PSRAM: Bluetooth, displays, equalizers, and many ready-made amplifier boards. If you have
such a board, start there.

## What works

Tested on an ESP32-C3 SuperMini with a PCM5102 DAC and an iPhone:

| | |
| --- | --- |
| Apps | Spotify, Pandora, Amazon Music, Plexamp |
| Formats | ALAC and AAC, 44.1 kHz, 16-bit stereo |
| Setup, renaming, automatic updates | Work |

Not tested yet, or known to be missing:

- **Several speakers at once.** AirPlay 2 groups are built in. A speaker plays within 2 ms of the sender's clock,
  measured on one speaker at several power-ons. Two of these speakers, or one with a HomePod, are still untested.
- **Android.** Android phones have no AirPlay of their own.
- **Other boards.** Only the C3 board above is tested. The code for ESP32, S2, S3, C5 and P4 boards with PSRAM is the
  original project's and is only compiled here. Use
  [its instructions](https://github.com/rbouteiller/airplay-esp32#quick-start). The pages in `docs/` are also from the
  original project and do not cover the C3.

## Build a speaker

You need an ESP32-C3 SuperMini, a purple GY-PCM5102 board, six short wires, and an amplifier or powered speakers.

| GY-PCM5102 | ESP32-C3 |
| --- | --- |
| VIN | 5V |
| GND | G |
| LCK | 5 |
| DIN | 6 |
| BCK | 7 |
| SCK | G |

On the back of the purple board, the solder bridges must be set to **1 L, 2 L, 3 H, 4 L**. Many boards come without
them, and then stay silent.

Connect the DAC's headphone jack to a **line** or **AUX** input. A microphone input is far too sensitive and distorts
from about half volume.

Install the newest firmware over USB. This erases the board:

1. Download `esp32c3-full.bin` from the [latest release](https://github.com/bryjohns/airplay-esp32/releases/latest).
2. Run `pip install esptool`, then `esptool --chip esp32c3 write-flash 0x0 esp32c3-full.bin`.
3. Unplug the board and plug it in again.

## Set it up from a phone

1. Join the Wi-Fi network called **Speaker Setup** followed by four characters. A page opens. If it does not, go to
   `http://192.168.4.1`.
2. Name the speaker, choose your Wi-Fi and type its password. Only 2.4 GHz networks work.
3. About 30 seconds later the speaker is in the AirPlay list.

**Stereo pair:** set one speaker to **Left side only** and another to **Right side only** on that page, then select both
in the AirPlay list. To change this later, open the page again with the BOOT button, as described below.

If the speaker cannot join, the setup network comes back after about a minute, and the page says why. To change the
settings later, hold the BOOT button for 3 seconds and let go. The setup network has no password, so set speakers up
where you trust the people nearby.

## Updates

Once a day, while no phone is connected, the speaker asks GitHub for the latest release of this repository and
installs it if it is newer. Releases are signed, and a version that does not start is replaced by the one before.
Nothing about you or your music is sent.

If you build your own version, change `RELEASES` and `RELEASE_KEY` in `main/network/update_online_c3.c`.

## How it fits without PSRAM

An iPhone sends music in one of two ways. Some apps send it ahead of time as AAC. The speaker keeps it compressed and
unpacks only the next tenth of a second.

Other apps send it live as ALAC, two seconds ahead, one packet every 8 ms. Two seconds of unpacked sound is about 350 KB,
nearly all the memory the chip has. So the speaker decodes each packet, packs it again to about 30% of its size, and
unpacks it just before it plays. A decoder written for this chip is fast enough to do all that and still catch up after
a dropout.

The two ways never run together, so they take turns using the same memory. The code is in
[`main/audio`](main/audio): `pcm_pack.c`, `alac_stereo16.c` and `audio_timeline.c`.

## Build from source

With ESP-IDF 6.1 or newer: `git clone --recursive`, then `c3/build.sh`. The tools for developing and testing are
described in [c3/README.md](c3/README.md). The classic AirPlay protocol is left out of the C3 build to save memory;
`CONFIG_AIRPLAY_CLASSIC=y` brings it back.

## Problems and ideas

Please [open an issue](https://github.com/bryjohns/airplay-esp32/issues). Say which phone, app and version you use, and
what you heard. A log helps most: connect the speaker to a computer over USB and run `c3/serial_log.py`.

## Credits and license

Copyright © 2026 Rémi Bouteiller and the airplay-esp32 contributors. The full history of the original project is in
this repository. It builds on [Shairport Sync](https://github.com/mikebrady/shairport-sync) and
[openairplay/airplay2-receiver](https://github.com/openairplay/airplay2-receiver).

GPL-3.0-or-later, see [LICENSE](LICENSE), with an [exception](LICENSE-EXCEPTION) for Espressif's binary components.
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) lists the rest. If you give someone a speaker, the license entitles
them to the source code: pointing them to this page is enough.

Not affiliated with Apple. AirPlay is a trademark of Apple Inc.
