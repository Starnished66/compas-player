#ifndef ARTWORK_SCRIM_H
#define ARTWORK_SCRIM_H

#include <stdbool.h>
#include <stdint.h>
#include <lvgl/lvgl.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const lv_grad_dsc_t *gradient;
    int32_t y;
    int32_t height;
} artwork_scrim_band_t;

typedef bool (*artwork_scrim_cancel_fn)(void *user_data);

/* Compose an opaque cover (optionally scaled and centered) over a full-screen
 * RGB565 backdrop or flat RGB888 color, then apply up to two vertical LVGL
 * gradients and dither once into RGB565. scale256 is the source-to-output
 * scale in 8.8 fixed point (256 is 1:1). The caller computes fit/cover ratios.
 *
 * A NULL source creates a flat/backdrop-only frame. A non-NULL backdrop must
 * match the output dimensions. Band gradients and their descriptors remain
 * caller-owned for the duration of the call. The returned buffer is owned by
 * the caller and must be freed. Output dimensions are limited to 1024 pixels;
 * source dimensions are limited to 4096 pixels. The
 * cancel callback returns true to stop; it is checked at each output row.
 */
uint16_t *artwork_scrim_compose_rgb565(const uint16_t *source,
                                       int source_width,
                                       int source_height,
                                       int scale256,
                                       const uint16_t *backdrop,
                                       int out_width,
                                       int out_height,
                                       uint32_t background_rgb,
                                       const artwork_scrim_band_t *top,
                                       const artwork_scrim_band_t *bottom,
                                       artwork_scrim_cancel_fn cancel_cb,
                                       void *user_data);

#ifdef __cplusplus
}
#endif

#endif
