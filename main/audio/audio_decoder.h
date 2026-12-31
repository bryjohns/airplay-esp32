// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"

#include "audio_receiver.h"

typedef struct audio_decoder audio_decoder_t;

typedef struct {
  audio_format_t format;
} audio_decoder_config_t;

typedef struct {
  int channels;
} audio_decode_info_t;

/* Memory set aside for the AAC decoder on boards without PSRAM.  A realtime
 * stream, which has no use for that decoder, may borrow it. */
#ifdef CONFIG_SPIRAM
static inline void audio_decoder_block_reserve(void) {
}
static inline uint8_t *audio_decoder_block_borrow(size_t *bytes) {
  (void)bytes;
  return NULL;
}
static inline void audio_decoder_block_return(void) {
}
#else
void audio_decoder_block_reserve(void);
uint8_t *audio_decoder_block_borrow(size_t *bytes);
void audio_decoder_block_return(void);
#endif

audio_decoder_t *audio_decoder_create(const audio_decoder_config_t *config);
void audio_decoder_destroy(audio_decoder_t *decoder);
int audio_decoder_decode(audio_decoder_t *decoder, const uint8_t *input,
                         size_t input_len, int16_t *output,
                         size_t output_capacity_samples,
                         audio_decode_info_t *info);

bool audio_decoder_is_aac(const audio_decoder_t *decoder);
bool audio_decoder_is_alac(const audio_decoder_t *decoder);
