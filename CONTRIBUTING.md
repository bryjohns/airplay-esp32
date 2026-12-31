# Contributing

## Licensing of contributions

airplay-esp32 is GPL-3.0-or-later. Contributions are accepted on the same terms — inbound
equals outbound — so by opening a pull request you license your changes under
GPL-3.0-or-later and agree that they may be distributed with the Espressif binary
component exception in [LICENSE-EXCEPTION](LICENSE-EXCEPTION). You keep the copyright on
what you write.

Please sign off your commits with `git commit -s` to certify that you have the right to
submit them under [the Developer Certificate of Origin](https://developercertificate.org/),
and start new C and H files with the SPDX header used throughout the tree:

```c
// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later
```

Do not paste in code from projects whose license is incompatible with the GPL, and say
where the code came from when you bring in code that is compatible, so it can be recorded
in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## Branches

Open pull requests against `main`. It is what the next release is built from, and speakers install releases by
themselves, so say on which board you tried your change.

Changes that have nothing to do with the ESP32-C3 usually belong in the
[original project](https://github.com/rbouteiller/airplay-esp32), where more people can use them.

## Formatting

This project uses `clang-format` 22.1.4 for C and header files. Use the pinned
development dependency so local formatting matches CI:

```sh
python3 -m pip install --user -r requirements-dev.txt
scripts/format.sh
```

To check formatting without changing files:

```sh
scripts/format.sh --check
```
