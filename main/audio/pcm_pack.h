// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdint.h>

/* Packs one realtime packet of 16-bit stereo into under a third of its size:
 * a sender runs 2 s ahead, 350 KB of PCM, which a board without PSRAM cannot
 * hold.  Each block stands alone, so packets may arrive in any order. */
#define PCM_PACK_SAMPLES 352
#define PCM_PACK_BYTES   428
#define PCM_PACK_ORDER   8
#define PCM_PACK_STEPS   9

typedef struct {
  int8_t refl[PCM_PACK_ORDER];
  uint8_t step[PCM_PACK_STEPS];
  int8_t code[PCM_PACK_SAMPLES];
} pcm_pack_channel_t;

/* One predictor of every order, for the first samples of a block, which have
 * less history. */
typedef struct {
  int16_t a[PCM_PACK_ORDER + 1][PCM_PACK_ORDER];
} pcm_pack_predictor_t;

/* Must start zeroed.  Kept apart from the unpacker, so that one task may pack
 * while another unpacks. */
typedef struct {
  int16_t pcm[PCM_PACK_SAMPLES * 2]; // the block to pack
  int16_t x[2][PCM_PACK_ORDER + PCM_PACK_SAMPLES];
  union {
    int32_t scaled[PCM_PACK_SAMPLES];  // while fitting the predictor
    uint32_t from_x[PCM_PACK_SAMPLES]; // while quantizing
  };
  int32_t err[PCM_PACK_ORDER + PCM_PACK_SAMPLES];
  pcm_pack_channel_t ch[2];
  pcm_pack_predictor_t pred;
} pcm_packer_t;

typedef struct {
  int16_t pcm[PCM_PACK_SAMPLES * 2];
  int32_t y[2][PCM_PACK_ORDER + PCM_PACK_SAMPLES];
  pcm_pack_predictor_t pred[2];
} pcm_unpacker_t;

void pcm_pack(pcm_packer_t *packer, uint8_t out[PCM_PACK_BYTES]);
/* A tenth of the work and noisier, for catching up after a dropout. */
void pcm_pack_quick(pcm_packer_t *packer, uint8_t out[PCM_PACK_BYTES]);
void pcm_unpack(pcm_unpacker_t *unpacker, const uint8_t in[PCM_PACK_BYTES]);
