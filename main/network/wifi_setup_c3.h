// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * Open a hotspot with a page for choosing the Wi-Fi network and the speaker's
 * name. Never returns: it restarts once they are saved, when a saved network
 * that was missing is back, or after five minutes without a phone if there is
 * a saved network to try again.
 */
void wifi_setup_run(void);
