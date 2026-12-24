#ifndef PLAYER_LAYOUT_H
#define PLAYER_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

/* LVGL-free config for plugin.set_player_layout(), shared between
 * plugin_layout.c and gui_player.c. Kept in memory only (never persisted;
 * plugins must reapply on boot); when configured is false, all other fields
 * are ignored and gui_player.c uses its built-in frosted-glass layout. */
typedef struct {
    bool configured;

    /* If true, skips cover-art reflection blurring entirely and renders
     * player_overlay_panel with a flat color fill (bg_color if has_bg_color
     * is set, otherwise falling back to style_theme_screen_bg / black). */
    bool flat;

    /* Flat background color (0xRRGGBB). Ignored if flat is false. */
    bool has_bg_color;
    uint32_t bg_color;

    /* Blur radius for the frosted glass background (default: 5).
     * Clamped at point of use in gui_player.c to 0..64. */
    bool has_blur_radius;
    int32_t blur_radius;

    /* Number of blur passes for horizontal and vertical separable blur
     * (default: 3). Clamped at point of use in gui_player.c to 0..16. */
    bool has_blur_passes;
    int32_t blur_passes;

    /* Darken multiplier fraction (num / den) applied to blurred RGB channels
     * (default: 1/2). Both must be specified together in Lua.
     * darken_num is clamped to 0..64 and darken_den is clamped to 1..64. */
    bool has_darken;
    int32_t darken_num;
    int32_t darken_den;
} player_layout_config_t;

extern player_layout_config_t player_layout_config;

#endif /* PLAYER_LAYOUT_H */
