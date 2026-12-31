// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

/* The format is described by Apple's reference decoder,
 * https://github.com/macosforge/alac (Apache 2.0). */

#include "alac_stereo16.h"

#include <stdbool.h>

#define CHANNEL_PAIR  1U
#define SAMPLE_BITS   17 // 16, and one more for a side channel
#define PREFIX_MAX    9U // ones before a value is written out in full
#define MEAN_SHIFT    9
#define MEAN_CLAMP    0xFFFFU
#define ORDER_RUNNING 31U // plain differences instead of a filter

/* The next bits, first bit at the top.  Reading past the end gives zeros and
 * counts them. */
typedef struct {
  uint32_t bits;
  int32_t count;
  const uint8_t *next;
  const uint8_t *end;
  uint32_t missing;
} bits_t;

// Afterwards at least 25 bits are there.
static inline __attribute__((always_inline)) void bits_fill(bits_t *b) {
  while (b->count <= 24) {
    if (b->next < b->end) {
      b->bits |= (uint32_t)*b->next++ << (24 - b->count);
    } else {
      b->missing++;
    }
    b->count += 8;
  }
}

static inline __attribute__((always_inline)) void bits_skip(bits_t *b,
                                                            uint32_t n) {
  b->bits <<= n;
  b->count -= (int32_t)n;
}

// n is 1 to 25.
static uint32_t bits_get(bits_t *b, uint32_t n) {
  bits_fill(b);
  const uint32_t v = b->bits >> (32U - n);
  bits_skip(b, n);
  return v;
}

static inline int32_t sign_extend(int32_t v) {
  return (int32_t)((uint32_t)v << (32 - SAMPLE_BITS)) >> (32 - SAMPLE_BITS);
}

/* One value: a run of ones, a zero, and k bits.  With few enough ones it is
 * ones * (2^k - 1) + bits - 1, where bits 0 and 1 share the shorter code of
 * k - 1 zeros. */
static inline __attribute__((always_inline)) uint32_t
rice_get(bits_t *b, uint32_t k, uint32_t scale, uint32_t full_bits) {
  bits_fill(b);
  uint32_t ones = 0;
  while ((int32_t)b->bits < 0) {
    b->bits <<= 1;
    if (++ones == PREFIX_MAX) {
      b->count -= (int32_t)PREFIX_MAX;
      return bits_get(b, full_bits);
    }
  }
  b->bits <<= 1;
  b->count -= (int32_t)ones + 1;
  if (k == 1U) {
    return ones;
  }
  // k is 1 or more: see alac_stereo16_t.
  // NOLINTNEXTLINE(clang-analyzer-core.BitwiseShift)
  const uint32_t v = b->bits >> (32U - k);
  uint32_t n = ones * scale;
  if (v >= 2U) {
    n += v - 1U;
    bits_skip(b, k);
  } else {
    bits_skip(b, k - 1U);
  }
  return n;
}

static bool residuals_get(bits_t *in, const alac_stereo16_t *d,
                          uint32_t pb_factor, int32_t *out, int32_t samples) {
  bits_t b = *in; // a local copy stays in registers
  const uint32_t pb = d->pb * pb_factor / 4U;
  const uint32_t kb = d->kb;
  uint32_t mean = d->mb;
  uint32_t after_zeros = 0;
  uint32_t log2 = 1; // of mean / 512 + 3; it seldom moves by more than one
  int32_t *const end = out + samples;

  while (out < end) {
    const uint32_t m = (mean >> MEAN_SHIFT) + 3U;
    while ((m >> log2) > 1U) {
      log2++;
    }
    // NOLINTNEXTLINE(clang-analyzer-core.BitwiseShift): m is 3 or more
    while ((m >> log2) == 0U) {
      log2--;
    }
    const uint32_t k = log2 < kb ? log2 : kb;
    const uint32_t coded = rice_get(&b, k, (1U << k) - 1U, SAMPLE_BITS);
    const uint32_t n = coded + after_zeros;
    *out++ = (int32_t)(n >> 1) ^ -(int32_t)(n & 1U); // 0, -1, 1, -2, 2, ...

    mean = coded > MEAN_CLAMP ? MEAN_CLAMP
                              : pb * n + mean - ((pb * mean) >> MEAN_SHIFT);
    after_zeros = 0;

    if (mean < (1U << (MEAN_SHIFT - 2)) && out < end) {
      // Quiet enough that a run of zeros is counted instead.
      uint32_t lead = 24; // leading zeros of mean, at least 25
      while (lead < 32U && (mean >> (31U - lead)) == 0U) {
        lead++;
      }
      const uint32_t kz = lead - 24U + ((mean + 16U) >> 6);
      const uint32_t scale = ((1U << kz) - 1U) & ((1U << kb) - 1U);
      uint32_t zeros = rice_get(&b, kz, scale, 16);
      if (zeros > (uint32_t)(end - out)) {
        return false;
      }
      after_zeros = zeros < 0xFFFFU ? 1U : 0U;
      while (zeros-- > 0U) {
        *out++ = 0;
      }
      mean = 0;
    }
  }
  *in = b;
  return b.missing * 8U <= (uint32_t)b.count;
}

/* Moves the coefficients one step towards what would have predicted better,
 * oldest sample first, until the error is used up. */
static inline __attribute__((always_inline)) void
adapt(int32_t *coef, const int32_t *newest, uint32_t order, uint32_t shift,
      int32_t oldest, int32_t error) {
  if (error > 0) {
    for (uint32_t k = order; k-- > 0U;) {
      const int32_t diff = oldest - newest[-(int32_t)k];
      if (diff > 0) {
        coef[k]--;
        error -= (int32_t)(order - k) * (diff >> shift);
      } else if (diff < 0) {
        coef[k]++;
        error -= (int32_t)(order - k) * (-diff >> shift);
      }
      if (error <= 0) {
        return;
      }
    }
  } else if (error < 0) {
    for (uint32_t k = order; k-- > 0U;) {
      const int32_t diff = oldest - newest[-(int32_t)k];
      if (diff > 0) {
        coef[k]++;
        error -= (int32_t)(order - k) * (-diff >> shift);
      } else if (diff < 0) {
        coef[k]--;
        error -= (int32_t)(order - k) * (diff >> shift);
      }
      if (error >= 0) {
        return;
      }
    }
  }
}

static inline __attribute__((always_inline)) void
predict(int32_t *x, int32_t samples, int32_t *coef, uint32_t order,
        uint32_t shift) {
  const uint32_t half = shift ? 1U << (shift - 1U) : 0U;
  int32_t j = 1;
  for (; j <= (int32_t)order && j < samples; j++) {
    x[j] = sign_extend(x[j] + x[j - 1]);
  }
  for (; j < samples; j++) {
    const int32_t *const newest = &x[j - 1];
    const int32_t oldest = x[j - 1 - (int32_t)order];
    uint32_t sum = half; // unsigned: only a damaged packet overflows it
#pragma GCC unroll 8
    for (uint32_t k = 0; k < order; k++) {
      sum += (uint32_t)coef[k] * (uint32_t)(newest[-(int32_t)k] - oldest);
    }
    const int32_t error = x[j];
    x[j] = sign_extend(error + oldest + ((int32_t)sum >> shift));
    adapt(coef, newest, order, shift, oldest, error);
  }
}

typedef struct {
  uint32_t mode, shift, pb_factor, order;
  int32_t coef[32];
} filter_t;

static void filter_get(bits_t *b, filter_t *f) {
  f->mode = bits_get(b, 4);
  f->shift = bits_get(b, 4);
  f->pb_factor = bits_get(b, 3);
  f->order = bits_get(b, 5);
  for (uint32_t i = 0; i < f->order; i++) {
    f->coef[i] = (int16_t)bits_get(b, 16);
  }
}

static bool channel_get(bits_t *b, const alac_stereo16_t *d, filter_t *f,
                        int32_t *x, int32_t samples) {
  if (!residuals_get(b, d, f->pb_factor, x, samples)) {
    return false;
  }
  if (f->mode != 0U || f->order == ORDER_RUNNING) {
    for (int32_t j = 1; j < samples; j++) {
      x[j] = sign_extend(x[j] + x[j - 1]);
    }
  }
  if (f->order == 8U) {
    predict(x, samples, f->coef, 8, f->shift);
  } else if (f->order == 4U) {
    predict(x, samples, f->coef, 4, f->shift);
  } else if (f->order != 0U && f->order != ORDER_RUNNING) {
    predict(x, samples, f->coef, f->order, f->shift);
  }
  return true;
}

int alac_stereo16_decode(alac_stereo16_t *d, const uint8_t *data, size_t len,
                         int16_t *pcm) {
  // The first channel is worked out in place, to save memory.
  typedef int32_t __attribute__((may_alias)) first_t;
  first_t *const first = (first_t *)pcm;
  int32_t *const second = d->second;

  if (len < 4U) {
    return -1;
  }
  bits_t b = {.next = data, .end = data + len};
  if (bits_get(&b, 3) != CHANNEL_PAIR) {
    return ALAC_STEREO16_OTHER;
  }
  (void)bits_get(&b, 16); // the pair's number, and unused bits
  const bool partial = bits_get(&b, 1) != 0U;
  const uint32_t low_bytes = bits_get(&b, 2);
  const bool verbatim = bits_get(&b, 1) != 0U;
  if (low_bytes != 0U) {
    return ALAC_STEREO16_OTHER;
  }
  int32_t samples = ALAC_STEREO16_SAMPLES;
  if (partial) {
    const uint32_t high = bits_get(&b, 16);
    const uint32_t n = high << 16 | bits_get(&b, 16);
    if (n == 0U || n > ALAC_STEREO16_SAMPLES) {
      return -1;
    }
    samples = (int32_t)n;
  }

  if (verbatim) {
    for (int32_t i = 0; i < samples; i++) {
      pcm[2 * i] = (int16_t)bits_get(&b, 16);
      pcm[2 * i + 1] = (int16_t)bits_get(&b, 16);
    }
    return b.missing * 8U <= (uint32_t)b.count ? samples : -1;
  }

  const uint32_t mix_shift = bits_get(&b, 8);
  const int32_t mix = (int8_t)bits_get(&b, 8);
  filter_t f[2];
  filter_get(&b, &f[0]);
  filter_get(&b, &f[1]);
  if (mix_shift > 31U ||
      !channel_get(&b, d, &f[0], (int32_t *)first, samples) ||
      !channel_get(&b, d, &f[1], second, samples)) {
    return -1;
  }

  for (int32_t i = 0; i < samples; i++) {
    int32_t left = first[i];
    int32_t right = second[i];
    if (mix != 0) {
      left += right - ((mix * right) >> mix_shift);
      right = left - right;
    }
    first[i] =
        (int32_t)((uint32_t)left & 0xFFFFU) | (int32_t)((uint32_t)right << 16);
  }
  return samples;
}
