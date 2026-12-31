// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>

#include "sdkconfig.h"

#ifdef CONFIG_IDF_TARGET_ESP32C3

/** Start the rollback clock if this is the first boot of a new version. */
void update_c3_boot_check(void);

bool update_c3_active(void);

/** Accept updates. A new version that gets this far is kept. */
void update_c3_open(void);

/**
 * Wait for a connection to either port. Serves an update and returns true, or
 * returns false when rtsp_socket is ready to accept.
 * @param end_session Drops the sender once an update is authorised; false if it
 *                    would not go
 */
bool update_c3_wait(int rtsp_socket, bool (*end_session)(void));

#else

static inline void update_c3_open(void) {
}
static inline bool update_c3_wait(int rtsp_socket, bool (*end_session)(void)) {
  (void)rtsp_socket;
  (void)end_session;
  return false;
}

#endif
