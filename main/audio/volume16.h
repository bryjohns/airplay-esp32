// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdint.h>

/* Software volume into 16-bit words.  Rounding errors are fed back into the
 * next samples: at a low volume plain rounding sounds gritty, and this moves
 * the error above 15 kHz.  Dither on top adds more hiss than it removes. */

typedef struct {
  int32_t err[2]; // of the last two samples, Q15, newest first
} volume16_t;

static inline int16_t volume16_sample(volume16_t *s, int16_t in, int32_t gain) {
  // 1.346 and -0.697 in Q12, fitted to the threshold of hearing.
  const int32_t shaped = (5513 * s->err[0] - 2855 * s->err[1]) >> 12;
  const int32_t want = (int32_t)in * gain - shaped;
  const int32_t out = (want + (1 << 14)) >> 15;
  s->err[1] = s->err[0];
  s->err[0] = out * (1 << 15) - want; // before clipping, to stay bounded
  return (int16_t)(out > INT16_MAX   ? INT16_MAX
                   : out < INT16_MIN ? INT16_MIN
                                     : out);
}
