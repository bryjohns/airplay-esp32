// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pcm_pack.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* Layout: 1 header byte (mid/side flag, bits for the first channel), then for
 * each channel the first sample (16 bits), ORDER reflection coefficients
 * (REFL_BITS each) and STEPS step sizes (6 bits each), then all residuals. */
#define ORDER      PCM_PACK_ORDER
#define REFL_BITS  7
#define STEPS      PCM_PACK_STEPS
#define GROUP      43 // samples per step size; the first group is the warm-up
#define PAIR_BITS  9  // bits for one sample of both channels
#define MIN_BITS   3
#define MAX_BITS   7
#define COEF_SHIFT 11
#define LPC_Q      26  // predictor coefficients while fitting: up to +-32
#define SHAPE      154 // of 256: how closely the noise follows the music
#define COEF_MAX   ((int64_t)(32700 >> COEF_SHIFT) << LPC_Q)
#define STEP_LAST  55 // the largest step

_Static_assert(ORDER + (STEPS - 1) * GROUP == PCM_PACK_SAMPLES,
               "the groups must cover the block");
_Static_assert(8 + 2 * (16 + ORDER * REFL_BITS + STEPS * 6) +
                       (PCM_PACK_SAMPLES - 1) * PAIR_BITS <=
                   PCM_PACK_BYTES * 8,
               "a packed block must fit");

static const uint16_t STEP[64] = {
    1,     2,     3,     4,     5,     6,     7,     8,     10,    11,    13,
    16,    19,    23,    27,    32,    38,    45,    54,    64,    76,    91,
    108,   128,   152,   181,   215,   256,   304,   362,   431,   512,   609,
    724,   861,   1024,  1218,  1448,  1722,  2048,  2435,  2896,  3444,  4096,
    4871,  5793,  6889,  8192,  9742,  11585, 13777, 16384, 19484, 23170, 27554,
    32767, 32767, 32767, 32767, 32767, 32767, 32767, 32767, 32767};

typedef struct {
  uint8_t *p;
  uint32_t acc;
  int n;
} bits_t;

static inline void put(bits_t *b, uint32_t v, int n) {
  b->acc = (b->acc << n) | (v & ((1U << n) - 1U));
  b->n += n;
  while (b->n >= 8) {
    b->n -= 8;
    *b->p++ = (uint8_t)(b->acc >> b->n);
  }
}

static inline uint32_t get(bits_t *b, int n) {
  while (b->n < n) {
    b->acc = (b->acc << 8) | *b->p++;
    b->n += 8;
  }
  b->n -= n;
  return (b->acc >> b->n) & ((1U << n) - 1U);
}

static inline int32_t sext(uint32_t v, int n) {
  return (int32_t)(v << (32 - n)) >> (32 - n);
}

static inline int32_t clip16(int32_t v) {
  return v > 32767 ? 32767 : v < -32768 ? -32768 : v;
}

/* k near 1 matters most, so the 7-bit code is even in (1 - |k|)^(1/2). */
static int32_t refl_value(int32_t code) {
  const int32_t m = 63 - abs(code); // 0..63
  const int32_t k = 32768 - (32768 * m * m + 1984) / 3969;
  return code < 0 ? -k : k;
}

static int32_t refl_code(int32_t k) { // Q15
  const int32_t v = k < 0 ? -k : k;
  int32_t lo = 0, hi = 62;
  while (lo < hi) {
    const int32_t mid = (lo + hi + 1) / 2;
    if (refl_value(mid) <= v) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  int32_t best = lo;
  if (lo < 62 && refl_value(lo + 1) - v < v - refl_value(lo)) {
    best = lo + 1;
  }
  return k < 0 ? -best : best;
}

static void build_predictor(const int8_t code[ORDER], pcm_pack_predictor_t *p) {
  int32_t a[ORDER] = {0};
  memset(p, 0, sizeof(*p));
  for (int m = 0; m < ORDER; m++) {
    const int32_t k = refl_value(code[m]); // Q15
    int32_t next[ORDER];
    for (int i = 0; i < m; i++) {
      next[i] = a[i] - (int32_t)(((int64_t)k * a[m - 1 - i]) >> 15);
    }
    next[m] = k * (1 << (COEF_SHIFT + 4 - 15));
    memcpy(a, next, sizeof(a[0]) * (size_t)(m + 1));
    for (int i = 0; i <= m; i++) {
      int32_t c = (a[i] + 8) >> 4;
      p->a[m + 1][i] = (int16_t)clip16(c);
    }
  }
}

/* Sums wrap modulo 2^32, alike when packing and unpacking. */
static inline uint32_t fir8(const int16_t *a, const int32_t *x) {
  return (uint32_t)a[0] * (uint32_t)x[-1] + (uint32_t)a[1] * (uint32_t)x[-2] +
         (uint32_t)a[2] * (uint32_t)x[-3] + (uint32_t)a[3] * (uint32_t)x[-4] +
         (uint32_t)a[4] * (uint32_t)x[-5] + (uint32_t)a[5] * (uint32_t)x[-6] +
         (uint32_t)a[6] * (uint32_t)x[-7] + (uint32_t)a[7] * (uint32_t)x[-8];
}

static inline uint32_t fir8s(const int16_t *a, const int16_t *x) {
  return (uint32_t)(a[0] * x[-1]) + (uint32_t)(a[1] * x[-2]) +
         (uint32_t)(a[2] * x[-3]) + (uint32_t)(a[3] * x[-4]) +
         (uint32_t)(a[4] * x[-5]) + (uint32_t)(a[5] * x[-6]) +
         (uint32_t)(a[6] * x[-7]) + (uint32_t)(a[7] * x[-8]);
}

static inline int32_t scale(uint32_t sum) {
  return clip16((int32_t)(sum + (1U << (COEF_SHIFT - 1))) >> COEF_SHIFT);
}

static int32_t correlate(const int32_t *v, int lag) {
  int32_t sum = 0;
  int i = lag;
  for (; i % 4 != 0; i++) {
    sum += v[i] * v[i - lag];
  }
  for (const int32_t *a = &v[i], *b = a - lag; a < &v[PCM_PACK_SAMPLES];
       a += 4, b += 4) {
    sum += a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
  }
  return sum;
}

static inline int32_t mul_q(int32_t a, int32_t b, int q) {
  return (int32_t)(((int64_t)a * b) >> q);
}

/* Fits the predictor and returns the size of the residual it leaves, as the
 * logarithm to base 2 of its energy, times 8. */
static int analyse(pcm_packer_t *w, int ch) {
  const int16_t *const x = &w->x[ch][ORDER];
  int8_t *const code = w->ch[ch].refl;
  memset(code, 0, ORDER);
  uint32_t all = 0;
  for (int i = 0; i < PCM_PACK_SAMPLES; i++) {
    all |= (uint32_t)(x[i] ^ (x[i] >> 15));
  }
  /* 11 bits a sample keep the sums within 32 bits. */
  const int shift = all >= 2048 ? 21 - __builtin_clz(all) : 0;
  int32_t *const v = w->scaled;
  for (int i = 0; i < PCM_PACK_SAMPLES; i++) {
    v[i] = x[i] >> shift;
  }
  int32_t r[ORDER + 1];
  r[0] = correlate(v, 0);
  if (r[0] <= 0) {
    return 0;
  }
  const int up = __builtin_clz((uint32_t)r[0]) - 2;
  r[0] = up >= 0 ? r[0] << up : r[0] >> -up;
  int32_t err = r[0] + (r[0] >> 16) + 1;
  int32_t a[ORDER] = {0};
  for (int m = 0; m < ORDER; m++) {
    const int32_t sum = correlate(v, m + 1);
    r[m + 1] = up >= 0 ? (int32_t)((uint32_t)sum << up) : sum >> -up;
    int64_t acc = (int64_t)r[m + 1] * (1 << LPC_Q);
    for (int i = 0; i < m; i++) {
      acc -= (int64_t)a[i] * r[m - i];
    }
    const int32_t left = (int32_t)(acc >> LPC_Q);
    if (left >= err || left <= -err) {
      break;
    }
    const int32_t k = (int32_t)((int64_t)left * (1 << 30) / err); // Q30
    int32_t next[ORDER];
    bool fits = true;
    for (int i = 0; i < m; i++) {
      const int64_t c = a[i] - (((int64_t)k * a[m - 1 - i]) >> 30);
      fits = fits && c < COEF_MAX && c > -COEF_MAX;
      next[i] = (int32_t)c;
    }
    if (!fits) {
      break;
    }
    next[m] = k >> (30 - LPC_Q);
    code[m] = (int8_t)refl_code(k >> 15);
    memcpy(a, next, sizeof(a[0]) * (size_t)(m + 1));
    err -= mul_q(mul_q(k, k, 30), err, 30);
    if (err < 1) {
      err = 1;
    }
  }
  const int top = 31 - __builtin_clz((uint32_t)err);
  const int part = top >= 3 ? (err >> (top - 3)) & 7 : 0;
  return 8 * (top - up + 2 * shift) + part;
}

static inline int group_len(int g) {
  return g == 0 ? ORDER - 1 : GROUP;
}

/* Quantizes inside the prediction loop, so errors do not build up.  The
 * decoder predicts from x + e: the part from x is worked out once, and gives
 * the step to start at; the part from past errors e is added for each step. */
static void encode_channel(pcm_packer_t *w, int ch, int bits) {
  const int16_t *const x = &w->x[ch][ORDER];
  const pcm_pack_predictor_t *p = &w->pred;
  pcm_pack_channel_t *c = &w->ch[ch];
  int32_t *const e = &w->err[ORDER];
  uint32_t *const from_x = w->from_x;
  memset(w->err, 0, (ORDER + 1) * sizeof(w->err[0]));
  int16_t shape[ORDER];
  int32_t gamma = 256;
  for (int i = 0; i < ORDER; i++) {
    gamma = gamma * SHAPE / 256;
    shape[i] = (int16_t)(p->a[ORDER][i] * gamma / 256);
  }
  const int32_t top = (1 << (bits - 1)) - 1;
  int pos = 1, idx = 0;
  for (int g = 0; g < STEPS; g++) {
    const int end = pos + group_len(g);
    int32_t peak = 0;
    for (int i = pos; i < end; i++) {
      from_x[i] = fir8s(p->a[i < ORDER ? i : ORDER], &x[i]);
      const int32_t d = x[i] - scale(from_x[i]), mag = d < 0 ? -d : d;
      peak = mag > peak ? mag : peak;
    }
    idx = 0;
    while (idx < STEP_LAST && STEP[idx] * top + (STEP[idx] - 1) / 2 < peak) {
      idx++;
    }
    for (;;) {
      const int32_t step = STEP[idx];
      const uint32_t inv = 0x80000000U / (uint32_t)step + 1U;
      int i = pos;
      for (; i < end; i++) {
        const int16_t *const a = p->a[i < ORDER ? i : ORDER];
        uint32_t sum = from_x[i], hide = 0;
#pragma GCC unroll 8
        for (int k = 0; k < ORDER; k++) {
          const uint32_t past = (uint32_t)e[i - 1 - k];
          sum += (uint32_t)a[k] * past;
          hide += (uint32_t)shape[k] * past;
        }
        const int32_t pred = scale(sum);
        const int32_t want = x[i] + scale(hide);
        const int32_t d = want - pred, mag = d < 0 ? -d : d;
        int32_t q =
            (int32_t)(((uint64_t)(uint32_t)(2 * mag + step - 1) * inv) >> 32);
        if (q > top) {
          if (idx < STEP_LAST) {
            break;
          }
          q = top;
        }
        q = d < 0 ? -q : q;
        c->code[i] = (int8_t)q;
        /* Has to be exactly what the decoder will be off by. */
        e[i] = clip16(pred + q * step) - x[i];
      }
      if (i == end) {
        break;
      }
      idx++;
    }
    c->step[g] = (uint8_t)idx;
    pos = end;
  }
}

void pcm_pack(pcm_packer_t *packer, uint8_t out[PCM_PACK_BYTES]) {
  const int16_t *pcm = packer->pcm;
  int16_t *a = &packer->x[0][ORDER], *b = &packer->x[1][ORDER];
  /* The second difference is a guess at what prediction will leave. */
  uint32_t left = 1, right = 1, mid = 1, side = 1;
  int32_t l1 = 0, l2 = 0, r1 = 0, r2 = 0;
  for (int i = 0; i < PCM_PACK_SAMPLES; i++) {
    const int32_t l = pcm[2 * i], r = pcm[2 * i + 1];
    const int32_t dl = l - 2 * l1 + l2, dr = r - 2 * r1 + r2;
    left += (uint32_t)abs(dl);
    right += (uint32_t)abs(dr);
    mid += (uint32_t)abs(dl + dr);
    side += (uint32_t)abs(dl - dr);
    l2 = l1;
    l1 = l;
    r2 = r1;
    r1 = r;
  }
  /* mid and side are twice their size here, and mid/side doubles the noise. */
  const bool ms = (uint64_t)mid * side < (uint64_t)left * right * 2U;
  for (int i = 0; i < PCM_PACK_SAMPLES; i++) {
    const int32_t l = pcm[2 * i], r = pcm[2 * i + 1];
    a[i] = (int16_t)(ms ? (l + r) >> 1 : l);
    b[i] = (int16_t)(ms ? (l - r) >> 1 : r);
  }
  /* A bit is worth 16 here; the noise should be even over both channels. */
  int more = analyse(packer, 0) - analyse(packer, 1), bits = PAIR_BITS / 2;
  for (; more > 24 && bits < MAX_BITS; more -= 32) {
    bits++;
  }
  for (; more < -24 && bits > MIN_BITS; more += 32) {
    bits--;
  }

  bits_t w = {.p = out};
  put(&w, (uint32_t)((ms ? 0x80 : 0) | bits), 8);
  for (int c = 0; c < 2; c++) {
    const pcm_pack_channel_t *ch = &packer->ch[c];
    build_predictor(ch->refl, &packer->pred);
    encode_channel(packer, c, c == 0 ? bits : PAIR_BITS - bits);
    put(&w, (uint32_t)(uint16_t)packer->x[c][ORDER], 16);
    for (int i = 0; i < ORDER; i++) {
      put(&w, (uint32_t)ch->refl[i], REFL_BITS);
    }
    for (int i = 0; i < STEPS; i++) {
      put(&w, ch->step[i], 6);
    }
  }
  for (int i = 1; i < PCM_PACK_SAMPLES; i++) {
    put(&w, (uint32_t)packer->ch[0].code[i], bits);
    put(&w, (uint32_t)packer->ch[1].code[i], PAIR_BITS - bits);
  }
  put(&w, 0, 7); // flush
}

/* The quick form is IMA ADPCM: QUICK, then for each channel a sample (16 bits)
 * and a place in the step table, then 4 bits a sample.  A block in the normal
 * form cannot start with QUICK: its low 4 bits are MIN_BITS to MAX_BITS. */
#define QUICK    0x0FU
#define IMA_LAST 88

static const int16_t IMA_STEP[IMA_LAST + 1] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,
    19,    21,    23,    25,    28,    31,    34,    37,    41,    45,
    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,
    337,   371,   408,   449,   494,   544,   598,   658,   724,   796,
    876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,
    5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

typedef struct {
  int32_t y;
  int32_t place;
} ima_t;

static inline int32_t ima_decode(ima_t *s, uint32_t code) {
  static const int8_t MOVE[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
  const int32_t step = IMA_STEP[s->place];
  const int32_t d = ((int32_t)(2U * (code & 7U) + 1U) * step) >> 3;
  s->y = clip16(code & 8U ? s->y - d : s->y + d);
  const int32_t place = s->place + MOVE[code & 7U];
  s->place = place < 0 ? 0 : place > IMA_LAST ? IMA_LAST : place;
  return s->y;
}

static inline uint32_t ima_encode(ima_t *s, int32_t x) {
  const int32_t step = IMA_STEP[s->place];
  int32_t d = x - s->y;
  uint32_t code = 0;
  if (d < 0) {
    code = 8;
    d = -d;
  }
  if (d >= step) {
    code |= 4;
    d -= step;
  }
  if (d >= step >> 1) {
    code |= 2;
    d -= step >> 1;
  }
  if (d >= step >> 2) {
    code |= 1;
  }
  (void)ima_decode(s, code);
  return code;
}

void pcm_pack_quick(pcm_packer_t *packer, uint8_t out[PCM_PACK_BYTES]) {
  const int16_t *pcm = packer->pcm;
  ima_t s[2];
  *out++ = QUICK;
  for (int c = 0; c < 2; c++) {
    int32_t d = 0;
    for (int i = 1; i < 9; i++) {
      d += abs(pcm[2 * i + c] - pcm[2 * i - 2 + c]);
    }
    s[c].y = pcm[c];
    s[c].place = 0;
    while (s[c].place < IMA_LAST && IMA_STEP[s[c].place] < d / 8) {
      s[c].place++;
    }
    *out++ = (uint8_t)((uint32_t)s[c].y >> 8);
    *out++ = (uint8_t)s[c].y;
    *out++ = (uint8_t)s[c].place;
  }
  for (int i = 0; i < PCM_PACK_SAMPLES; i++) {
    const uint32_t l = ima_encode(&s[0], pcm[2 * i]);
    *out++ = (uint8_t)(l << 4 | ima_encode(&s[1], pcm[2 * i + 1]));
  }
}

static void unpack_quick(pcm_unpacker_t *u, const uint8_t *in) {
  ima_t s[2];
  in++;
  for (int c = 0; c < 2; c++) {
    s[c].y = (int16_t)(in[0] << 8 | in[1]);
    s[c].place = in[2];
    in += 3;
  }
  for (int i = 0; i < PCM_PACK_SAMPLES; i++) {
    u->pcm[2 * i] = (int16_t)ima_decode(&s[0], in[i] >> 4);
    u->pcm[2 * i + 1] = (int16_t)ima_decode(&s[1], in[i] & 15U);
  }
}

_Static_assert(7 + PCM_PACK_SAMPLES <= PCM_PACK_BYTES, "the quick form fits");

void pcm_unpack(pcm_unpacker_t *u, const uint8_t in[PCM_PACK_BYTES]) {
  if (in[0] == QUICK) {
    unpack_quick(u, in);
    return;
  }
  bits_t r = {.p = (uint8_t *)in};
  const uint32_t head = get(&r, 8);
  const bool ms = (head & 0x80U) != 0U;
  const int b0 = (int)(head & 0x0FU), b1 = PAIR_BITS - b0;
  uint8_t step[2][STEPS];
  for (int c = 0; c < 2; c++) {
    int8_t code[ORDER];
    memset(u->y[c], 0, ORDER * sizeof(u->y[c][0]));
    u->y[c][ORDER] = sext(get(&r, 16), 16);
    for (int i = 0; i < ORDER; i++) {
      code[i] = (int8_t)sext(get(&r, REFL_BITS), REFL_BITS);
    }
    for (int i = 0; i < STEPS; i++) {
      step[c][i] = (uint8_t)get(&r, 6);
    }
    build_predictor(code, &u->pred[c]);
  }
  int32_t *y0 = &u->y[0][ORDER], *y1 = &u->y[1][ORDER];
  int i = 1;
  for (int g = 0; g < STEPS; g++) {
    const int32_t s0 = STEP[step[0][g]], s1 = STEP[step[1][g]];
    for (const int end = i + group_len(g); i < end; i++) {
      const int order = i < ORDER ? i : ORDER;
      const int32_t q0 = sext(get(&r, b0), b0), q1 = sext(get(&r, b1), b1);
      y0[i] = clip16(scale(fir8(u->pred[0].a[order], &y0[i])) + q0 * s0);
      y1[i] = clip16(scale(fir8(u->pred[1].a[order], &y1[i])) + q1 * s1);
    }
  }
  for (i = 0; i < PCM_PACK_SAMPLES; i++) {
    const int32_t a = y0[i], b = y1[i];
    u->pcm[2 * i] = (int16_t)(ms ? clip16(a + b) : a);
    u->pcm[2 * i + 1] = (int16_t)(ms ? clip16(a - b) : b);
  }
}
