#ifndef LIBRARY_THUMBNAIL_PLACEHOLDER_H
#define LIBRARY_THUMBNAIL_PLACEHOLDER_H

#include <stdbool.h>
#include <lvgl/lvgl.h>

/* Pre-rendered list "no cover" placeholder (immutable ARGB8888 drawn at LV_SCALE_NONE) to avoid per-row LVGL scaling.
 * Boards that enlarge the 72x72 stock asset (80 px) keep a 72x72 box plus `overhang` (4 px/side) so rows shift left
 * to match the scaled position; boards that shrink it (40, 53 px) render exact ALBUM_THUMBNAIL_PX square with overhang 0. */
typedef struct {
    const lv_image_dsc_t * dsc;
    int32_t overhang;
} thumbnail_placeholder_t;

/* UI thread. Builds on first use of each source path (the theme's asset or an
 * override); the buffers are kept until shutdown, so a row still bound to an
 * earlier theme's buffer never reads freed memory. False if the asset or memory
 * is unavailable: the caller draws the old way. */
bool thumbnail_placeholder_get(thumbnail_placeholder_t * out);
/* Frees every buffer (final shutdown only: rows may still point at them). */
void thumbnail_placeholder_release(void);

#endif
