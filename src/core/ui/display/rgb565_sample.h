#ifndef RGB565_SAMPLE_H
#define RGB565_SAMPLE_H

#include <stdint.h>

/* Shared RGB565 reading for code that resamples a cover in software before
 * dithering it once (see rgb565_dither.h). Positions are in 1/256 pixel. */

static inline void rgb565_unpack(uint16_t p, int * r, int * g, int * b) {
    *r = (p >> 11) << 3;
    *g = ((p >> 5) & 0x3f) << 2;
    *b = (p & 0x1f) << 3;
}

/* Source index and 1/256 weight of the next sample, clamped to the image. */
static inline void rgb565_sample_tap(int32_t pos, int32_t size, int32_t * index, int32_t * frac) {
    if (pos <= 0) { *index = 0; *frac = 0; return; }
    *index = pos >> 8;
    *frac = pos & 255;
    if (*index >= size - 1) { *index = size - 1; *frac = 0; }
}

/* Bilinear sample at horizontal position u between row0 and row1 (row1 is
 * weighted fy/256). width is the row length in pixels. */
static inline void rgb565_sample_bilinear(const uint16_t * row0, const uint16_t * row1,
                                          int32_t u, int32_t width, int32_t fy,
                                          int * r, int * g, int * b) {
    int32_t ix, fx;
    rgb565_sample_tap(u, width, &ix, &fx);
    if (!fx && !fy) {
        rgb565_unpack(row0[ix], r, g, b);
        return;
    }
    int32_t ix1 = fx ? ix + 1 : ix;
    int r00, g00, b00, r01, g01, b01, r10, g10, b10, r11, g11, b11;
    rgb565_unpack(row0[ix], &r00, &g00, &b00);
    rgb565_unpack(row0[ix1], &r01, &g01, &b01);
    rgb565_unpack(row1[ix], &r10, &g10, &b10);
    rgb565_unpack(row1[ix1], &r11, &g11, &b11);
    int32_t w11 = fx * fy, w10 = (256 - fx) * fy, w01 = fx * (256 - fy);
    int32_t w00 = 65536 - w11 - w10 - w01;
    *r = (r00 * w00 + r01 * w01 + r10 * w10 + r11 * w11) >> 16;
    *g = (g00 * w00 + g01 * w01 + g10 * w10 + g11 * w11) >> 16;
    *b = (b00 * w00 + b01 * w01 + b10 * w10 + b11 * w11) >> 16;
}

#endif /* RGB565_SAMPLE_H */
