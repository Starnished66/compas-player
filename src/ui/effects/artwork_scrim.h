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

/* Composes an opaque cover (scaled by 8.8 fixed-point `scale256`, 256 = 1:1) over `backdrop` (matching output
 * size) or flat `background_rgb`, applies up to two vertical LVGL gradients, and dithers once into RGB565.
 * NULL `source` renders flat/backdrop-only. Max sizes: 4096 px source, 1024 px output.
 * Band gradients remain caller-owned during the call; caller frees the returned buffer. `cancel_cb` is checked per row. */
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
