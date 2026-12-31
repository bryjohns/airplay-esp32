# Tools for the ESP32-C3 speaker

The Python tools need `pip install -r requirements.txt`.

| File | What it does |
| --- | --- |
| `build.sh` | Builds the firmware. Needs ESP-IDF |
| `publish_release.py` | Builds, signs and publishes a release. Speakers install it within a day |
| `setup_board.py` | Installs `firmware/` over USB and saves the name and Wi-Fi, or with `--phone-setup` only the name |
| `update_speakers.py` | Installs `firmware/` over Wi-Fi on speakers that `setup_board.py` set up. `--status` shows their signal, lost packets and memory |
| `airplay_send.py` | Plays a file on a speaker the way an iPhone does. `--freeze 1.5` tests network freezes, `--loss 5` loses 5% of live packets, `--stall 1.2` delivers live packets late, `--pause` tests pausing |
| `serial_log.py` | Saves a board's log over USB: port, seconds, output file |
| `check_recording.py` | Looks for gaps, clicks and noise in a recording of test tones |

`firmware/` needs `airplay2-receiver.bin`, `bootloader.bin`, `partition-table.bin` and `ota_data_initial.bin` from a
build. `update.key` and `release.key` are secrets and stay out of the repository.

**Two ways a phone sends music.** Some apps send it ahead of time (AAC, "buffered"), others live (ALAC, 2 seconds
ahead). Live music needs more memory than the C3 has, so `main/audio/pcm_pack.c` packs it to about 30% of its size
while it waits, and `main/audio/alac_stereo16.c` decodes it fast enough to catch up after a Wi-Fi dropout. Test live
with an `.alac` file and buffered with an `.aac` file.
