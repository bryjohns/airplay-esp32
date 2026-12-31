#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <cmath>
#include "ALACEncoder.h"
#include "ALACDecoder.h"
#include "ALACBitUtilities.h"
extern "C" {
#include "alac_stereo16.h"
}
static int bad = 0, total = 0, other = 0;
static void one(ALACDecoder &dec, alac_stereo16_t &d, const uint8_t *p, int n,
                const int16_t *orig, int frames, const char *w) {
  static uint8_t in[8192];
  if (n > (int)sizeof in) {
    printf("%s: %d bytes is no AirPlay packet\n", w, n);
    exit(2);
  }
  memset(in, 0, sizeof in);
  memcpy(in, p, n);
  int16_t a[704 * 2] = {0};
  alignas(4) int16_t b[704];
  uint32_t got = 0;
  BitBuffer bb;
  BitBufferInit(&bb, in, n);
  int r = dec.Decode(&bb, (uint8_t *)a, 352, 2, &got);
  uint8_t *ex = (uint8_t *)malloc(n);
  memcpy(ex, p, n);
  int m = alac_stereo16_decode(&d, ex, n, b);
  free(ex);
  total++;
  if (m == ALAC_STEREO16_OTHER) {
    other++;
    bad += orig != 0; // the encoder makes nothing it may pass on
    return;
  }
  if (r || m != (int)got || (orig && m != frames) || memcmp(a, b, m * 4) ||
      (orig && memcmp(orig, b, m * 4))) {
    if (bad++ < 5)
      printf("DIFF %s #%d r=%d got=%u mine=%d\n", w, total, r, got, m);
  }
}
int main(int c, char **v) {
  AudioFormatDescription inf = {44100, kALACFormatLinearPCM, 12, 4, 1, 4, 2, 16,
                                0},
                         outf = {44100, kALACFormatAppleLossless,
                                 1,     0,
                                 352,   0,
                                 2,     0,
                                 0};
  for (int i = 1; i < c; i++) {
    FILE *f = fopen(v[i], "rb");
    std::vector<uint8_t> x;
    uint8_t t[65536];
    size_t k;
    while ((k = fread(t, 1, sizeof t, f)))
      x.insert(x.end(), t, t + k);
    fclose(f);
    int b0 = bad, t0 = total, o0 = other;
    long bytes = 0;
    alac_stereo16_t d = {};
    d.pb = 40;
    d.mb = 10;
    d.kb = 14;
    ALACDecoder dec;
    uint8_t ck[24] = {0, 0, 1, 0x60, 0, 16, 40, 10, 14, 2, 0,    255,
                      0, 0, 0, 0,    0, 0,  0,  0,  0,  0, 0xac, 0x44};
    dec.Init(ck, 24);
    if (strstr(v[i], ".alac")) {
      for (size_t p = 0; p + 2 < x.size();) {
        int n = x[p] << 8 | x[p + 1];
        one(dec, d, &x[p + 2], n, 0, 352, v[i]);
        p += 2 + n;
        bytes += n;
      }
    } else {
      ALACEncoder enc;
      enc.SetFrameSize(352);
      enc.InitializeEncoder(outf);
      static uint8_t out[16384];
      for (size_t p = 0; p < x.size(); p += 1408) {
        int n = x.size() - p < 1408 ? (x.size() - p) & ~3 : 1408;
        if (n < 4)
          break;
        int nb = n;
        static int16_t pc[704];
        memcpy(pc, &x[p], n);
        enc.Encode(inf, outf, (uint8_t *)pc, out, &nb);
        one(dec, d, out, nb, (int16_t *)&x[p], n / 4, v[i]);
        bytes += nb;
        if (p % (1408 * 50) == 0) {
          uint8_t z[8192];
          for (int q = 0; q < 4; q++) {
            memcpy(z, out, nb);
            int cut = nb;
            for (int e = 0; e < 3; e++)
              z[rand() % nb] ^= 1 << (rand() % 8);
            if (q & 1)
              cut = 1 + rand() % nb;
            uint8_t *ex = (uint8_t *)malloc(cut);
            memcpy(ex, z, cut);
            alignas(4) int16_t o[704];
            int m = alac_stereo16_decode(&d, ex, cut, o);
            if (m > 352) {
              bad++;
              printf("BAD LEN\n");
            }
            free(ex);
          }
        }
      }
    }
    printf("%-34s %6d packets, %d different, %d other, %ld bytes avg\n", v[i],
           total - t0, bad - b0, other - o0,
           bytes / (total - t0 ? total - t0 : 1));
  }
  return bad != 0;
}
