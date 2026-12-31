// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The audio path calls this, but the ESP32-C3 build leaves led.c out.
#include "led.h"

void led_audio_feed(const int16_t *pcm, size_t samples) {
  (void)pcm;
  (void)samples;
}
