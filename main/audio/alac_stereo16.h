// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/* Apple Lossless for what AirPlay sends live: 16 bits, two channels, 352
 * frames a packet.  Faster than a decoder for the whole format, so a slow chip
 * catches up sooner after a dropout. */

#include <stddef.h>
#include <stdint.h>

#define ALAC_STEREO16_SAMPLES 352
#define ALAC_STEREO16_OTHER   (-2) // valid, but not a case covered here

typedef struct {
  uint8_t pb, mb, kb;                    // from the stream; kb is 1 to 16
  int32_t second[ALAC_STEREO16_SAMPLES]; // working memory
} alac_stereo16_t;

/* pcm must have room for ALAC_STEREO16_SAMPLES frames and be aligned to 4
 * bytes.  Returns the frames decoded, -1 for a damaged packet, or
 * ALAC_STEREO16_OTHER. */
int alac_stereo16_decode(alac_stereo16_t *d, const uint8_t *data, size_t len,
                         int16_t *pcm);
