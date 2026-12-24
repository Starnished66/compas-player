/* Finds the widgets of a player layout by role and gives them their behaviour. */
#include "gui_player_internal.h"
#include "../transport/player_transport_images.h"
#include "gui_lyrics.h"
#include "lvgl/src/core/lv_obj_event_private.h"
#include "lvgl/src/misc/lv_area_private.h"
#include "../../../core/system/runtime/board_config.h"
#include "../../shell/gui_shell_internal.h"
#include "../../shell/gui_reload.h"
#include "../../effects/dithered_gradient.h"
#include "../layout/player_layout_internal.h"
#include "../transport/player_seekbar.h"
#include "../transport/player_seek_input.h"
#include "../artwork/player_lyrics_backdrop.h"
#include "../artwork/player_backdrop.h"
#include "../artwork/player_cover.h"
#include "../../widgets/controls/star_rating.h"

static bool player_obj_is_ancestor_of(const lv_obj_t * ancestor, const lv_obj_t * obj) {
    for (const lv_obj_t * p = obj ? lv_obj_get_parent(obj) : NULL; p; p = lv_obj_get_parent(p)) {
        if (p == ancestor) return true;
    }
    return false;
}

/* Looks a role up and keeps it only if it is one of the expected widget
 * types; a wrong-typed optional widget is treated as absent. */
static lv_obj_t * player_find_role(lv_obj_t * scr, const char * role, const lv_obj_class_t * expected_class) {
    lv_obj_t * obj = lv_obj_find_by_name(scr, role);
    if (obj && expected_class && !lv_obj_check_type(obj, expected_class)) {
        fprintf(stderr, "Warning: player layout: '%s' is not a %s, ignoring it\n", role,
                expected_class == &lv_label_class ? "label" :
                expected_class == &lv_image_class ? "image" : "slider");
        return NULL;
    }
    return obj;
}

/* Hit area of a transport icon. The built-in layout keeps its authored
 * numbers; any other layout derives the area from where the icon ended up,
 * at least 44x44 like the built-in one. */
static void player_hit_area(lv_obj_t * icon, int32_t builtin_center_x, int32_t builtin_size, int32_t builtin_center_y,
                            int32_t * center_x, int32_t * width, int32_t * top, int32_t * bottom_exclusive) {
    int32_t w, h, cy;
    if (player_layout_builtin) {
        w = h = builtin_size;
        *center_x = builtin_center_x;
        cy = builtin_center_y;
    } else {
        lv_area_t area;
        lv_obj_get_coords(icon, &area);
        w = lv_area_get_width(&area);
        h = lv_area_get_height(&area);
        *center_x = area.x1 + w / 2;
        cy = area.y1 + h / 2;
    }
    if (w < 44) w = 44;
    if (h < 44) h = 44;
    *width = w;
    *top = cy - h / 2;
    *bottom_exclusive = cy + (h + 1) / 2;
}

static lv_obj_t * player_add_hit_target(lv_obj_t * scr, lv_obj_t * icon, int32_t builtin_center_x,
                                        int32_t builtin_size, int32_t builtin_center_y, lv_event_cb_t cb,
                                        lv_color_t debug_color) {
    int32_t center_x, width, top, bottom;
    player_hit_area(icon, builtin_center_x, builtin_size, builtin_center_y, &center_x, &width, &top, &bottom);
    lv_obj_t * hit = player_add_transport_hit_target(scr, center_x, width, top, bottom, cb, debug_color);
    player_inline_lyrics_add_hit_target(hit);
    return hit;
}

static player_transport_btn_ctx_t * player_skip_ctx_new(lv_obj_t * icon, const char * normal, const char * pressed) {
    player_transport_btn_ctx_t * ctx = malloc(sizeof(*ctx));
    if (ctx) *ctx = (player_transport_btn_ctx_t){ icon, normal, pressed };
    return ctx;
}

/* Prev/next hit target; ctx owns the icon swap and is freed with the target. */
static lv_obj_t * player_add_skip_hit_target(lv_obj_t * scr, lv_obj_t * icon, player_transport_btn_ctx_t * ctx,
                                             int32_t center_x, int32_t center_y, lv_event_cb_t cb,
                                             lv_color_t debug_color, int direction) {
    lv_obj_t * hit = player_add_hit_target(scr, icon, center_x, player_s(56), center_y, cb, debug_color);
    lv_obj_add_event_cb(hit, player_transport_btn_press_event_cb, LV_EVENT_PRESSED, ctx);
    lv_obj_add_event_cb(hit, player_transport_btn_press_event_cb, LV_EVENT_RELEASED, ctx);
    lv_obj_add_event_cb(hit, player_transport_btn_press_event_cb, LV_EVENT_PRESS_LOST, ctx);
    lv_obj_add_event_cb(hit, player_transport_btn_ctx_delete_cb, LV_EVENT_DELETE, ctx);
    player_seek_input_bind_transport_target(hit, direction);
    return hit;
}

static void player_add_lyrics_control(lv_obj_t * obj) {
    player_inline_lyrics_add_control(obj);
}

static void player_screen_loaded_cb(lv_event_t * e) {
    (void) e;
    player_timeline_play(player_timeline_screen_enter, NULL, NULL, NULL);
}

/* A layout's own glyphs and captions, outside the fixed roles, follow the
 * backdrop too when named for it: images "glyph_*" take the transport tint
 * and labels "caption_*" the muted text color. */
static void player_style_named_extras(lv_obj_t * obj) {
    uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; i++) {
        lv_obj_t * child = lv_obj_get_child(obj, (int32_t) i);
        const char * name = lv_obj_get_name(child);
        if (name && strcmp(name, "quality_icon") == 0 && lv_obj_check_type(child, &lv_image_class)) {
            lv_obj_add_style(child, gui_theme_accent_style(), 0);
            lv_obj_set_style_bg_opa(child, LV_OPA_TRANSP, 0);
            lv_obj_set_style_image_recolor_opa(child, LV_OPA_COVER, 0);
        }
        else if (name && strcmp(name, "accent_background") == 0 && lv_obj_check_type(child, &lv_obj_class)) {
            lv_obj_add_style(child, gui_theme_accent_style(), 0);
            dithered_gradient_attach(child, player_artwork_cache_idle);
        }
        else if (name && strncmp(name, "glyph_", 6) == 0 && lv_obj_check_type(child, &lv_image_class))
            lv_obj_add_style(child, gui_player_backdrop_icon_style(), 0);
        else if (name && strncmp(name, "caption_", 8) == 0 && lv_obj_check_type(child, &lv_label_class))
            lv_obj_add_style(child, gui_player_backdrop_text_style(true), 0);
        player_style_named_extras(child);
    }
}

bool gui_player_lyrics_animation_in_progress(void) {
    return player_inline_lyrics_is_animating();
}

static lv_obj_t * player_inline_current_screen(void) { return player_screen; }

static bool player_inline_setting_lyrics_enabled(void) { return current_settings.lyrics_enabled; }
static void player_inline_pause_artwork_cache_timer(void) {
    player_cover_cache_timer_pause();
}

player_inline_lyrics_view_t player_inline_view_for_bind(
    lv_obj_t * screen, lv_obj_t * cover_fade, lv_obj_t * lyrics_area,
    lv_anim_timeline_t * lyrics_open, lv_anim_timeline_t * lyrics_close,
    bool backdrop_contains_cover) {
    return (player_inline_lyrics_view_t) {
        .screen = screen,
        .cover_card_obj = cover_card,
        .cover_image = cover_img,
        .cover_thumbnail = player_cover_thumbnail,
        .cover_fade = cover_fade,
        .overlay = player_overlay_panel,
        .title = song_title_label,
        .artist = artist_label,
        .album = album_label,
        .favorite_circle_obj = favorite_circle,
        .lyrics_area = lyrics_area,
        .lyrics_open = lyrics_open,
        .lyrics_close = lyrics_close,
        .builtin_layout = player_layout_builtin,
        .artist_is_standin = player_artist_standin,
        .album_is_standin = player_album_standin,
        .backdrop_contains_cover = backdrop_contains_cover,
        .cover_size_changed_cb = player_cover_size_changed_cb,
        .current_screen = player_inline_current_screen,
        .query_cover = player_inline_query_cover,
        .lyrics_enabled = player_inline_setting_lyrics_enabled,
        .display_refresh_allowed = gui_display_refresh_allowed,
        .fit_cover_img_to_card = fit_cover_img_to_card,
        .pause_artwork_cache_timer = player_inline_pause_artwork_cache_timer,
        .mark_transition_dirty = player_transition_mark_dirty,
        .timeline_play = player_timeline_play,
    };
}

/* Finds and validates a layout's roles. Roles and their contract:
 * docs/reference/PLAYER_LAYOUTS.md. Returns false, with no global assigned and nothing
 * attached, when a required role is missing or of the wrong type, so the
 * caller can discard the tree and fall back to the built-in layout. */
bool player_find_roles(lv_obj_t * scr, player_roles_t * r) {
    /* Everything that can fail comes first. */
    r->cover_card = player_find_role(scr, "cover_card", NULL);
    r->cover_img = player_find_role(scr, "cover_img", &lv_image_class);
    r->title = player_find_role(scr, "title", &lv_label_class);
    r->play = player_find_role(scr, "play_btn", &lv_image_class);
    r->progress = player_find_role(scr, "progress_slider", NULL);
    if (!player_seekbar_is_supported(r->progress)) r->progress = NULL;
    const char * missing = !r->cover_card ? "cover_card" : !r->cover_img ? "cover_img" : !r->title ? "title" :
                           !r->play ? "play_btn" : !r->progress ? "progress_slider" : NULL;
    if (missing) {
        fprintf(stderr, "Warning: player layout: required widget '%s' is missing or has the wrong type\n", missing);
        return false;
    }
    if (!player_seekbar_configure(r->progress)) return false;
    r->overlay = player_find_role(scr, "overlay_panel", NULL);
    r->layout_has_overlay = r->overlay != NULL;
    r->background = player_find_role(scr, "background_img", &lv_image_class);
    r->artist = player_find_role(scr, "artist", &lv_label_class);
    r->album = player_find_role(scr, "album", &lv_label_class);
    r->fav_circle = player_find_role(scr, "favorite_circle", NULL);
    r->fav_icon = player_find_role(scr, "favorite_icon", &lv_image_class);
    r->pill = player_find_role(scr, "quality_pill", NULL);
    r->badge = player_find_role(scr, "format_badge", &lv_label_class);
    r->pos = player_find_role(scr, "pos_label", &lv_label_class);
    r->dur = player_find_role(scr, "dur_label", &lv_label_class);
    r->count = player_find_role(scr, "song_count", &lv_label_class);
    r->order = player_find_role(scr, "order_btn", &lv_image_class);
    r->prev = player_find_role(scr, "prev_btn", &lv_image_class);
    r->next = player_find_role(scr, "next_btn", &lv_image_class);
    r->more = player_find_role(scr, "more_btn", &lv_image_class);
    r->dismiss = player_find_role(scr, "dismiss_btn", NULL);
    r->volume = player_find_role(scr, "volume_slider", &lv_slider_class);
    r->lyrics_area = player_find_role(scr, "lyrics_area", NULL);
    r->lyrics_backdrop = player_find_role(scr, "lyrics_backdrop", NULL);
    r->lyrics_dim = player_find_role(scr, "lyrics_dim", NULL);
    if (!r->lyrics_dim) r->lyrics_dim = player_find_role(scr, "panorama_lyrics_dim", NULL);
    r->lyrics_active = player_find_role(scr, "lyrics_active", &lv_label_class);
    r->lyrics_toggle = player_find_role(scr, "lyrics_toggle", NULL);
    r->cover_thumbnail = player_find_role(scr, "cover_thumbnail", &lv_image_class);
    r->play_circle = player_find_role(scr, "play_circle", NULL);
    r->transport_color = player_find_role(scr, "transport_color", &lv_label_class);
    r->cover_fade = player_find_role(scr, "cover_fade", &lv_image_class);

    r->prev_ctx = r->prev ?
        player_skip_ctx_new(r->prev, "playing_plane/btn_prev.png", "playing_plane/btn_prev_s.png") : NULL;
    r->next_ctx = r->next ?
        player_skip_ctx_new(r->next, "playing_plane/btn_next.png", "playing_plane/btn_next_s.png") : NULL;
    if ((r->prev && !r->prev_ctx) || (r->next && !r->next_ctx)) {
        free(r->prev_ctx);
        free(r->next_ctx);
        return false;
    }

    return true;
}

void player_publish_roles(lv_obj_t * scr, player_roles_t * r) {
    /* Hidden-but-required internals: frosted-background code and the volume
     * mirror assume they exist whatever the layout draws. */
    if (!r->overlay) {
        r->overlay = lv_obj_create(scr);
        lv_obj_set_name_static(r->overlay, "overlay_panel");
        player_init_overlay_panel(r->overlay);
        lv_obj_move_to_index(r->overlay, 0);
    }
    if (!r->background) r->background = player_create_hidden_background_img(r->overlay);
    if (!r->volume) {
        r->volume = lv_slider_create(scr);
        lv_obj_set_name_static(r->volume, "volume_slider");
        lv_obj_add_flag(r->volume, LV_OBJ_FLAG_HIDDEN);
    } else if (!player_layout_builtin) {
        /* A visible volume_slider is an indicator only; the volume popup and
         * the quick drawer own volume changes. */
        lv_obj_remove_flag(r->volume, LV_OBJ_FLAG_CLICKABLE);
    }

    player_overlay_panel = r->overlay;
    player_background_img = r->background;
    cover_card = r->cover_card;
    cover_img = r->cover_img;
    player_cover_thumbnail = r->cover_thumbnail;
    player_play_circle = r->play_circle;
    /* Only a descendant was baked into the card snapshot. Older XMLs may
     * keep their fade beside the card; leave that live overlay visible. */
    song_title_label = r->title;
    artist_label = r->artist;
    album_label = r->album;
    player_artist_standin = !r->artist;
    player_album_standin = !r->album;
    if (!artist_label) artist_label = player_create_hidden_label(scr);
    if (!album_label) album_label = player_create_hidden_label(scr);
    /* Bind on the actual artist/album role widgets, including XML layouts.
     * player_bind_widgets() runs once for each newly built player tree; role
     * rebinding after a UI reload therefore gets fresh callbacks without
     * accumulating duplicate event handlers on reused labels. */
    if (r->artist && strcmp(player_layouts_get_interactions()->artist_action, "none") != 0) {
        lv_obj_add_flag(r->artist, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r->artist, player_now_playing_group_click_cb,
                            LV_EVENT_CLICKED, (void *) (intptr_t) 0);
    }
    if (r->album && strcmp(player_layouts_get_interactions()->album_action, "none") != 0) {
        lv_obj_add_flag(r->album, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r->album, player_now_playing_group_click_cb,
                            LV_EVENT_CLICKED, (void *) (intptr_t) 1);
    }
    favorite_circle = r->fav_circle;
    quality_pill = r->pill;
    format_badge_label = r->badge;
    player_pos_label = r->pos;
    player_dur_label = r->dur;
    song_count_label = r->count;
    player_order_icon = r->order;
    prev_btn = r->prev;
    play_btn = r->play;
    next_btn = r->next;
    progress_slider = r->progress;
    player_dismiss_btn = r->dismiss;
    volume_slider = r->volume;
}

/* An invisible back button stays tappable: hit-testing ignores opacity.
 * Layered opacity, because layout timelines fade the plain opacity in and
 * out with the lyrics; at zero LVGL skips drawing it entirely. */
void player_apply_dismiss_opa(lv_obj_t * dismiss) {
    bool hidden = current_settings.hide_player_topbar && current_settings.hide_player_back_button;
    lv_obj_set_style_opa_layered(dismiss, hidden ? LV_OPA_TRANSP : LV_OPA_COVER, LV_PART_MAIN);
}

void player_bind_lyrics_look(lv_obj_t * scr, const player_roles_t * r) {
    /* Lyrics placement and colors, read once. The area's own text color and
     * alignment style the normal lines, `lyrics_active` the current one. The
     * area must not take taps meant for what lies under it; the lyrics list
     * handles its own. */
    gui_lyrics_look_t lyrics_look = { 0 };
    lyrics_look.active_marker = player_find_role(scr, "lyrics_marker", NULL) != NULL;
    if (r->lyrics_area) {
        lv_style_value_t value;
        lv_obj_remove_flag(r->lyrics_area, LV_OBJ_FLAG_CLICKABLE);
        if (lv_obj_get_local_style_prop(r->lyrics_area, LV_STYLE_TEXT_COLOR, &value, LV_PART_MAIN) == LV_STYLE_RES_FOUND) {
            lyrics_look.has_normal = true;
            lyrics_look.normal = value.color;
        }
        if (lv_obj_get_local_style_prop(r->lyrics_area, LV_STYLE_TEXT_ALIGN, &value, LV_PART_MAIN) == LV_STYLE_RES_FOUND) {
            lyrics_look.has_align = true;
            lyrics_look.align = (lv_text_align_t) value.num;
        }
        lyrics_look.on_empty_tap = player_inline_lyrics_area_empty_tap_cb;
    }
    if (r->lyrics_active) {
        lyrics_look.has_active = true;
        lyrics_look.active = lv_obj_get_style_text_color(r->lyrics_active, LV_PART_MAIN);
    }
    gui_lyrics_set_look(&lyrics_look);
    if (r->lyrics_toggle) {
        lv_obj_add_flag(r->lyrics_toggle, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r->lyrics_toggle, player_inline_lyrics_cover_tap_cb, LV_EVENT_CLICKED, NULL);
    }
    if (player_cover_thumbnail) {
        lv_obj_add_event_cb(player_cover_thumbnail, player_inline_lyrics_cover_tap_cb, LV_EVENT_CLICKED, NULL);
        player_inline_lyrics_update_thumbnail_clickable(player_cover_thumbnail);
    }
}

void player_style_custom_layout(lv_obj_t * scr, const player_roles_t * r) {
    if (player_layout_builtin) return;
    /* Custom layouts style themselves, but inherit the theme's text colors
     * and the accent so a light/dark or accent change still reaches them.
     * Local XML style properties outrank these shared styles. The built-in
     * creator applies the same styles itself, in its original order. */
    if (player_play_circle) lv_obj_add_style(player_play_circle, gui_theme_accent_style(), 0);
    if (r->transport_color) {
        lv_color_t color = lv_obj_get_style_text_color(r->transport_color, 0);
        lv_obj_t * icons[] = { r->order, r->play, r->prev, r->next, r->more,
                              player_find_role(scr, "lyrics_icon", &lv_image_class),
                              r->lyrics_toggle && lv_obj_check_type(r->lyrics_toggle, &lv_image_class) ? r->lyrics_toggle : NULL };
        for (unsigned i = 0; i < sizeof(icons) / sizeof(icons[0]); ++i) {
            if (!icons[i]) continue;
            lv_obj_set_style_image_recolor(icons[i], color, 0);
            lv_obj_set_style_image_recolor_opa(icons[i], LV_OPA_COVER, 0);
        }
    }
    lv_obj_t * dismiss = player_find_role(scr, "dismiss_icon", &lv_image_class);
    if (dismiss) {
        const void * src = lv_image_get_src(dismiss);
        bool breeze = src && lv_image_src_get_type(src) == LV_IMAGE_SRC_FILE &&
                      strcmp(src, text_glyph_asset("titlebar/breeze_back.png")) == 0;
        style_titlebar_icon(dismiss, breeze);
    }
    lv_obj_t * primary[] = { r->title, r->count };
    lv_obj_t * muted[] = { r->artist, r->album, r->badge, r->pos, r->dur };
    for (unsigned i = 0; i < sizeof(primary) / sizeof(primary[0]); ++i)
        if (primary[i]) lv_obj_add_style(primary[i], gui_player_backdrop_text_style(false), 0);
    for (unsigned i = 0; i < sizeof(muted) / sizeof(muted[0]); ++i)
        if (muted[i]) lv_obj_add_style(muted[i], gui_player_backdrop_text_style(true), 0);
    /* Local recolors (transport_color above) outrank this style. */
    lv_obj_t * glyphs[] = { r->order, r->prev, r->next, r->more };
    for (unsigned i = 0; i < sizeof(glyphs) / sizeof(glyphs[0]); ++i)
        if (glyphs[i]) lv_obj_add_style(glyphs[i], gui_player_backdrop_icon_style(), 0);
    backdrop_styles_init();
    lv_obj_add_style(r->progress, player_backdrop_progress_style(lv_obj_check_type(r->progress, &lv_arc_class)), LV_PART_MAIN);
    lv_obj_t * surfaces[] = { player_layout_root, r->cover_card, r->overlay, r->lyrics_backdrop, r->lyrics_dim, r->lyrics_area,
                              r->fav_circle, r->pill, r->count };
    for (unsigned i = 0; i < sizeof(surfaces) / sizeof(surfaces[0]); ++i)
        if (surfaces[i]) lv_obj_add_style(surfaces[i], player_backdrop_surface_style(), 0);
    player_style_named_extras(scr);
    lv_obj_add_style(r->progress, gui_theme_accent_style(), LV_PART_INDICATOR);
    lv_obj_add_style(r->progress, gui_theme_accent_knob_style(), LV_PART_KNOB);
    if (r->fav_circle) lv_obj_add_style(r->fav_circle, gui_theme_accent_outline_style(), 0);
    lv_obj_t * pressable[] = { r->order, r->play, r->more };
    for (unsigned i = 0; i < sizeof(pressable) / sizeof(pressable[0]); ++i)
        if (pressable[i]) lv_obj_add_style(pressable[i], &icon_press_style, LV_STATE_PRESSED);

    /* The built-in creator sets these while it builds, because it sizes
     * its transport row from them. */
    gui_player_prepare_play_btn_images();
    lv_image_set_src(r->play, gui_player_play_btn_image_src(audio_is_playing()));
    if (r->order) lv_image_set_src(r->order, asset_path(play_mode_icon_asset((play_mode_t) current_settings.play_mode)));
    if (!lv_image_get_src(r->cover_img)) lv_image_set_src(r->cover_img, asset_path("playing_plane/default_cover_565.png"));
}

void player_bind_progress(lv_obj_t * scr, const player_roles_t * r) {
    player_seekbar_set_value(r->progress, 0);
    lv_obj_set_ext_click_area(r->progress, player_y(20));
    lv_obj_add_event_cb(r->progress, player_progress_slider_event_cb, LV_EVENT_ALL, NULL);
    register_swipe_dead_zone(r->progress);
    if (lv_obj_check_type(r->progress, &lv_arc_class)) {
        lv_obj_add_style(r->progress, gui_theme_accent_style(), LV_PART_INDICATOR);
        lv_obj_add_style(r->progress, gui_theme_accent_knob_style(), LV_PART_KNOB);
        lv_obj_set_style_border_width(r->progress, 0, LV_PART_KNOB);
        lv_obj_set_style_arc_width(r->progress, lv_obj_get_style_arc_width(r->progress, LV_PART_MAIN), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(r->progress, LV_OPA_COVER, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(r->progress, true, LV_PART_INDICATOR);
        lv_obj_set_style_pad_all(r->progress, player_s(5), LV_PART_KNOB);
    }
    lv_obj_t * seek_style = player_find_role(scr, "seek_style", &lv_label_class);
    player_waveform_seekbar = seek_style &&
        player_seekbar_attach(r->progress, lv_label_get_text(seek_style));
    if (player_waveform_seekbar) {
        /* The waveform itself is taller than a normal rail. Keep a 44px
         * target without extending over the last lines of the lyrics. */
        lv_obj_update_layout(r->progress);
        int32_t extra = (44 - lv_obj_get_height(r->progress) + 1) / 2;
        lv_obj_set_ext_click_area(r->progress, extra > 0 ? extra : 0);
    }
}

/* Keep cover taps outside the rating target and let gestures reach the shell. */
static void player_cover_hit_test(lv_event_t * e) {
    lv_obj_t * hit = lv_event_get_user_data(e);
    if (lv_obj_has_flag(hit, LV_OBJ_FLAG_HIDDEN)) return;
    lv_hit_test_info_t * info = lv_event_get_param(e);
    lv_area_t area;
    lv_obj_get_coords(hit, &area);
    if (lv_area_is_point_on(&area, info->point, 0)) info->res = false;
}

static int32_t player_rating_hit_size(void) {
    return LV_MAX(48, BOARD_SCALE_PX(72));
}

/* The star and its disc on the cover; the touch area stays the full hit size. */
static int32_t player_rating_cover_circle_size(void) {
    return LV_MAX(39, BOARD_SCALE_PX(58));
}

static bool player_rating_intersects(lv_obj_t * obj, const lv_area_t * area) {
    lv_area_t other, overlap;
    lv_obj_get_click_area(obj, &other);
    if (!lv_area_intersect(&overlap, area, &other)) return false;
    if (!lv_obj_check_type(obj, &lv_arc_class)) return true;
    /* A seek ring's bounding box includes the usable cover inside it. */
    for (int32_t y = overlap.y1; y <= overlap.y2; y++)
        for (int32_t x = overlap.x1; x <= overlap.x2; x++) {
            lv_point_t point = {x, y};
            if (lv_obj_hit_test(obj, &point)) return true;
        }
    return false;
}

static bool player_rating_overlaps(lv_obj_t * obj, const lv_area_t * area,
                                   const player_roles_t * r) {
    if (obj == r->fav_circle || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return false;
    bool target = obj == r->pill || obj == r->count || obj == r->lyrics_toggle;
    target |= lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE) && lv_obj_get_child_count(obj) == 0;
    if (target && obj != r->cover_img && obj != r->cover_card &&
        player_rating_intersects(obj, area)) return true;
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++)
        if (player_rating_overlaps(lv_obj_get_child(obj, i), area, r)) return true;
    return false;
}

static void player_rating_avoid_targets(lv_obj_t * scr, const player_roles_t * r) {
    lv_area_t area, card;
    lv_obj_get_coords(r->fav_circle, &area);
    lv_obj_get_coords(r->cover_card, &card);
    int32_t offset = 0;
    /* Keep the corner placement unless a layout puts another target there.
     * Moving up the diagonal also stays inside rounded cover corners. */
    while (player_rating_overlaps(scr, &area, r) &&
           area.x1 > card.x1 && area.y1 > card.y1) {
        area.x1--; area.x2--; area.y1--; area.y2--;
        offset++;
    }
    if (!offset) return;
    lv_obj_set_x(r->fav_circle, lv_obj_get_style_x(r->fav_circle, 0) - offset);
    lv_obj_set_y(r->fav_circle, lv_obj_get_style_y(r->fav_circle, 0) - offset);
    lv_obj_update_layout(scr);
}

/* The rating anchor sits on the cover card (corner placement) rather than elsewhere in the layout. */
static bool player_rating_on_cover(const player_roles_t * r) {
    return player_obj_is_ancestor_of(r->cover_card, r->fav_circle);
}

/* Square hit area of `size` centred on the control and kept inside `bounds`. */
static lv_area_t player_rating_hit_area(const lv_area_t * control, const lv_area_t * bounds, int32_t size) {
    int32_t x = LV_CLAMP(bounds->x1, (control->x1 + control->x2 + 1 - size) / 2, bounds->x2 + 1 - size);
    int32_t y = LV_CLAMP(bounds->y1, (control->y1 + control->y2 + 1 - size) / 2, bounds->y2 + 1 - size);
    lv_area_t area = {x, y, x + size - 1, y + size - 1};
    return area;
}

/* A layout anchor beside the transport row shares space with other targets:
 * shrink the centred hit area until it is clear, but not below the anchor or
 * the control it must contain. */
static lv_area_t player_rating_hit_area_clear(lv_obj_t * scr, const player_roles_t * r,
                                              const lv_area_t * control) {
    lv_area_t bounds;
    lv_obj_get_coords(scr, &bounds);
    int32_t floor_size = LV_MAX(LV_MIN(lv_obj_get_width(r->fav_circle), lv_obj_get_height(r->fav_circle)),
                                lv_area_get_width(control));
    int32_t size = LV_MAX(player_rating_hit_size(), floor_size);
    lv_area_t area = player_rating_hit_area(control, &bounds, size);
    while (player_rating_overlaps(scr, &area, r) && size > floor_size) {
        size = LV_MAX(size - 2, floor_size);
        area = player_rating_hit_area(control, &bounds, size);
    }
    return area;
}

static void player_bind_rating_hit(lv_obj_t * scr, const player_roles_t * r) {
    if (!player_rating_control) return;
    lv_obj_update_layout(scr);
    const bool on_cover = player_rating_on_cover(r);
    if (on_cover) player_rating_avoid_targets(scr, r);
    lv_area_t control, card;
    lv_obj_get_coords(player_rating_control, &control);
    lv_obj_get_coords(r->cover_card, &card);
    lv_area_t area = on_cover ? player_rating_hit_area(&control, &card, player_rating_hit_size())
                              : player_rating_hit_area_clear(scr, r, &control);
    lv_obj_t * hit = player_hit_rect(scr, area.x1, area.y1, lv_area_get_width(&area), lv_area_get_height(&area),
                                    favorite_icon_event_cb, lv_palette_main(LV_PALETTE_PINK));
    lv_obj_set_name_static(hit, "rating_hit");
    /* CLICKED also follows a long press: the handler acts on these two only. */
    lv_obj_add_event_cb(hit, favorite_icon_event_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(hit, favorite_icon_event_cb, LV_EVENT_LONG_PRESSED, NULL);
    player_forward_press(hit, player_rating_control);
    player_inline_lyrics_add_hit_target(hit);
    if (!on_cover) return;
    lv_obj_t * covers[] = {r->cover_card, r->cover_img};
    for (unsigned i = 0; i < sizeof(covers) / sizeof(covers[0]); i++) {
        lv_obj_add_flag(covers[i], LV_OBJ_FLAG_ADV_HITTEST);
        lv_obj_add_event_cb(covers[i], player_cover_hit_test, LV_EVENT_HIT_TEST, hit);
    }
}

void player_bind_transport_hits(lv_obj_t * scr, const player_roles_t * r) {
    lv_obj_update_layout(scr);
    player_inline_lyrics_reset_hit_targets();

    int32_t transport_center_y = 0;
    if (player_layout_builtin) {
#if defined(BOARD_TEMPOTEC_V1)
        lv_obj_t * transport_row = lv_obj_get_parent(r->play);
        transport_center_y = lv_obj_get_y(transport_row) + lv_obj_get_height(transport_row) / 2;
#else
        transport_center_y = player_y(645) + lv_obj_get_height(lv_obj_get_parent(r->play)) / 2;
#endif
    }

    lv_obj_t * order_hit = NULL, * prev_hit = NULL, * next_hit = NULL, * more_hit = NULL;
    if (r->order) {
        order_hit = player_add_hit_target(scr, r->order, player_x(57), player_s(56), transport_center_y,
                                          player_order_icon_event_cb, lv_palette_main(LV_PALETTE_RED));
        player_forward_press(order_hit, r->order);
    }
    if (r->prev) {
        prev_hit = player_add_skip_hit_target(scr, r->prev, r->prev_ctx, player_x(142), transport_center_y,
                                              prev_btn_event_cb, lv_palette_main(LV_PALETTE_GREEN), -1);
    }

    lv_obj_t * play_hit = player_add_hit_target(scr, player_play_circle ? player_play_circle : r->play,
                                                player_x(240), player_s(94), transport_center_y,
                                                play_btn_event_cb, lv_palette_main(LV_PALETTE_BLUE));
    player_forward_press(play_hit, r->play);

    if (r->next) {
        next_hit = player_add_skip_hit_target(scr, r->next, r->next_ctx, player_x(338), transport_center_y,
                                              next_btn_event_cb, lv_palette_main(LV_PALETTE_ORANGE), 1);
    }

    if (r->more) {
        more_hit = player_add_hit_target(scr, r->more, player_x(423), player_s(56), transport_center_y,
                                         more_icon_event_cb, lv_palette_main(LV_PALETTE_PURPLE));
        player_forward_press(more_hit, r->more);
    }

#ifdef UI_GESTURE_TRACE
    lv_obj_t * traced[] = { order_hit, play_hit, prev_hit, next_hit, more_hit };
    for (unsigned i = 0; i < sizeof(traced) / sizeof(traced[0]); ++i)
        if (traced[i]) lv_obj_add_event_cb(traced[i], player_debug_transport_btn_cb, LV_EVENT_ALL, NULL);
#else
    (void) order_hit; (void) prev_hit; (void) next_hit; (void) more_hit;
#endif

    player_bind_rating_hit(scr, r);
}

void player_bind_lyrics_pane(lv_obj_t * scr, const player_roles_t * r, player_inline_lyrics_view_t * view) {
    const bool builtin = player_layout_builtin;
    /* Controls the lyrics view hides, for layouts whose tree is not a flat
     * list of the screen's children. Never a container of the cover or the
     * metadata, which stay visible. */
    player_inline_lyrics_reset_controls();
    if (!builtin) {
        lv_obj_t * controls[] = { r->order, r->prev, r->play, r->next, r->more, r->progress, r->pos, r->dur, r->pill,
                                  r->fav_circle, r->dismiss, r->count };
        lv_obj_t * kept[] = { r->cover_card, r->title, r->artist, r->album };
        for (unsigned i = 0; i < sizeof(controls) / sizeof(controls[0]); ++i) {
            bool hide = controls[i] != NULL;
            for (unsigned k = 0; hide && k < sizeof(kept) / sizeof(kept[0]); ++k)
                if (kept[k] && (kept[k] == controls[i] || player_obj_is_ancestor_of(controls[i], kept[k]) ||
                                player_obj_is_ancestor_of(kept[k], controls[i]))) hide = false;
            if (hide) player_add_lyrics_control(controls[i]);
        }
    }

    /* Named timelines an XML layout may provide; resolved once, here. */
    if (!builtin && player_layout_root) {
        view->lyrics_open = player_layouts_find_timeline(player_layout_root, "lyrics_open");
        view->lyrics_close = player_layouts_find_timeline(player_layout_root, "lyrics_close");
        player_timeline_track_change = player_layouts_find_timeline(player_layout_root, "track_change");
        player_timeline_screen_enter = player_layouts_find_timeline(player_layout_root, "screen_enter");
        if (player_timeline_screen_enter)
            lv_obj_add_event_cb(scr, player_screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
    }

    lv_obj_t * backdrop = r->lyrics_backdrop ? r->lyrics_backdrop :
        (r->layout_has_overlay && !r->lyrics_dim && !r->lyrics_area ? r->overlay : NULL);
    if (backdrop && !r->lyrics_dim && !r->lyrics_area) {
        /* Static caches may contain backgrounds, never live metadata or
         * controls. A plugin can place these roles anywhere in its tree. */
        lv_obj_t * live[] = { r->cover_card, r->title, r->artist, r->album, r->order, r->prev,
            r->play, r->next, r->more, r->progress, r->pos, r->dur, r->pill, r->fav_circle,
            r->dismiss, r->count, r->volume };
        for (unsigned i = 0; i < sizeof(live) / sizeof(live[0]); ++i) {
            if (live[i] && (live[i] == backdrop || player_obj_is_ancestor_of(backdrop, live[i]))) {
                backdrop = NULL;
                break;
            }
        }
    }
    view->backdrop_contains_cover = backdrop && player_obj_is_ancestor_of(backdrop, r->cover_card);
    player_lyrics_backdrop_bind(backdrop, r->lyrics_dim, r->lyrics_area,
                                view->lyrics_open, view->lyrics_close);
    player_inline_lyrics_bind_pane(view);
}

lv_obj_t * gui_player_rating_control(void) {
    return player_rating_control;
}

void gui_player_set_rating_visible(bool visible) {
    if (player_rating_hidden == !visible) return;
    player_rating_hidden = !visible;
    if (gui_player_get_screen()) gui_player_layout_reload_request();
}

bool gui_player_rating_visible(void) {
    return !player_rating_hidden;
}

static void player_rating_sync_colors(lv_obj_t * source) {
    if (!player_rating_control) return;
    lv_color_t color;
    if (source && lv_obj_check_type(source, &lv_label_class))
        color = lv_obj_get_style_text_color(source, 0);
    else if (source && lv_obj_get_style_image_recolor_opa(source, 0) == LV_OPA_COVER)
        color = lv_obj_get_style_image_recolor(source, 0);
    else {
        lv_style_value_t text;
        lv_style_get_prop(gui_player_backdrop_text_style(false), LV_STYLE_TEXT_COLOR, &text);
        color = text.color;
    }
    star_rating_set_colors(player_rating_control, color, color);
}

static void player_rating_style_changed(lv_event_t * e) {
    player_rating_sync_colors(lv_event_get_current_target(e));
}

void player_bind_rating(const player_roles_t * r) {
    player_rating_control = NULL;
    if (!r->fav_circle) return;
    const bool on_cover = player_rating_on_cover(r);
    /* Off the cover the star is sized like the heart icon it replaces. */
    lv_obj_update_layout(r->fav_circle);
    int32_t star_px = LV_MAX(26, BOARD_SCALE_PX(39));
    if (!on_cover) {
        star_px = r->fav_icon ? lv_obj_get_width(r->fav_icon) : 0;
        if (star_px <= 0) star_px = lv_obj_get_height(r->fav_circle);
    }
    if (r->fav_icon) lv_obj_add_flag(r->fav_icon, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(r->fav_circle, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    player_rating_control = star_rating_create(r->fav_circle, star_px, true);
    if (!player_rating_control) return;
    lv_obj_t * source = r->transport_color ? r->transport_color : r->order ? r->order : r->title;
    player_rating_sync_colors(source);
    if (source) lv_obj_add_event_cb(source, player_rating_style_changed, LV_EVENT_STYLE_CHANGED, NULL);
    lv_obj_set_style_opa(player_rating_control, LV_OPA_60, LV_STATE_PRESSED);
    lv_obj_update_layout(player_rating_control);
    /* Off the cover the layout keeps the anchor's parent, position and size;
     * the control is centred in it and the digit may overhang it. */
    if (on_cover) star_rating_place_on_cover(r->fav_circle, r->cover_card, player_rating_cover_circle_size());
    else lv_obj_add_flag(r->fav_circle, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_center(player_rating_control);
    star_rating_set(player_rating_control, now_playing_stars);
}
