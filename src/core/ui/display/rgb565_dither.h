#ifndef RGB565_DITHER_H
#define RGB565_DITHER_H

#include <stdint.h>

/* Shared 8-bit to RGB565 conversion with a fixed, coordinate-only dither.
 * RGB565 has 32 red/blue and 64 green levels, so plain truncation bands
 * smooth gradients. The noise depends only on the pixel position, so it
 * never shimmers between redraws or decodes. */

/* Coordinate-stable 0..63 noise, also used for alpha dithering. */
static inline uint8_t rgb565_dither_threshold(int x, int y) {
    uint32_t h = (uint32_t) x * 0x1f123bb5u ^ (uint32_t) y * 0x5f356495u;
    h ^= h >> 16;
    h *= 0x7feb352du;
    h ^= h >> 15;
    h *= 0x846ca68bu;
    h ^= h >> 16;
    return (uint8_t) (h >> 26);
}

/* The offset spans exactly one quantization step (0..7 for 5 bits, 0..3 for
 * 6 bits), so the average is preserved and an exact RGB565 value maps back
 * to itself. */
static inline uint16_t rgb888_to_565_spatial_dithered(int r, int g, int b, int x, int y) {
    int t = rgb565_dither_threshold(x, y);
    r += t / 8;
    g += t / 16;
    b += t / 8;
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return (uint16_t) (((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

#endif /* RGB565_DITHER_H */
