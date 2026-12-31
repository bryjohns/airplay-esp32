// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"

#ifdef CONFIG_IDF_TARGET_ESP32C3

/** Start the rollback clock if this is the first boot of a new version. */
void update_c3_boot_check(void);

/** Whether an update is being looked for or installed. */
bool update_c3_active(void);

/** Only one update may run: false if there is one already. */
bool update_c3_claim(void);
void update_c3_release(void);

/** Reads up to len bytes of an image. 0 or less gives up. */
typedef int (*update_c3_read_t)(void *from, uint8_t *buf, size_t len);

/** Install an image, for the next start. Returns NULL, or what went wrong. */
const char *update_c3_write(uint32_t size, const uint8_t sha256[32],
                            update_c3_read_t read, void *from);

/** Call often: once a day it looks for a newer release, and installs it. */
void update_c3_look_online(void);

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

static inline bool update_c3_active(void) {
  return false;
}
static inline void update_c3_open(void) {
}
static inline bool update_c3_wait(int rtsp_socket, bool (*end_session)(void)) {
  (void)rtsp_socket;
  (void)end_session;
  return false;
}

#endif
