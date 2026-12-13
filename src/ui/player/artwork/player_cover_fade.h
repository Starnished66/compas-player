#ifndef PLAYER_COVER_FADE_H
#define PLAYER_COVER_FADE_H

#include <stdbool.h>
#include <lvgl/lvgl.h>
#include "../layout/player_layouts.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Attach a static, spatially dithered A8 tint overlay to a cover image. The
 * mask follows the image object's bounds and is released with its LVGL child
 * (together with any baked image, see player_cover_fade_refresh). A layout's
 * optional edge scrims (scrim may be NULL) are drawn the same way. */
bool player_cover_fade_attach(lv_obj_t * image, lv_color_t color,
                              const player_layout_scrim_t * scrim);

/* Call once the layout is bound. Decides for good whether this card may bake
 * (plain cover and fade styles, fade filling the card, no timeline animating
 * them). cover_animated is true when a lyrics timeline moves the cover or fade. */
void player_cover_fade_bind(lv_obj_t * card, lv_obj_t * cover, bool cover_animated);

/* Call whenever the cover picture or the card geometry changes. The A8 overlay
 * shows again at once and, if the cover is an in-memory RGB565 image and baking
 * is allowed, the faded part is rebuilt in small slices while the player is
 * idle, as one dithered RGB565 image that then replaces the overlay. */
void player_cover_fade_refresh(lv_obj_t * card);

/* True only while the parent is the untouched placeholder (empty, or showing
 * the baked image this module set) and its sole child is the exact A8 overlay
 * created by player_cover_fade_attach. */
bool player_cover_fade_cache_eligible(lv_obj_t * parent);

#ifdef __cplusplus
}
#endif

#endif /* PLAYER_COVER_FADE_H */
