#include "player_cover_fade.h"
#include "player_cover.h"
#include "../lyrics/player_inline_lyrics.h"
#include "../../../core/ui/display/rgb565_dither.h"
#include "../../../core/ui/display/rgb565_image.h"
#include "../../../core/ui/display/rgb565_sample.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "lvgl/src/misc/cache/instance/lv_image_cache.h"

enum {
    PLAYER_COVER_FADE_MAX_DIMENSION = 1024,
    PLAYER_COVER_FADE_MAX_BYTES = 1024 * 1024,
    PLAYER_COVER_FADE_SOLID_TAIL_ROWS = 4,
};

enum {
    PLAYER_COVER_FADE_BAKE_DELAY_MS = 80,
    PLAYER_COVER_FADE_BAKE_PERIOD_MS = 5,
    PLAYER_COVER_FADE_BAKE_SLICE_MS = 1,
    PLAYER_COVER_FADE_WAIT_PERIOD_MS = 200, /* poll rate while the player is busy */
};

typedef enum {
    PLAYER_COVER_FADE_PLAIN,   /* the A8 overlay shows */
    PLAYER_COVER_FADE_PENDING, /* waiting out the delay before baking */
    PLAYER_COVER_FADE_BAKING,  /* rows are being built in slices */
    PLAYER_COVER_FADE_BAKED,   /* the baked image shows, the overlay is hidden */
} player_cover_fade_state_t;

typedef struct {
    lv_image_dsc_t descriptor;
    uint8_t * pixels;
    lv_color_t color;
    player_layout_scrim_t scrim;
    uint16_t original_width;
    uint16_t original_height;
    uint32_t original_size;
    lv_event_dsc_t * delete_event;

    /* The baked RGB565 image: the cover under the fade, already blended and
     * dithered once. It is kept between covers and rewritten while hidden. */
    lv_image_dsc_t baked_descriptor;
    uint16_t * baked;
    player_cover_fade_state_t state;
    lv_obj_t * fade;
    lv_obj_t * cover;
    const lv_image_dsc_t * source;
    bool bake_allowed; /* decided once, when the layout is bound */
    int32_t card_w, card_h, scale_x, scale_y; /* as seen when the bake started */
    lv_timer_t * timer;
    uint32_t pending_at;
    int32_t next_row;
    int32_t u0, v0, du, dv; /* source positions and steps, 1/256 px */
    int32_t u_remainder, v_remainder; /* fractional steps retained across pixels */
} player_cover_fade_data_t;

static bool player_cover_fade_plain_object(lv_obj_t * object, bool check_opacity) {
    return lv_obj_get_style_bg_opa(object, LV_PART_MAIN) == LV_OPA_TRANSP &&
           lv_obj_get_style_bg_image_src(object, LV_PART_MAIN) == NULL &&
           lv_obj_get_style_recolor_recursive(object, LV_PART_MAIN).alpha == 0 &&
           lv_obj_get_style_color_filter_dsc(object, LV_PART_MAIN) == NULL &&
           lv_obj_get_style_color_filter_opa(object, LV_PART_MAIN) == LV_OPA_TRANSP &&
           lv_obj_get_style_border_width(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_outline_width(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_shadow_width(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_radius(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_pad_top(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_pad_bottom(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_pad_left(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_pad_right(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_margin_top(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_margin_bottom(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_margin_left(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_margin_right(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_layout(object, LV_PART_MAIN) == LV_LAYOUT_NONE &&
           lv_obj_get_scroll_x(object) == 0 && lv_obj_get_scroll_y(object) == 0 &&
           lv_obj_get_style_transform_width(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_transform_height(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_translate_x(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_translate_y(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_translate_radial(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_transform_rotation(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_transform_pivot_x(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_transform_pivot_y(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_transform_scale_x(object, LV_PART_MAIN) == LV_SCALE_NONE &&
           lv_obj_get_style_transform_scale_y(object, LV_PART_MAIN) == LV_SCALE_NONE &&
           lv_obj_get_style_transform_skew_x(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_transform_skew_y(object, LV_PART_MAIN) == 0 &&
           lv_obj_get_style_bitmap_mask_src(object, LV_PART_MAIN) == NULL &&
           lv_obj_get_style_blend_mode(object, LV_PART_MAIN) == LV_BLEND_MODE_NORMAL &&
           (!check_opacity || (lv_obj_get_style_opa(object, LV_PART_MAIN) == LV_OPA_COVER &&
                               lv_obj_get_style_opa_layered(object, LV_PART_MAIN) == LV_OPA_COVER));
}

static uint8_t player_cover_fade_alpha(int32_t x, int32_t y, double base, double modulation) {
    double noise = ((double)rgb565_dither_threshold(x, y) / 8.0) - 4.0;
    long alpha = lround(base + noise * modulation);
    if (alpha < 0) alpha = 0;
    if (alpha > 255) alpha = 255;
    return (uint8_t)alpha;
}

static void player_cover_fade_delete_cb(lv_event_t * event) {
    if (lv_event_get_code(event) != LV_EVENT_DELETE) return;
    lv_obj_t * overlay = lv_event_get_target(event);
    player_cover_fade_data_t * data = lv_event_get_user_data(event);
    if (!data) return;
    if (lv_obj_get_user_data(overlay) == data) lv_obj_set_user_data(overlay, NULL);
    if (data->timer) lv_timer_delete(data->timer);
    /* The parent outlives this child; it must not keep pointing at freed pixels. */
    if (data->state == PLAYER_COVER_FADE_BAKED) lv_image_set_src(data->fade, NULL);
    lv_image_cache_drop(&data->baked_descriptor);
    free(data->baked);
    lv_image_set_src(overlay, NULL);
    lv_image_cache_drop(&data->descriptor);
    free(data->pixels);
    free(data);
}

/* ---- Baked fade ----
 * The A8 overlay is blended by LVGL straight into the RGB565 frame, which
 * bands. Once a cover is on screen, the covered part is rebuilt here instead:
 * cover pixels mixed with the fade colour at 8 bits, dithered once into an
 * opaque RGB565 image that replaces the overlay. The overlay keeps showing
 * until that image is ready, and whenever it cannot be built. The clean cover
 * buffer is never touched. */

static player_cover_fade_data_t * player_cover_fade_data_of(lv_obj_t * fade) {
    if (!fade || lv_obj_get_child_count(fade) != 1) return NULL;
    lv_obj_t * overlay = lv_obj_get_child(fade, 0);
    if (lv_obj_get_event_count(overlay) != 1) return NULL;
    lv_event_dsc_t * event = lv_obj_get_event_dsc(overlay, 0);
    if (!event || lv_event_dsc_get_cb(event) != player_cover_fade_delete_cb) return NULL;
    return lv_event_dsc_get_user_data(event);
}

static player_cover_fade_data_t * player_cover_fade_find(lv_obj_t * card) {
    uint32_t count = card ? lv_obj_get_child_count(card) : 0;
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t * child = lv_obj_get_child(card, i);
        if (lv_obj_check_type(child, &lv_image_class) && player_cover_fade_data_of(child))
            return player_cover_fade_data_of(child);
    }
    return NULL;
}

/* Only an in-memory RGB565 cover is baked; other sources keep the overlay. */
static bool player_cover_fade_source_ok(const void * source) {
    if (!source || lv_image_src_get_type(source) != LV_IMAGE_SRC_VARIABLE) return false;
    const lv_image_dsc_t * dsc = source;
    return dsc->header.cf == LV_COLOR_FORMAT_RGB565 && dsc->data && dsc->header.w > 0 &&
           dsc->header.h > 0 && dsc->header.stride >= dsc->header.w * 2u &&
           dsc->data_size >= (uint32_t)dsc->header.stride * dsc->header.h;
}

/* Baking reproduces the ordinary live image only when its drawing styles
 * match the raw pixels and sampling used by the bake. */
static bool player_cover_fade_style_ok(const player_cover_fade_data_t * data) {
    lv_obj_t * cover = data->cover;
    lv_obj_t * fade = data->fade;
    return cover && fade && player_cover_fade_plain_object(cover, true) &&
           player_cover_fade_plain_object(fade, true) &&
           lv_obj_get_style_image_opa(cover, LV_PART_MAIN) == LV_OPA_COVER &&
           lv_obj_get_style_image_recolor_opa(cover, LV_PART_MAIN) == LV_OPA_TRANSP &&
           lv_image_get_blend_mode(cover) == LV_BLEND_MODE_NORMAL && lv_image_get_antialias(cover) &&
           lv_image_get_bitmap_map_src(cover) == NULL &&
           lv_obj_get_style_image_opa(fade, LV_PART_MAIN) == LV_OPA_COVER &&
           lv_obj_get_style_image_recolor_opa(fade, LV_PART_MAIN) == LV_OPA_TRANSP &&
           lv_image_get_blend_mode(fade) == LV_BLEND_MODE_NORMAL &&
           lv_image_get_bitmap_map_src(fade) == NULL &&
           lv_image_get_rotation(fade) == 0 &&
           lv_image_get_scale_x(fade) == LV_SCALE_NONE &&
           lv_image_get_scale_y(fade) == LV_SCALE_NONE &&
           lv_image_get_offset_x(fade) == 0 &&
           lv_image_get_offset_y(fade) == 0;
}

static void player_cover_fade_stop_timer(player_cover_fade_data_t * data) {
    if (!data->timer) return;
    lv_timer_delete(data->timer);
    data->timer = NULL;
}

/* Back to the A8 overlay. The baked pixels stay allocated for the next cover. */
static void player_cover_fade_revert(player_cover_fade_data_t * data) {
    if (data->state == PLAYER_COVER_FADE_BAKED) {
        lv_image_set_src(data->fade, NULL);
        lv_image_cache_drop(&data->baked_descriptor);
        lv_obj_remove_flag(lv_obj_get_child(data->fade, 0), LV_OBJ_FLAG_HIDDEN);
    }
    data->state = PLAYER_COVER_FADE_PLAIN;
}

/* Match LVGL's integer pivot and pixel-centre mapping without losing the
 * fractional step. Negative positions need floor division, not truncation. */
static int32_t player_cover_fade_source_pos(int32_t origin_to_fade, int32_t pivot,
                                           int32_t scale, int32_t * remainder) {
    int64_t numerator = ((int64_t)origin_to_fade - pivot) * 65536 + 32768;
    int64_t position = numerator / scale;
    if (numerator % scale < 0) position--;
    *remainder = (int32_t)(numerator - position * scale);
    return (int32_t)(position + (int64_t)pivot * 256 - 128);
}

static bool player_cover_fade_prepare_pixels(player_cover_fade_data_t * data) {
    const int32_t fade_w = data->original_width, fade_h = data->original_height;
    size_t bytes = (size_t)fade_w * (size_t)fade_h * sizeof(uint16_t);
    if (data->baked_descriptor.data_size != bytes) {
        free(data->baked);
        data->baked = malloc(bytes);
        data->baked_descriptor.data_size = data->baked ? (uint32_t)bytes : 0;
        if (!data->baked) return false;
    }
    rgb565_image_descriptor_init(&data->baked_descriptor, data->baked,
                                 (uint16_t)fade_w, (uint16_t)fade_h);
    return true;
}

static bool player_cover_fade_bake_start(player_cover_fade_data_t * data) {
    lv_obj_t * card = lv_obj_get_parent(data->fade);
    lv_obj_t * cover = data->cover;
    if (!card || !cover || lv_image_get_src(cover) != data->source) return false;
    lv_obj_update_layout(card);
    data->card_w = lv_obj_get_width(card);
    data->card_h = lv_obj_get_height(card);
    data->scale_x = lv_image_get_scale_x(cover);
    data->scale_y = lv_image_get_scale_y(cover);
    const int32_t fade_w = data->original_width, fade_h = data->original_height;
    const int32_t source_w = data->source->header.w, source_h = data->source->header.h;
    lv_point_t pivot;
    lv_image_get_pivot(cover, &pivot);
    if (data->card_w != fade_w || data->card_h != fade_h ||
        lv_obj_get_width(data->fade) != fade_w || lv_obj_get_height(data->fade) != fade_h ||
        data->scale_x <= 0 || data->scale_y <= 0 || lv_image_get_rotation(cover) != 0 ||
        lv_image_get_offset_x(cover) != 0 || lv_image_get_offset_y(cover) != 0 ||
        lv_obj_get_width(cover) != source_w || lv_obj_get_height(cover) != source_h ||
        pivot.x != source_w / 2 || pivot.y != source_h / 2) return false;

    if (!player_cover_fade_prepare_pixels(data)) return false;

    lv_area_t cover_area, fade_area;
    lv_obj_get_coords(cover, &cover_area);
    lv_obj_get_coords(data->fade, &fade_area);
    data->u0 = player_cover_fade_source_pos(fade_area.x1 - cover_area.x1, pivot.x, data->scale_x, &data->u_remainder);
    data->v0 = player_cover_fade_source_pos(fade_area.y1 - cover_area.y1, pivot.y, data->scale_y, &data->v_remainder);
    data->du = 256 * 256 / data->scale_x;
    data->dv = 256 * 256 / data->scale_y;
    data->next_row = 0;
    data->state = PLAYER_COVER_FADE_BAKING;
    return true;
}

/* Fractional layer counts preserve the exponential darkness of stacked
 * translucent scrims without their abrupt rectangle boundaries. */
static double player_cover_scrim_keep(uint8_t opacity, double t) {
    /* A fully opaque endpoint uses a linear ramp; pow(0,t) would step. */
    return opacity == 255 ? 1.0 - t : pow(1.0 - opacity / 255.0, t);
}

static double player_cover_scrim_opacity(const player_layout_scrim_t * scrim, int32_t y) {
    double keep = 1.0;
    if (scrim->top_opa && scrim->top_end > scrim->top_start && y < scrim->top_end) {
        double t = (double)(scrim->top_end - y) / (scrim->top_end - scrim->top_start);
        if (t > 1.0) t = 1.0;
        keep *= player_cover_scrim_keep(scrim->top_opa, t);
    }
    if (scrim->bottom_opa && scrim->bottom_end > scrim->bottom_start && y > scrim->bottom_start) {
        double t = (double)(y - scrim->bottom_start) / (scrim->bottom_end - scrim->bottom_start);
        if (t > 1.0) t = 1.0;
        keep *= player_cover_scrim_keep(scrim->bottom_opa, t);
    }
    return 1.0 - keep;
}

static int32_t player_cover_base_alpha(int32_t height, int32_t y) {
    if (height <= PLAYER_COVER_FADE_SOLID_TAIL_ROWS || y >= height - PLAYER_COVER_FADE_SOLID_TAIL_ROWS)
        return 65536;
    if (y == 0) return 0;
    double t = (double)y / (height - 1);
    return (int32_t)lround(65536.0 * t * sqrt(t));
}

static void player_cover_fade_row_mix(const player_cover_fade_data_t * data, int32_t y,
                                      int32_t * alpha, int32_t * keep,
                                      int * mix_r, int * mix_g, int * mix_b) {
    int32_t height = data->original_height;
    *alpha = (!data->scrim.enabled || data->scrim.base_fade)
        ? player_cover_base_alpha(height, y) : 0;
    int32_t scrim_alpha = data->scrim.enabled
        ? (int32_t)lround(65536.0 * player_cover_scrim_opacity(&data->scrim, y)) : 0;
    const int32_t base_keep = 65536 - *alpha;
    *keep = (int32_t)(((int64_t)base_keep * (65536 - scrim_alpha) + 32768) >> 16);
    const int32_t base_tint = 65536 - scrim_alpha - *keep;
    lv_color_t tint = lv_color_hex(data->scrim.color);
    *mix_r = (data->color.red & 0xF8) * base_tint + (tint.red & 0xF8) * scrim_alpha + 32768;
    *mix_g = (data->color.green & 0xFC) * base_tint + (tint.green & 0xFC) * scrim_alpha + 32768;
    *mix_b = (data->color.blue & 0xF8) * base_tint + (tint.blue & 0xF8) * scrim_alpha + 32768;
}

static void player_cover_fade_bake_row(player_cover_fade_data_t * data, int32_t y) {
    const int32_t width = data->original_width;
    uint16_t * out = data->baked + (size_t)y * (size_t)width;
    const lv_image_dsc_t * source = data->source;
    const int32_t source_w = source->header.w, source_h = source->header.h;

    int32_t alpha, keep;
    int mix_r, mix_g, mix_b;
    player_cover_fade_row_mix(data, y, &alpha, &keep, &mix_r, &mix_g, &mix_b);

    int32_t iy, fy;
    int32_t v_carry = (data->v_remainder + y * (65536 % data->scale_y)) / data->scale_y;
    rgb565_sample_tap(data->v0 + y * data->dv + v_carry, source_h, &iy, &fy);
    const uint8_t * base = source->data;
    const uint16_t * row0 = (const uint16_t *)(base + (size_t)iy * source->header.stride);
    const uint16_t * row1 = fy ? (const uint16_t *)(base + (size_t)(iy + 1) * source->header.stride) : row0;

    int32_t u = data->u0, u_remainder = data->u_remainder;
    const int32_t u_step_remainder = 65536 % data->scale_x;
    for (int32_t x = 0; x < width; ++x) {
        int r, g, b;
        if (alpha == 65536) {
            r = g = b = 0;
        } else {
            rgb565_sample_bilinear(row0, row1, u, source_w, fy, &r, &g, &b);
        }
        r = (r * keep + mix_r) >> 16;
        g = (g * keep + mix_g) >> 16;
        b = (b * keep + mix_b) >> 16;
        out[x] = rgb888_to_565_spatial_dithered(r, g, b, x, y);
        u += data->du;
        u_remainder += u_step_remainder;
        if (u_remainder >= data->scale_x) {
            u++;
            u_remainder -= data->scale_x;
        }
    }
}

static void player_cover_fade_bake_finish(player_cover_fade_data_t * data) {
    /* A retained timeline frame may still contain the old A8 fade. */
    player_inline_lyrics_invalidate_cover_source();
    if (data->state != PLAYER_COVER_FADE_BAKING) return; /* a refresh ran meanwhile */
    lv_obj_t * card = lv_obj_get_parent(data->fade);
    if (lv_image_get_src(data->cover) != data->source || lv_obj_get_width(card) != data->card_w ||
        lv_obj_get_height(card) != data->card_h) {
        player_cover_fade_revert(data);
        player_cover_fade_stop_timer(data);
        return;
    }
    lv_image_cache_drop(&data->baked_descriptor);
    lv_obj_add_flag(lv_obj_get_child(data->fade, 0), LV_OBJ_FLAG_HIDDEN);
    lv_image_set_src(data->fade, &data->baked_descriptor);
    data->state = PLAYER_COVER_FADE_BAKED;
    player_cover_fade_stop_timer(data);
}

/* Builds the image a slice at a time so a transition never waits on it. It
 * only works while the player is idle and screen-active; otherwise it polls. */
static void player_cover_fade_bake_tick(lv_timer_t * timer) {
    player_cover_fade_data_t * data = lv_timer_get_user_data(timer);
    if (lv_image_get_src(data->cover) != data->source) {
        data->source = NULL;
        data->state = PLAYER_COVER_FADE_PLAIN;
        player_cover_fade_stop_timer(data);
        return;
    }
    if (!player_artwork_cache_idle()) {
        lv_timer_set_period(timer, PLAYER_COVER_FADE_WAIT_PERIOD_MS);
        if (data->state == PLAYER_COVER_FADE_PENDING) data->pending_at = lv_tick_get();
        return;
    }
    lv_timer_set_period(timer, PLAYER_COVER_FADE_BAKE_PERIOD_MS);
    if (data->state == PLAYER_COVER_FADE_PENDING) {
        if (lv_tick_elaps(data->pending_at) < PLAYER_COVER_FADE_BAKE_DELAY_MS) return;
        if (!player_cover_fade_bake_start(data)) {
            data->state = PLAYER_COVER_FADE_PLAIN;
            player_cover_fade_stop_timer(data);
            return;
        }
    }
    if (data->state != PLAYER_COVER_FADE_BAKING) return;
    uint32_t started = lv_tick_get();
    do {
        player_cover_fade_bake_row(data, data->next_row++);
    } while (data->next_row < data->original_height && lv_tick_elaps(started) < PLAYER_COVER_FADE_BAKE_SLICE_MS);
    if (data->next_row >= data->original_height) player_cover_fade_bake_finish(data);
}

static void player_cover_fade_schedule(player_cover_fade_data_t * data) {
    data->state = PLAYER_COVER_FADE_PENDING;
    data->pending_at = lv_tick_get();
    if (data->timer) lv_timer_set_period(data->timer, PLAYER_COVER_FADE_BAKE_PERIOD_MS);
    else data->timer = lv_timer_create(player_cover_fade_bake_tick, PLAYER_COVER_FADE_BAKE_PERIOD_MS, data);
    if (!data->timer) data->state = PLAYER_COVER_FADE_PLAIN;
}

void player_cover_fade_bind(lv_obj_t * card, lv_obj_t * cover, bool cover_animated) {
    player_cover_fade_data_t * data = player_cover_fade_find(card);
    if (!data || !cover) return;
    lv_obj_update_layout(card);
    data->cover = cover;
    data->bake_allowed = !cover_animated && player_cover_fade_style_ok(data) &&
                         lv_obj_get_x(data->fade) == 0 && lv_obj_get_y(data->fade) == 0 &&
                         lv_obj_get_width(data->fade) == lv_obj_get_width(card) &&
                         lv_obj_get_height(data->fade) == lv_obj_get_height(card) &&
                         !lv_obj_has_flag(card, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    player_cover_fade_refresh(card);
}

void player_cover_fade_refresh(lv_obj_t * card) {
    player_cover_fade_data_t * data = player_cover_fade_find(card);
    if (!data || !data->cover) return;
    player_cover_fade_revert(data);
    const void * source = lv_image_get_src(data->cover);
    data->source = player_cover_fade_source_ok(source) ? source : NULL;
    if (data->source && data->bake_allowed) player_cover_fade_schedule(data);
    else player_cover_fade_stop_timer(data);
}

static void player_cover_fade_fill_alpha(player_cover_fade_data_t * data) {
    int32_t width = data->original_width;
    int32_t height = data->original_height;
    for (int32_t y = 0; y < height; ++y) {
        uint8_t * row = data->pixels + (size_t)y * (size_t)width;
        double base;
        if (data->scrim.enabled) {
            double fade = data->scrim.base_fade ? player_cover_base_alpha(height, y) / 65536.0 : 0.0;
            base = 255.0 * (1.0 - (1.0 - fade) * (1.0 - player_cover_scrim_opacity(&data->scrim, y)));
        } else {
            double t = height > 1 ? (double)y / (height - 1) : 1.0;
            base = y >= height - PLAYER_COVER_FADE_SOLID_TAIL_ROWS ? 255.0 : 255.0 * t * sqrt(t);
        }
        double edge = fmin(base, 255.0 - base);
        double modulation = fmin(1.0, edge / 8.0);
        for (int32_t x = 0; x < width; ++x)
            row[x] = player_cover_fade_alpha(x, y, base, modulation);
    }
}

static bool player_cover_fade_create_overlay(player_cover_fade_data_t * data) {
    lv_obj_t * overlay = lv_image_create(data->fade);
    if (!overlay) {
        free(data->pixels);
        free(data);
        return false;
    }
    lv_obj_set_user_data(overlay, data);
    lv_obj_remove_flag(overlay, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(overlay, 0, 0);
    lv_obj_set_style_border_width(overlay, 0, 0);
    lv_obj_set_style_image_recolor(overlay, data->color, 0);
    lv_obj_set_style_image_recolor_opa(overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_image_opa(overlay, LV_OPA_COVER, 0);
    lv_image_set_inner_align(overlay, LV_IMAGE_ALIGN_STRETCH);
    lv_image_set_src(overlay, &data->descriptor);
    lv_obj_set_pos(overlay, 0, 0);
    lv_obj_set_size(overlay, lv_pct(100), lv_pct(100));
    data->delete_event = lv_obj_add_event_cb(overlay, player_cover_fade_delete_cb, LV_EVENT_DELETE, data);
    if (!data->delete_event) {
        lv_obj_set_user_data(overlay, NULL);
        lv_image_set_src(overlay, NULL);
        lv_image_cache_drop(&data->descriptor);
        free(data->pixels);
        free(data);
        lv_obj_delete(overlay);
        return false;
    }
    return true;
}

bool player_cover_fade_attach(lv_obj_t * image, lv_color_t color,
                              const player_layout_scrim_t * scrim) {
    if (!image || !lv_obj_check_type(image, &lv_image_class)) return false;

    lv_obj_update_layout(image);
    int32_t width = lv_obj_get_width(image);
    int32_t height = lv_obj_get_height(image);
    if (width <= 0 || height <= 0 || width > PLAYER_COVER_FADE_MAX_DIMENSION ||
        height > PLAYER_COVER_FADE_MAX_DIMENSION ||
        (uint64_t)width * (uint64_t)height > PLAYER_COVER_FADE_MAX_BYTES) return false;

    player_cover_fade_data_t * data = calloc(1, sizeof(*data));
    if (!data) return false;
    data->pixels = malloc((size_t)width * (size_t)height);
    if (!data->pixels) {
        free(data);
        return false;
    }

    data->descriptor.header.magic = LV_IMAGE_HEADER_MAGIC;
    data->descriptor.header.cf = LV_COLOR_FORMAT_A8;
    data->descriptor.header.w = (uint16_t)width;
    data->descriptor.header.h = (uint16_t)height;
    data->descriptor.header.stride = (uint16_t)width;
    data->descriptor.data_size = (uint32_t)((size_t)width * (size_t)height);
    data->descriptor.data = data->pixels;
    if (scrim) data->scrim = *scrim;
    if (data->scrim.enabled && !data->scrim.base_fade) color = lv_color_hex(data->scrim.color);
    data->color = color;
    data->fade = image;
    data->original_width = (uint16_t)width;
    data->original_height = (uint16_t)height;
    data->original_size = data->descriptor.data_size;
    player_cover_fade_fill_alpha(data);

    return player_cover_fade_create_overlay(data);
}

static bool player_cover_fade_cached_source_matches(lv_obj_t * parent, lv_obj_t * overlay,
                                                     const player_cover_fade_data_t * data) {
    /* Plain: the overlay shows over an empty parent. Baked: the parent shows
     * the baked image, still matching the cover's geometry, and the overlay
     * is hidden. */
    bool baked = data->state == PLAYER_COVER_FADE_BAKED;
    if (lv_obj_has_flag(overlay, LV_OBJ_FLAG_HIDDEN) != baked) return false;
    if (baked) {
        if (lv_image_get_src(parent) != &data->baked_descriptor || !data->baked ||
            data->baked_descriptor.data != (const uint8_t *)data->baked ||
            data->baked_descriptor.header.cf != LV_COLOR_FORMAT_RGB565 ||
            data->baked_descriptor.header.w != data->original_width ||
            data->baked_descriptor.header.h != data->original_height) return false;
    } else if (lv_image_get_src(parent) != NULL) return false;
    return true;
}

bool player_cover_fade_cache_eligible(lv_obj_t * parent) {
    if (!parent || !lv_obj_check_type(parent, &lv_image_class) ||
        lv_obj_get_event_count(parent) != 0 ||
        lv_image_get_blend_mode(parent) != LV_BLEND_MODE_NORMAL ||
        lv_obj_get_child_count(parent) != 1 || !player_cover_fade_plain_object(parent, true) ||
        lv_obj_get_x(parent) != 0 || lv_obj_get_y(parent) != 0 ||
        lv_image_get_rotation(parent) != 0 || lv_image_get_scale_x(parent) != LV_SCALE_NONE ||
        lv_image_get_scale_y(parent) != LV_SCALE_NONE || lv_image_get_offset_x(parent) != 0 ||
        lv_image_get_offset_y(parent) != 0 ||
        lv_obj_get_style_image_opa(parent, LV_PART_MAIN) != LV_OPA_COVER ||
        lv_obj_get_style_image_recolor_opa(parent, LV_PART_MAIN) != LV_OPA_TRANSP ||
        lv_obj_get_style_recolor_recursive(parent, LV_PART_MAIN).alpha != 0 ||
        lv_obj_get_style_bitmap_mask_src(parent, LV_PART_MAIN) != NULL ||
        lv_image_get_bitmap_map_src(parent) != NULL) return false;

    lv_obj_t * overlay = lv_obj_get_child(parent, 0);
    if (!overlay || !lv_obj_check_type(overlay, &lv_image_class) ||
        lv_obj_get_child_count(overlay) != 0 ||
        lv_obj_get_event_count(overlay) != 1 || !player_cover_fade_plain_object(overlay, true) ||
        lv_image_get_blend_mode(overlay) != LV_BLEND_MODE_NORMAL ||
        lv_image_get_rotation(overlay) != 0 || lv_image_get_scale_x(overlay) != LV_SCALE_NONE ||
        lv_image_get_scale_y(overlay) != LV_SCALE_NONE || lv_image_get_offset_x(overlay) != 0 ||
        lv_image_get_offset_y(overlay) != 0 ||
        lv_image_get_inner_align(overlay) != LV_IMAGE_ALIGN_STRETCH ||
        lv_image_get_bitmap_map_src(overlay) != NULL ||
        lv_obj_get_style_image_opa(overlay, LV_PART_MAIN) != LV_OPA_COVER ||
        lv_obj_get_style_blend_mode(overlay, LV_PART_MAIN) != LV_BLEND_MODE_NORMAL) return false;

    lv_event_dsc_t * event_dsc = lv_obj_get_event_dsc(overlay, 0);
    if (!event_dsc || lv_event_dsc_get_cb(event_dsc) != player_cover_fade_delete_cb) return false;
    void * event_data = lv_event_dsc_get_user_data(event_dsc);
    if (!event_data || event_data != lv_obj_get_user_data(overlay) ||
        event_data != lv_image_get_src(overlay)) return false;
    player_cover_fade_data_t * data = event_data;
    if (event_dsc != data->delete_event ||
        data->descriptor.header.magic != LV_IMAGE_HEADER_MAGIC ||
        data->descriptor.header.cf != LV_COLOR_FORMAT_A8 || data->descriptor.header.flags != 0 ||
        data->descriptor.header.w != data->original_width ||
        data->descriptor.header.h != data->original_height ||
        data->descriptor.header.stride != data->original_width ||
        data->descriptor.data_size != data->original_size ||
        data->descriptor.data != data->pixels || !data->pixels || data->descriptor.reserved != NULL ||
        data->descriptor.reserved_2 != NULL ||
        lv_color_to_u32(lv_obj_get_style_image_recolor(overlay, LV_PART_MAIN)) != lv_color_to_u32(data->color) ||
        lv_obj_get_style_image_recolor_opa(overlay, LV_PART_MAIN) != LV_OPA_COVER) return false;

    if (!player_cover_fade_cached_source_matches(parent, overlay, data)) return false;

    lv_obj_update_layout(parent);
    lv_obj_update_layout(overlay);
    int32_t width = data->original_width;
    int32_t height = data->original_height;
    return lv_obj_get_width(parent) == width && lv_obj_get_height(parent) == height &&
           lv_obj_get_width(overlay) == width && lv_obj_get_height(overlay) == height &&
           lv_obj_get_x(overlay) == 0 && lv_obj_get_y(overlay) == 0 &&
           lv_image_get_src_width(overlay) == width && lv_image_get_src_height(overlay) == height;
}
