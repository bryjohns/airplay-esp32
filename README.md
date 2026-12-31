# airplay-esp32

[![Latest release](https://img.shields.io/github/v/release/bryjohns/airplay-esp32)](https://github.com/bryjohns/airplay-esp32/releases/latest)
[![CI](https://github.com/bryjohns/airplay-esp32/actions/workflows/ci.yml/badge.svg)](https://github.com/bryjohns/airplay-esp32/actions/workflows/ci.yml)

Add AirPlay 2 to an amplifier or powered speakers for about $7, shipping included. This firmware runs on an ESP32-C3 SuperMini connected to a purple GY-PCM5102 sound board.

The idea is a speaker you can give away. Whoever gets it sets it up from their phone, with no computer, app or account.

- **Someone gave you a speaker?** Go straight to [Install](#install). That's all you need.
- **Making one?** Start with [Build](#build). You don't need to have used an ESP32 before.

## Build

### What you need

- ESP32-C3 SuperMini, about $3.50
- GY-PCM5102 sound board (the purple one), about $3.45
- An amplifier or powered speakers with a line or AUX input

Prices include shipping, as of December 2026.

### Wiring

![The front of both boards, with six coloured wires drawn between them](c3/images/wiring.jpg)

| Sound board | ESP32-C3 |
| --- | --- |
| VIN | 5V |
| GND | G |
| LCK | 5 |
| DIN | 6 |
| BCK | 7 |
| SCK | G |

GND and SCK share the single G pin. On the back of the sound board, LCK is labelled LRCK. It's the same pin.

### Solder bridges

Many sound boards arrive without these bridges and stay silent until you set them.

On the back of the sound board there are four groups of three small pads, marked H1L to H4L. In each group, join the middle pad to one side, H or L:

| Group | Join the middle pad to |
| --- | --- |
| 1 | L |
| 2 | L |
| 3 | **H** |
| 4 | L |

![The back of the sound board, with the pads to join boxed in green and orange](c3/images/bridges.jpg)

### Put the firmware on

This replaces the firmware on the ESP32 and erases its settings.

#### Let an AI do it

Plug the ESP32 into your computer with a USB data cable. Then give this prompt to an AI that can run commands on your computer, such as Claude Code or Codex:

```text
Install the airplay-esp32 firmware on the ESP32-C3 board that is plugged into this computer over USB.

1. In a temporary folder, make a Python virtual environment and install esptool 5 or newer in it. If Python is missing, ask me before you install it.
2. Find the board's serial port. If you see more than one possible board, ask me which one to use. Check with esptool that it is an ESP32-C3, and stop if it isn't.
3. Download https://github.com/bryjohns/airplay-esp32/releases/latest/download/esp32c3-full.bin
4. Tell me that this erases everything on the board, and wait for my OK.
5. With that esptool, run: esptool --chip esp32c3 --port PORT write-flash 0x0 esp32c3-full.bin
6. If esptool can't connect, ask me to unplug the board, hold its BOOT button while plugging it back in, and let go. Then find the port again and retry.
7. Delete the temporary folder, also if we stop early. When the firmware is on, tell me to unplug the board and follow https://github.com/bryjohns/airplay-esp32#install

Don't change anything else on this computer.
```

#### Or do it yourself

1. Download `esp32c3-full.bin` from the [latest release](https://github.com/bryjohns/airplay-esp32/releases/latest).
2. Connect the ESP32 to your computer with a USB data cable.
3. Install [Python](https://www.python.org/downloads/) 3.10 or newer if you need it. Open a terminal in the folder with your download and run these commands. On a Mac, use `python3` in both.

   ```
   python -m pip install --upgrade esptool
   python -m esptool --chip esp32c3 write-flash 0x0 esp32c3-full.bin
   ```

   If esptool can't connect, unplug the board. Hold BOOT while you plug it back in, then let go and run the second command again.

4. When esptool finishes, unplug the board. Continue with [Install](#install) when you're ready to set it up.

## Install

You need your phone and your Wi-Fi password. The speaker only works with 2.4 GHz Wi-Fi. To play music on it you'll want an iPhone or iPad, since Android phones have no AirPlay of their own.

Run an audio cable from the speaker's 3.5 mm output to the **line** or **AUX** input on your amplifier or powered speakers. The output isn't made to drive headphones. A microphone input is too sensitive and distorts from about half volume.

The setup network has no password, so choose a place where you trust the people nearby.

1. Plug the speaker into USB power. In your phone's Wi-Fi settings, join the network called **Speaker Setup** followed by four characters. It can take a minute to show up. A setup page opens by itself. If it doesn't, open `http://192.168.4.1` in your browser.

2. Give the speaker a name, choose your Wi-Fi, type its password and tap **Connect**.

   <img src="c3/images/setup-page.png" width="300" alt="The setup page, with fields for the speaker's name, which side it plays, your Wi-Fi and its password, and a Connect button">

3. Put your phone back on the same Wi-Fi as the speaker. After about 30 seconds, play something, open **Control Center**, tap AirPlay and pick your speaker. Don't pick it from Spotify's own speaker list, which can connect without any sound.

**If the speaker can't join your Wi-Fi,** wait about a minute, then rejoin **Speaker Setup** and check the message on the setup page.

**To change the name or Wi-Fi later,** hold the small button marked BOOT for 3 seconds while the speaker is on, then let go. Rejoin **Speaker Setup** to make your changes. Don't hold BOOT while plugging in. That's for installing firmware.

### Stereo pair

With two speakers, set one to **Left side only** and the other to **Right side only** under "This speaker plays", then select both in the AirPlay list. Each side has been tested on a single speaker, but two together haven't been tried yet.

## What has been tested

All of this was on one ESP32-C3 SuperMini with a PCM5102, playing from an iPhone and an iPad:

- Spotify, Pandora, Amazon Music and Plexamp
- 16-bit stereo at 44.1 kHz, in both ALAC and AAC (two audio formats)
- The iPhone and iPad taking the speaker over from each other
- Setup from a phone, renaming, automatic updates, and left-only or right-only
- Timing within 2 ms of the phone's clock, measured on one speaker over several restarts

On poor Wi-Fi, the speaker asks again for anything that got lost and catches up after short dropouts.

**Not tested yet:** two of these speakers playing together, or one alongside a HomePod.

## Updates

About once a day, when nobody's connected over AirPlay, the speaker asks GitHub for the latest release. If it's newer, the speaker checks its signature and installs it. If the new version won't start, the previous one takes its place. The speaker never updates during playback. It sends nothing about you or what you play.

If you build your own version, a newer official release can replace it unless you change `RELEASES` and `RELEASE_KEY` in `main/network/update_online_c3.c`.

## Have a different board?

This project is based on [rbouteiller/airplay-esp32](https://github.com/rbouteiller/airplay-esp32), which does much more on boards with PSRAM (extra memory): Bluetooth, displays, equalizers and ready-made amplifier boards. If you have one of those, start there.

The code for other ESP32 boards with PSRAM is still here, but I haven't tested it. Follow the [original instructions](https://github.com/rbouteiller/airplay-esp32#quick-start). The pages in `docs/` are also the original project's, and don't cover the C3.

## How it fits on such a small chip

Every other ESP32 project I found needs PSRAM for AirPlay 2. This one fits in the C3's own 400 KB.

An iPhone sends music in one of two ways. Some apps send it ahead of time as AAC, so the speaker keeps it compressed and unpacks only the next tenth of a second.

Others send it live as ALAC, two seconds ahead, one packet every 8 ms. Unpacked, those two seconds would be about 350 KB, nearly all the chip's memory. So the speaker decodes each packet, packs it again to about 30% of its size, and unpacks it just before playing. The decoder written for this chip is fast enough to do that and still catch up after a dropout.

The two ways never run at once, so they share the same memory. The code is in `main/audio`: `pcm_pack.c`, `alac_stereo16.c` and `audio_timeline.c`.

## Features removed to make it fit

- **Classic AirPlay (AirPlay 1).** Some older devices and Windows apps only support AirPlay 1 and can't play to this speaker.
- **Playback buttons.** Play, pause and skip from your phone.
- **Displays.** There's no screen to show song titles.
- **Equalizer.** There's no bass or treble adjustment.
- **Web page for settings.** You change settings on the setup page instead.
- **Sendspin and wired network.** It plays AirPlay over Wi-Fi, and that's it.

The C3 doesn't have the hardware for the Bluetooth and USB audio features in the [original project](https://github.com/rbouteiller/airplay-esp32).

## Building from source

You'll need ESP-IDF 6.1 or newer.

```sh
git clone --recursive https://github.com/bryjohns/airplay-esp32.git
cd airplay-esp32
c3/build.sh
```

Developer tools are described in [c3/README.md](c3/README.md). To get classic AirPlay back, set `CONFIG_AIRPLAY_CLASSIC=y`.

## Problems?

[Open an issue](https://github.com/bryjohns/airplay-esp32/issues) and say which phone, app and version you used, and what you heard. For a log, connect the speaker over USB. From the repository folder, run `python c3/serial_log.py PORT SECONDS FILE` (see [requirements](c3/README.md)).

## Thank you

How much of Shairport Sync could run on an ESP32? That's where this project started.

- **[Shairport Sync](https://github.com/mikebrady/shairport-sync)** by Mike Brady is the open-source AirPlay speaker this project learned from. Keeping time and asking again for lost packets follow Shairport Sync and its companion, [nqptp](https://github.com/mikebrady/nqptp).
- **[airplay-esp32](https://github.com/rbouteiller/airplay-esp32)** by Rémi Bouteiller, Emlyn Bolton and contributors brought AirPlay 2 to the ESP32. Most of the code here is theirs, and their full history is in this repository. It also includes later fixes by Harrison Sand, Emlyn Bolton and havnak.
- **[airplay2-receiver](https://github.com/openairplay/airplay2-receiver)** by the openairplay project shows how the AirPlay 2 protocol works in Python.
- **[squeezelite-esp32](https://github.com/sle118/squeezelite-esp32)** helped the original project support several sound boards.

## License

Copyright © 2026 Rémi Bouteiller and the airplay-esp32 contributors.

Licensed under [GPL-3.0-or-later](LICENSE), with an [exception](LICENSE-EXCEPTION) for Espressif's binary components. [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md) lists the rest. If you give someone a speaker, the license entitles them to the source code. [Section 6](LICENSE#L245) explains how to provide it.

This was written with a lot of help from AI coding tools, and tested on real hardware.

Not affiliated with Apple. AirPlay is a trademark of Apple Inc.
