#include "screen_builders.h"
#include "screen_builders_internal.h"
#include "../lists/scroll_blit.h"
#include "lvgl/src/themes/lv_theme_private.h"
#include "lvgl/src/display/lv_display_private.h"
#include "lvgl/src/widgets/label/lv_label_private.h"
#include "lvgl/src/misc/lv_anim_private.h"
#include "lvgl/src/core/lv_global.h"

#include <string.h>
#include <stdlib.h>

lv_style_t list_row_style;
lv_style_t list_row_pressed_style;
lv_style_t pill_row_bg_style;
lv_style_t native_row_min_style;
lv_style_t icon_press_style;
static lv_style_t row_marquee_style;
static lv_anim_t row_marquee_anim;

typedef struct marquee_list_policy {
    lv_obj_t * list;
    lv_timer_t * timer;
    lv_obj_t * detail_name, * detail_title;
    lv_label_long_mode_t detail_previous_mode;
    int32_t detail_threshold;
    bool scrolling;
    bool visible;
    uint32_t resume_at;
    uint32_t last_scroll;
    struct marquee_list_policy * next;
} marquee_list_policy_t;

static marquee_list_policy_t * marquee_lists;
static void marquee_policy_reconcile(marquee_list_policy_t * policy);

static void marquee_policy_schedule(marquee_list_policy_t * policy, uint32_t delay) {
    if (!policy->timer) return;
    lv_timer_set_period(policy->timer, delay);
    lv_timer_reset(policy->timer);
    lv_timer_resume(policy->timer);
}

void ui_marquee_list_changed(lv_obj_t * list) {
    for (lv_obj_t * obj = list; obj; obj = lv_obj_get_parent(obj)) {
        for (marquee_list_policy_t * p = marquee_lists; p; p = p->next) {
            if (p->list != obj) continue;
            marquee_policy_schedule(p, 20);
            return;
        }
    }
}

static void marquee_label_changed_cb(lv_event_t * e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_SIZE_CHANGED || code == LV_EVENT_STYLE_CHANGED)
        ui_marquee_list_changed(lv_event_get_target(e));
}

/* Card tiles: a filled squircle card, no outline. */
#define ICON_GRID_TILE_RADIUS BOARD_SCALE_PX(20)

/* Theming: three shared, mutable-in-place bg_color styles, one per
 * "background category" the app has -- every screen root
 * (style_theme_screen_bg), every popup/EQ-card/slider-card
 * (style_theme_card_bg), and every list row (list_row_style itself,
 * reused directly -- no separate style needed, its bg_color just needs to
 * become live-mutable too). Declared here (not gui.c) since screen_builders.c
 * already owns list_row_style, the one existing precedent for a style
 * shared across both files; gui.c's plugin_manager bridge
 * (gui_plugin_set_background_color()) mutates whichever of these three a
 * plugin's plugin.set_background_color() call names, then
 * lv_obj_report_style_change()s it -- the exact same "shared style updated
 * in place + report_style_change" mechanism apply_accent_color() already
 * uses successfully for the app's existing accent color feature. Not
 * style_accent itself: that style already claims bg_color for its own
 * purpose (slider/switch fill), so reusing it here would wrongly tie
 * every screen's background to whatever accent color is picked. */
lv_style_t style_theme_screen_bg;
lv_style_t style_theme_card_bg;
lv_style_t style_theme_tile;
lv_style_t style_theme_tile_pressed;
lv_style_t style_theme_popup_surface;
lv_style_t style_theme_row_alternate;
lv_style_t style_theme_scrollbar;
lv_style_t style_theme_switch_track;
lv_style_t style_theme_switch_knob;

/* Same mechanism, for text color -- see screen_builders.h's own comment on
 * style_theme_text_primary/style_theme_text_muted for why destructive-red
 * and accent-tinted text are deliberately excluded. */
lv_style_t style_theme_text_primary;
lv_style_t style_theme_text_muted;

void gui_style_settings_dropdown(lv_obj_t * dropdown) {
    lv_obj_add_style(dropdown, &style_theme_card_bg, 0);
    lv_obj_add_style(dropdown, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(dropdown, gui_theme_font(GUI_FONT_ROLE_BODY), 0);
    lv_obj_set_style_border_width(dropdown, 0, 0);
    lv_obj_set_style_radius(dropdown, GUI_CORNER_RADIUS, 0);
    lv_obj_set_style_pad_all(dropdown, BOARD_SCALE_PX(16), 0);
    lv_obj_t * list = lv_dropdown_get_list(dropdown);
    lv_obj_add_style(list, &style_theme_card_bg, 0);
    lv_obj_add_style(list, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(list, gui_theme_font(GUI_FONT_ROLE_BODY), 0);
    lv_obj_add_style(list, gui_theme_accent_style(), LV_PART_SELECTED | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(list, lv_color_black(), LV_PART_SELECTED | LV_STATE_CHECKED);
    lv_obj_set_style_pad_ver(list, BOARD_SCALE_PX(12), 0);
}

/* Runtime geometry replaces the original panel-specific 448/464/476px
 * constants. Frameless Breeze list rows reach both page edges. */
int32_t screen_builders_active_display_width(void) {
    lv_display_t * display = lv_display_get_default();
    int32_t width = display ? lv_display_get_horizontal_resolution(display) : 480;
    return width > 0 ? width : 480;
}

/* The one scrollbar: shown while scrolling, then LVGL hides it again. Its
 * look lives in style_theme_scrollbar. */
void screen_builders_configure_scrollbar(lv_obj_t * obj) {
    lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_add_style(obj, &style_theme_scrollbar, LV_PART_SCROLLBAR);
}

lv_obj_t * build_song_list_body(lv_obj_t * screen) {
    lv_obj_t * list = lv_obj_create(screen);
    lv_obj_set_size(list, lv_pct(100), lv_display_get_vertical_resolution(lv_display_get_default()) -
                    STATUS_BAR_CLEARANCE - TITLE_ROW_HEIGHT - HOME_INDICATOR_CONTENT_INSET);
    lv_obj_align(list, LV_ALIGN_BOTTOM_MID, 0, -HOME_INDICATOR_CONTENT_INSET);
    lv_obj_set_style_bg_opa(list, 0, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_style_pad_top(list, GUI_ROW_GAP, 0);
    lv_obj_set_style_pad_bottom(list, BOARD_SCALE_PX(8), 0);
    lv_obj_set_style_pad_gap(list, GUI_ROW_GAP, 0);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    ui_marquee_list_enable(list);
    ui_scroll_blit_enable(list);
    return list;
}

int32_t ui_list_row_width(void) {
    return screen_builders_active_display_width() - 2 * GUI_LIST_SIDE_MARGIN;
}

/* Every switch, app-wide, in Breeze's form: a frame-grey track, the accent
 * when on (the accent style the switches already carry), and a knob in the
 * text color. A theme layer over LVGL's default reaches each lv_switch as it
 * is created, so no call site has to remember it. */
static lv_theme_t breeze_theme;
static void breeze_theme_apply(lv_theme_t * theme, lv_obj_t * obj) {
    (void)theme;
    if (lv_obj_check_type(obj, &lv_switch_class)) {
        lv_obj_set_size(obj, BOARD_SCALE_PX(72), BOARD_SCALE_PX(36));
        lv_obj_set_ext_click_area(obj, BOARD_MIN_TOUCH_PX / 2);
        lv_obj_add_style(obj, &style_theme_switch_track, LV_PART_MAIN);
        lv_obj_add_style(obj, &style_theme_switch_knob, LV_PART_KNOB);
    }
}
static void install_breeze_theme(void) {
    static bool installed;
    lv_display_t * display = lv_display_get_default();
    if (installed || !display) return;
    lv_theme_t * base = lv_display_get_theme(display);
    if (!base) return;
    breeze_theme = *base;
    lv_theme_set_parent(&breeze_theme, base);
    lv_theme_set_apply_cb(&breeze_theme, breeze_theme_apply);
    lv_display_set_theme(display, &breeze_theme);
    installed = true;
}

void screen_builders_init_list_row_style(void) {
    /* gui_reload.c's in-process UI reload calls this a second (or Nth) time
     * in the same process -- LVGL's own lv_style_init() header comment warns
     * against calling it on a style that already has properties ("Potential
     * memory leak"): it just lv_memzero()s the struct without freeing the
     * existing values_and_props allocation first, unlike lv_style_reset(),
     * which frees it before zeroing. Skip the reset on this function's
     * very-first-ever call (a freshly zero-initialized static lv_style_t has
     * no allocation to free, and LV_USE_ASSERT_STYLE builds would otherwise
     * trip lv_style_reset()'s own sentinel assert on it). */
    static bool already_initialized = false;
    if (already_initialized) {
        lv_style_reset(&list_row_style);
        lv_style_reset(&pill_row_bg_style);
        lv_style_reset(&native_row_min_style);
        lv_style_reset(&list_row_pressed_style);
        lv_style_reset(&icon_press_style);
        lv_style_reset(&row_marquee_style);
        lv_style_reset(&style_theme_screen_bg);
        lv_style_reset(&style_theme_card_bg);
        lv_style_reset(&style_theme_text_primary);
        lv_style_reset(&style_theme_text_muted);
        lv_style_reset(&style_theme_tile);
        lv_style_reset(&style_theme_tile_pressed);
        lv_style_reset(&style_theme_scrollbar);
        lv_style_reset(&style_theme_switch_track);
        lv_style_reset(&style_theme_switch_knob);
    }
    already_initialized = true;

    lv_style_init(&list_row_style);
    lv_style_init(&native_row_min_style);
    lv_style_set_min_height(&native_row_min_style, GUI_ROW_HEIGHT);
    lv_style_set_width(&list_row_style, LIST_ROW_WIDTH);
    lv_style_set_height(&list_row_style, LIST_ROW_HEIGHT);
    lv_style_set_radius(&list_row_style, LIST_ROW_RADIUS);
    lv_style_set_bg_color(&list_row_style, LIST_ROW_BG_COLOR);
    lv_style_set_bg_opa(&list_row_style, LV_OPA_COVER);
    lv_style_set_border_width(&list_row_style, BOARD_SCALE_PX_MIN(1, 1));
    lv_style_set_border_side(&list_row_style, LV_BORDER_SIDE_BOTTOM);
    lv_style_set_pad_left(&list_row_style, LIST_ROW_LABEL_INSET);
    lv_style_set_pad_top(&list_row_style, (LIST_ROW_HEIGHT - lv_font_get_line_height(&LIST_ROW_FONT)) / 2);
    lv_style_set_text_color(&list_row_style, lv_color_hex(GUI_COLOR_PRIMARY));
    lv_style_set_text_font(&list_row_style, &LIST_ROW_FONT);

    /* Background/radius only (no padding/dimensions/text) for pill rows
     * that manage child layout with explicit lv_obj_align() offsets.
     * Keeps pill row backgrounds in sync with the plugin-mutable list_row slot
     * without shifting the alignment origin. */
    lv_style_init(&pill_row_bg_style);
    lv_style_set_radius(&pill_row_bg_style, LIST_ROW_RADIUS);
    lv_style_set_bg_color(&pill_row_bg_style, LIST_ROW_BG_COLOR);
    lv_style_set_bg_opa(&pill_row_bg_style, LV_OPA_COVER);
    lv_style_set_border_width(&pill_row_bg_style, BOARD_SCALE_PX_MIN(1, 1));
    lv_style_set_border_side(&pill_row_bg_style, LV_BORDER_SIDE_BOTTOM);

    /* Visual feedback for pressed song rows (attached with LV_STATE_PRESSED).
     * Provides a lighter background and recolor overlay during tap or hold. */
    lv_style_init(&list_row_pressed_style);
    lv_style_set_bg_color(&list_row_pressed_style, lv_color_hex(GUI_COLOR_PRESSED));
    lv_style_set_bg_opa(&list_row_pressed_style, LV_OPA_COVER);
    lv_style_set_bg_image_recolor(&list_row_pressed_style, lv_color_make(255, 255, 255));
    lv_style_set_bg_image_recolor_opa(&list_row_pressed_style, LV_OPA_30);

    /* Touch-press feedback for player screen icon buttons.
     * Darkens the icon via partial-opacity black recolor without requiring separate pressed assets. */
    lv_style_init(&icon_press_style);
    lv_style_set_image_recolor(&icon_press_style, lv_color_make(0, 0, 0));
    lv_style_set_image_recolor_opa(&icon_press_style, LV_OPA_40);

    lv_anim_init(&row_marquee_anim);
    lv_anim_set_delay(&row_marquee_anim, 2000);
    lv_anim_set_repeat_delay(&row_marquee_anim, 2000);
    /* LVGL copies the template's repeat count over the label's own infinite
     * one (overwrite_anim_property); lv_anim_init() leaves it at 1, so the
     * marquee ran a single pass and then stopped for good. */
    lv_anim_set_repeat_count(&row_marquee_anim, LV_ANIM_REPEAT_INFINITE);
    lv_style_init(&row_marquee_style);
    lv_style_set_anim(&row_marquee_style, &row_marquee_anim);
    /* LVGL's label default is 40px/s capped at 10 seconds. That cap makes
     * very long titles accelerate while modest overflows remain slower.
     * A lower constant speed with a much larger cap keeps the perceived
     * rate uniform across both cases. */
    lv_style_set_anim_duration(&row_marquee_style, lv_anim_speed_clamped(30, 600, 30000));

    /* Charcoal surface hierarchy; plugin palette setters update these live. */
    lv_style_init(&style_theme_screen_bg);
    lv_style_set_bg_color(&style_theme_screen_bg, lv_color_hex(GUI_COLOR_SCREEN));
    lv_style_init(&style_theme_card_bg);
    lv_style_set_bg_color(&style_theme_card_bg, lv_color_hex(GUI_COLOR_PANEL));
    lv_style_set_border_color(&style_theme_card_bg, lv_color_hex(GUI_COLOR_BORDER));

    /* Semantic text roles follow the same live theme override mechanism. */
    lv_style_init(&style_theme_text_primary);
    lv_style_set_text_color(&style_theme_text_primary, lv_color_hex(GUI_COLOR_PRIMARY));
    lv_style_set_image_recolor(&style_theme_text_primary, lv_color_hex(GUI_COLOR_PRIMARY));
    lv_style_set_image_recolor_opa(&style_theme_text_primary, LV_OPA_COVER);
    lv_style_init(&style_theme_text_muted);
    lv_style_set_text_color(&style_theme_text_muted, lv_color_hex(GUI_COLOR_SECONDARY));
    lv_style_set_image_recolor(&style_theme_text_muted, lv_color_hex(GUI_COLOR_SECONDARY));
    lv_style_set_image_recolor_opa(&style_theme_text_muted, LV_OPA_COVER);

    lv_style_init(&style_theme_tile);
    lv_style_set_bg_opa(&style_theme_tile, LV_OPA_COVER);
    lv_style_set_border_width(&style_theme_tile, 0);
    lv_style_set_radius(&style_theme_tile, ICON_GRID_TILE_RADIUS);
    lv_style_init(&style_theme_tile_pressed);
    /* Breeze popups and menus: a Window surface inside a frame outline;
     * colours are set per theme in gui_theme_update_surface_contrast(). */
    lv_style_init(&style_theme_popup_surface);
    lv_style_set_bg_opa(&style_theme_popup_surface, LV_OPA_COVER);
    lv_style_set_border_width(&style_theme_popup_surface, BOARD_SCALE_PX_MIN(1, 1));
    lv_style_set_border_opa(&style_theme_popup_surface, LV_OPA_COVER);
    /* Breeze "View alternate" background for striped lists; colour per theme. */
    lv_style_init(&style_theme_row_alternate);
    lv_style_set_bg_opa(&style_theme_tile_pressed, LV_OPA_COVER);

    /* A thin round bar just inside the edge, text colour at half opacity
     * like Breeze (colour set in gui_theme_update_surface_contrast()). */
    lv_style_init(&style_theme_scrollbar);
    lv_style_set_width(&style_theme_scrollbar, BOARD_SCALE_PX(6));
    lv_style_set_radius(&style_theme_scrollbar, LV_RADIUS_CIRCLE);
    lv_style_set_pad_hor(&style_theme_scrollbar, BOARD_SCALE_PX(2));
    lv_style_set_bg_opa(&style_theme_scrollbar, LV_OPA_50);
    lv_style_init(&style_theme_switch_track);
    lv_style_set_bg_opa(&style_theme_switch_track, LV_OPA_COVER);
    lv_style_init(&style_theme_switch_knob);
    lv_style_set_bg_opa(&style_theme_switch_knob, LV_OPA_COVER);
    lv_style_set_shadow_width(&style_theme_switch_knob, 0);
    lv_style_set_pad_all(&style_theme_switch_knob, BOARD_SCALE_PX(2));
    install_breeze_theme();
    gui_theme_update_surface_contrast();
}

int32_t row_label_descender_margin(const lv_font_t * font) {
    int32_t margin = (font ? lv_font_get_line_height(font) : 24) / 8;
    return margin < 4 ? 4 : margin;
}

/* The height row_label_apply_bounded_height() will set for this font, for
 * callers that must position a following element without reading the label's
 * height back (lv_obj_get_height() returns a stale value until the next
 * layout pass). */
int32_t row_label_bounded_height(const lv_font_t * font) {
    return (font ? lv_font_get_line_height(font) : 24) + row_label_descender_margin(font) * 2;
}

/* Applies a bounded height and descender margin to scrolling row labels,
 * preventing descender clipping and spurious vertical scroll animation.
 * Adds proportional top padding to maintain vertical centering within the row. */
void row_label_apply_bounded_height(lv_obj_t * label, const lv_font_t * font) {
    lv_obj_set_height(label, row_label_bounded_height(font));
    lv_obj_set_style_pad_top(label, row_label_descender_margin(font), 0);
    lv_obj_add_flag(label, LV_OBJ_FLAG_USER_3);
}

static void row_label_layout_identity(lv_obj_t * row, lv_obj_t * secondary, int32_t height) {
    bool has_subtitle = lv_label_get_text(secondary)[0] != '\0';
    int32_t title_h = lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_ROW));
    int32_t sub_h = lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_SUBTEXT));
    int32_t text_h = title_h + (has_subtitle ? sub_h : 0);
    int32_t top = (height - text_h) / 2;
    if (top < 0) top = 0;
    int32_t old_top = lv_obj_get_style_pad_top(row, 0);
    lv_obj_set_style_height(row, height, 0);
    lv_obj_set_style_pad_top(row, top, 0);
    /* Native editing buttons and badges align against the padded content
     * box. Keep their physical centre stable across font-tier changes. */
    for (uint32_t i = 0; i < lv_obj_get_child_count(row); ++i) {
        lv_obj_t * child = lv_obj_get_child(row, i);
        if (child == secondary) continue;
        lv_align_t align = lv_obj_get_style_align(child, 0);
        if (align == LV_ALIGN_LEFT_MID || align == LV_ALIGN_RIGHT_MID)
            lv_obj_set_style_y(child, lv_obj_get_style_y(child, 0) + old_top / 2 - top / 2, 0);
    }
    if (has_subtitle) {
        lv_obj_set_width(secondary, lv_pct(100));
        lv_obj_set_height(secondary, sub_h + 4);
        lv_obj_set_pos(secondary, 0, title_h);
        lv_obj_remove_flag(secondary, LV_OBJ_FLAG_HIDDEN);
    } else lv_obj_add_flag(secondary, LV_OBJ_FLAG_HIDDEN);
}

static char music_list_row_layout_marker;
static char music_list_row_badge_marker;

static void layout_music_list_row(lv_obj_t * row) {
    if (!row || lv_obj_get_child_count(row) < 2) return;
    lv_obj_t * title = lv_obj_get_child(row, 0);
    lv_obj_t * subtitle = lv_obj_get_child(row, 1);
    bool has_subtitle = lv_label_get_text(subtitle)[0] != '\0';
    const lv_font_t *title_font = lv_obj_get_style_text_font(title, LV_PART_MAIN);
    const lv_font_t *subtitle_font = lv_obj_get_style_text_font(subtitle, LV_PART_MAIN);
    int32_t title_height = row_label_bounded_height(title_font);
    int32_t subtitle_height = row_label_bounded_height(subtitle_font);
    int32_t gap = 0;
    int32_t group_height = title_height + (has_subtitle ? gap + subtitle_height : 0);
    int32_t height = group_height + 2 * BOARD_SCALE_PX(8);
    if (height < ui_music_row_height()) height = ui_music_row_height();
    int32_t top = (height - group_height) / 2;
    lv_obj_set_height(row, height);
    lv_obj_set_y(title, top);
    if (has_subtitle) {
        lv_obj_set_y(subtitle, top + title_height + gap);
        lv_obj_remove_flag(subtitle, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(subtitle, LV_OBJ_FLAG_HIDDEN);
    }
}

static void layout_music_list_badge(lv_obj_t * badge) {
    if (!badge) return;
    lv_obj_t * row = lv_obj_get_parent(badge);
    if (!row || lv_obj_get_child_count(row) < 2) return;
    lv_obj_t * title = lv_obj_get_child(row, 0);
    lv_obj_t * subtitle = lv_obj_get_child(row, 1);
    lv_obj_t * anchor = lv_obj_has_flag(subtitle, LV_OBJ_FLAG_HIDDEN) ? title : subtitle;
    int32_t anchor_height = row_label_bounded_height(
        lv_obj_get_style_text_font(anchor, LV_PART_MAIN));
    int32_t badge_height = row_label_bounded_height(lv_obj_get_style_text_font(badge, LV_PART_MAIN));
    lv_obj_set_y(badge, lv_obj_get_style_y(anchor, 0) +
                        (anchor_height - badge_height) / 2);
}

void music_list_row_align_badge(lv_obj_t * row, lv_obj_t * badge) {
    if (!row || !badge || lv_obj_get_parent(badge) != row) return;
    lv_obj_set_user_data(badge, &music_list_row_badge_marker);
    layout_music_list_badge(badge);
}

static void refresh_icon_caption_geometry_recursive(lv_obj_t * obj) {
    if (lv_obj_get_user_data(obj) == &music_list_row_layout_marker)
        layout_music_list_row(obj);
    /* Reserved for native headers, secondary labels and virtual lists. */
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_USER_4)) {
        if (!lv_obj_check_type(obj, &lv_label_class)) compact_list_refresh_font_layout(obj);
        else if (lv_obj_get_user_data(obj)) {
            int32_t height = (int32_t)(intptr_t)lv_obj_get_user_data(obj);
            lv_obj_t * row_parent = lv_obj_get_parent(lv_obj_get_parent(obj));
            bool pooled = row_parent && lv_obj_has_flag(row_parent, LV_OBJ_FLAG_USER_4);
            if (!pooled && height >= MUSIC_LIST_ROW_HEIGHT) height = ui_music_row_height();
            row_label_layout_identity(lv_obj_get_parent(obj), obj, height);
        } else {
            screen_title_fit(obj);
        }
    }
    /* Re-applies row_label_apply_bounded_height() using this label's
     * current text_font -- after fallback_font_apply_size_tier()/
     * fallback_font_apply_custom() swap the stable app_font_* descriptors
     * in place, a label that already has one of them assigned as its
     * text_font picks up the new glyph metrics automatically the next time
     * it draws, but its own explicit height/pad_top (set once at
     * construction) does not move on its own. */
    if (lv_obj_check_type(obj, &lv_label_class) && lv_obj_has_flag(obj, LV_OBJ_FLAG_USER_3)) {
        row_label_apply_bounded_height(obj, lv_obj_get_style_text_font(obj, LV_PART_MAIN));
    }
    if (lv_obj_check_type(obj, &lv_label_class) && lv_obj_has_flag(obj, LV_OBJ_FLAG_USER_2)) {
        int32_t label_height = set_wrapped_label_two_line_height(obj);
        lv_obj_t * row = lv_obj_get_parent(obj);
        if (row && lv_obj_get_user_data(row)) {
            int32_t label_left = lv_obj_get_x(obj);
            int32_t base_height = (int32_t)(intptr_t)lv_obj_get_user_data(row);
            lv_obj_set_height(row, LV_MAX(base_height, label_height + LIST_ROW_TEXT_VERTICAL_PADDING));
            lv_obj_align(obj, LV_ALIGN_LEFT_MID, label_left, 0);
        }
    }
    if (lv_obj_check_type(obj, &lv_label_class) &&
        lv_obj_get_user_data(obj) == &music_list_row_badge_marker)
        layout_music_list_badge(obj);

    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_USER_1)) icon_grid_refresh_tile(obj);

    uint32_t child_count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < child_count; i++)
        refresh_icon_caption_geometry_recursive(lv_obj_get_child(obj, i));
}

void screen_builders_refresh_font_geometry(lv_obj_t * root) {
    if (!root) {
        int32_t minimum = ui_list_row_height();
        lv_style_set_min_height(&native_row_min_style, minimum);
        lv_obj_report_style_change(&native_row_min_style);
        lv_style_set_height(&list_row_style, minimum);
        lv_style_set_pad_top(&list_row_style,
                             (minimum - lv_font_get_line_height(&LIST_ROW_FONT)) / 2);
        lv_style_set_text_font(&list_row_style, &LIST_ROW_FONT);
        lv_obj_report_style_change(&list_row_style);
        return;
    }
    lv_obj_update_layout(root);
    refresh_icon_caption_geometry_recursive(root);
    lv_obj_update_layout(root);
}

void screen_builders_refresh_all_font_geometry(void) {
    /* Shared styles first so native_row_min_style's new min_height is in
     * place before any screen's rows are remeasured. */
    screen_builders_refresh_font_geometry(NULL);
    lv_display_t * disp = lv_display_get_default();
    if (!disp) return;
    /* Every lv_obj_create(NULL) screen lives in this array for as long as
     * it exists -- Music Settings, Power, Playback, and the other Font Size
     * misses that are neither on the nav stack nor in the snapshot cache.
     * One walk, no per-module screen list to keep in sync. */
    for (uint32_t i = 0; i < disp->screen_cnt; i++) {
        if (disp->screens[i]) screen_builders_refresh_font_geometry(disp->screens[i]);
    }
}

void row_label_enable_marquee(lv_obj_t * label) {
    lv_obj_add_style(label, &row_marquee_style, LV_PART_MAIN);
    lv_label_set_long_mode(label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    /* Style and geometry changes can recreate label animations. */
    lv_obj_remove_event_cb(label, marquee_label_changed_cb);
    lv_obj_add_event_cb(label, marquee_label_changed_cb, LV_EVENT_ALL, NULL);
    ui_marquee_list_changed(label);
}

/* Limit moving text to two visible labels so idle rows do not redraw the whole list. */
static void marquee_policy_walk(marquee_list_policy_t * policy, lv_obj_t * obj,
                                const lv_area_t * viewport, uint32_t * allowed) {
    if (obj != policy->list) {
        for (marquee_list_policy_t * nested = marquee_lists; nested; nested = nested->next)
            if (nested != policy && nested->list == obj) return;
    }
    if (lv_obj_check_type(obj, &lv_label_class) &&
        lv_label_get_long_mode(obj) == LV_LABEL_LONG_SCROLL_CIRCULAR) {
        lv_anim_t * anim = lv_anim_get(obj, NULL);
        if (anim) {
            lv_area_t coords;
            lv_obj_get_coords(obj, &coords);
            bool intersects = coords.x1 <= viewport->x2 && coords.x2 >= viewport->x1 &&
                              coords.y1 <= viewport->y2 && coords.y2 >= viewport->y1;
            uint32_t now = lv_tick_get();
            bool delay_done = !policy->resume_at || (int32_t)(now - policy->resume_at) >= 0;
            bool run = lv_obj_is_visible(policy->list) && !policy->scrolling &&
                       !lv_obj_is_scrolling(policy->list) && delay_done &&
                       lv_obj_is_visible(obj) && intersects && *allowed < 2;
            if (run) {
                (*allowed)++;
                if (lv_anim_is_paused(anim)) lv_anim_resume(anim);
            } else if (!lv_anim_is_paused(anim)) {
                lv_anim_pause(anim);
            }
        }
    }
    uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; i++)
        marquee_policy_walk(policy, lv_obj_get_child(obj, i), viewport, allowed);
}

static void marquee_policy_reconcile(marquee_list_policy_t * policy) {
    if (!policy || !policy->list) return;
    lv_obj_update_layout(policy->list);
    policy->visible = lv_obj_is_visible(policy->list);
    if (policy->timer) lv_timer_pause(policy->timer);
    if (policy->resume_at && (int32_t)(lv_tick_get() - policy->resume_at) >= 0)
        policy->resume_at = 0;
    lv_area_t viewport;
    lv_obj_get_coords(policy->list, &viewport);
    uint32_t allowed = 0;
    marquee_policy_walk(policy, policy->list, &viewport, &allowed);
    if (policy->resume_at) {
        int32_t remaining = (int32_t)(policy->resume_at - lv_tick_get());
        marquee_policy_schedule(policy, remaining > 0 ? (uint32_t)remaining : 1);
    }
}

static void marquee_policy_timer_cb(lv_timer_t * timer) {
    marquee_policy_reconcile(lv_timer_get_user_data(timer));
}

/* Detail pages opt in through their content-name label. The existing list
 * policy owns the binding; deleting that label restores a reused screen. */
static void detail_name_event(lv_event_t * e) {
    marquee_list_policy_t * p = lv_event_get_user_data(e);
    if (lv_event_get_code(e) == LV_EVENT_DELETE) {
        if (lv_obj_is_valid(p->detail_title)) {
            lv_obj_remove_flag(p->detail_title, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_long_mode(p->detail_title, p->detail_previous_mode);
        }
        p->detail_name = p->detail_title = NULL;
    }
}

void screen_detail_title(lv_obj_t * list, lv_obj_t * name) {
    marquee_list_policy_t * p = NULL;
    for (lv_obj_t * parent = list; parent && !p; parent = lv_obj_get_parent(parent))
        for (marquee_list_policy_t * candidate = marquee_lists; candidate; candidate = candidate->next)
            if (candidate->list == parent) { p = candidate; break; }
    if (!p) return;
    lv_obj_t * title = screen_header_title(lv_obj_get_screen(list));
    if (!title) return;
    if (p->detail_name != name) {
        if (p->detail_name) lv_obj_remove_event_cb(p->detail_name, detail_name_event);
        else p->detail_previous_mode = lv_label_get_long_mode(title);
        p->detail_name = name;
        p->detail_title = title;
        lv_obj_add_event_cb(name, detail_name_event, LV_EVENT_DELETE, p);
    }
    /* Cache the point where half the name has gone under the bar, in content
     * coordinates (a short page may never hide all of it); the scroll check only compares. */
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    screen_title_fit(title);
    lv_obj_update_layout(lv_obj_get_screen(list));
    lv_area_t name_area, viewport;
    lv_obj_get_coords(name, &name_area);
    lv_obj_get_coords(p->list, &viewport);
    p->detail_threshold = (name_area.y1 + name_area.y2) / 2 - viewport.y1 + lv_obj_get_scroll_y(p->list);
    bool hidden = lv_obj_get_scroll_y(p->list) < p->detail_threshold;
    if (hidden) lv_obj_add_flag(title, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(title, LV_OBJ_FLAG_HIDDEN);
}

static void marquee_policy_scroll_cb(lv_event_t * e) {
    marquee_list_policy_t * policy = lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_CHILD_CHANGED) {
        marquee_policy_schedule(policy, 20);
        return;
    }
    if (code == LV_EVENT_SCROLL) {
        /* One cached threshold check; invalidate only on a crossing. */
        if (policy->detail_title) {
            bool hidden = lv_obj_get_scroll_y(policy->list) < policy->detail_threshold;
            if (hidden != lv_obj_has_flag(policy->detail_title, LV_OBJ_FLAG_HIDDEN)) {
                if (hidden) lv_obj_add_flag(policy->detail_title, LV_OBJ_FLAG_HIDDEN);
                else lv_obj_remove_flag(policy->detail_title, LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (lv_tick_elaps(policy->last_scroll) < 100) return;
        policy->last_scroll = lv_tick_get();
        marquee_policy_schedule(policy, 20);
        return;
    }
    if (code == LV_EVENT_SCROLL_BEGIN) {
        policy->scrolling = true;
        policy->resume_at = 0;
    } else if (code == LV_EVENT_SCROLL_END) {
        policy->scrolling = false;
        /* Let the final scroll redraw settle before restarting moving text. */
        policy->resume_at = lv_tick_get() + 180;
    }
    marquee_policy_reconcile(policy);
}

static void marquee_policy_delete_cb(lv_event_t * e) {
    marquee_list_policy_t * policy = lv_event_get_user_data(e);
    marquee_list_policy_t ** link = &marquee_lists;
    while (*link && *link != policy) link = &(*link)->next;
    if (*link) *link = policy->next;
    if (policy->detail_name) lv_obj_remove_event_cb(policy->detail_name, detail_name_event);
    if (policy->timer) lv_timer_delete(policy->timer);
    free(policy);
}

void ui_marquee_list_enable(lv_obj_t * list) {
    if (!list) return;
    for (marquee_list_policy_t * p = marquee_lists; p; p = p->next)
        if (p->list == list) return;
    marquee_list_policy_t * policy = calloc(1, sizeof(*policy));
    if (!policy) return;
    policy->list = list;
    policy->next = marquee_lists;
    marquee_lists = policy;
    lv_obj_add_event_cb(list, marquee_policy_scroll_cb, LV_EVENT_SCROLL_BEGIN, policy);
    lv_obj_add_event_cb(list, marquee_policy_scroll_cb, LV_EVENT_SCROLL_END, policy);
    lv_obj_add_event_cb(list, marquee_policy_scroll_cb, LV_EVENT_SCROLL, policy);
    lv_obj_add_event_cb(list, marquee_policy_scroll_cb, LV_EVENT_CHILD_CHANGED, policy);
    lv_obj_add_event_cb(list, marquee_policy_delete_cb, LV_EVENT_DELETE, policy);
    policy->timer = lv_timer_create(marquee_policy_timer_cb, 20, policy);
}

/* The scroll animation, and with it the 2s start pause, is created when the
 * long mode is set; re-setting the mode deletes it and zeroes the offset
 * (see quick_drawer_restart_marquee()). Only labels with a running animation
 * overflow, so fitting ones skip the text re-measure. Plain recursion, no
 * allocation. */
void ui_restart_marquees(lv_obj_t * root) {
    if (lv_obj_check_type(root, &lv_label_class)) {
        if (lv_label_get_long_mode(root) == LV_LABEL_LONG_SCROLL_CIRCULAR && lv_anim_get(root, NULL))
            lv_label_set_long_mode(root, LV_LABEL_LONG_SCROLL_CIRCULAR);
        return;
    }
    uint32_t count = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < count; i++) ui_restart_marquees(lv_obj_get_child(root, i));
}

static bool marquees_screen_on = true;

/* Scrolling text nobody can see: on a screen that is not shown, or on any
 * screen while the display is dark. Paused for good, so LVGL's animation
 * timer can stop (patches/lvgl/lvgl_anim_idle_pause.patch); showing a screen
 * or waking restarts its marquees. Walks LVGL's short animation list, not the
 * object trees. */
static void pause_hidden_marquees(void) {
    lv_obj_t * active = lv_screen_active();
    lv_anim_t * a;
    LV_LL_READ(&LV_GLOBAL_DEFAULT()->anim_state.anim_ll, a) {
        if (a->is_paused || !lv_label_is_scroll_anim(a)) continue;
        lv_obj_t * screen = lv_obj_get_screen(a->var);
        if (marquees_screen_on && (screen == active || screen == lv_layer_top() || screen == lv_layer_sys()))
            continue;
        lv_anim_pause(a);
    }
}

static void marquee_screen_shown(lv_obj_t * screen, bool shown) {
    if (shown) ui_restart_marquees(screen);
    for (marquee_list_policy_t * p = marquee_lists; p; p = p->next) {
        if (lv_obj_get_screen(p->list) != screen) continue;
        if (shown) marquee_policy_schedule(p, 20);
        else marquee_policy_reconcile(p);
    }
}

static void marquee_screen_loaded_cb(lv_event_t * e) {
    lv_obj_t * screen = lv_event_get_param(e);
    marquee_screen_shown(screen, marquees_screen_on && lv_event_get_code(e) == LV_EVENT_SCREEN_LOADED);
    pause_hidden_marquees();
}

void ui_marquees_sync(bool screen_on) {
    bool woke = screen_on && !marquees_screen_on;
    marquees_screen_on = screen_on;
    if (woke) {
        marquee_screen_shown(lv_screen_active(), true);
        marquee_screen_shown(lv_layer_top(), true);
    }
    pause_hidden_marquees();
}

static void marquee_visibility_changed_cb(lv_event_t * e) {
    (void)e;
    /* Hidden flags only dirty layout, so detect visibility changes after layout. */
    for (marquee_list_policy_t * p = marquee_lists; p; p = p->next) {
        bool visible = lv_obj_is_visible(p->list);
        if (visible == p->visible) continue;
        p->visible = visible;
        marquee_policy_schedule(p, 20);
    }
}

void ui_marquee_init(void) {
    lv_display_add_event_cb(lv_display_get_default(), marquee_visibility_changed_cb,
                            LV_EVENT_UPDATE_LAYOUT_COMPLETED, NULL);
    lv_display_add_event_cb(lv_display_get_default(), marquee_screen_loaded_cb,
                            LV_EVENT_SCREEN_LOADED, NULL);
    lv_display_add_event_cb(lv_display_get_default(), marquee_screen_loaded_cb,
                            LV_EVENT_SCREEN_UNLOADED, NULL);
}

int32_t ui_list_row_height(void) {
    int32_t needed = lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_ROW)) +
                     lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_SUBTEXT)) + BOARD_SCALE_PX(32);
    return needed > GUI_ROW_HEIGHT ? needed : GUI_ROW_HEIGHT;
}

lv_obj_t * row_label_create_subtitle(lv_obj_t * row) {
    lv_obj_t * subtitle = lv_label_create(row);
    lv_obj_add_style(subtitle, &style_theme_text_muted, 0);
    lv_obj_set_style_text_font(subtitle, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    lv_label_set_long_mode(subtitle, LV_LABEL_LONG_DOT);
    lv_obj_remove_flag(subtitle, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(subtitle, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(subtitle, LV_OBJ_FLAG_USER_4);
    lv_obj_set_user_data(subtitle, (void *)(intptr_t)LIST_ROW_HEIGHT);
    return subtitle;
}

/* True when `label` already holds exactly text[0..len) and no marquee animation would be restarted
 * by setting it again. */
static bool label_shows(lv_obj_t * label, const char * text, size_t len) {
    lv_label_long_mode_t mode = lv_label_get_long_mode(label);
    if (mode == LV_LABEL_LONG_SCROLL || mode == LV_LABEL_LONG_SCROLL_CIRCULAR) return false;
    /* A dotted label whose text is cut holds the dotted copy, not what was set: never equal. */
    if (mode == LV_LABEL_LONG_DOT && ((lv_label_t *) label)->dot_begin != 0xFFFFFFFFu) return false;
    const char * shown = lv_label_get_text(label);
    return shown && strlen(shown) == len && memcmp(shown, text, len) == 0;
}

void row_label_set_identity(lv_obj_t * row, lv_obj_t * secondary,
                            const char * title, const char * subtitle, int32_t height) {
    if (!title) title = "";
    const char * newline = strchr(title, '\n');
    if (!subtitle && newline) subtitle = newline + 1;
    size_t title_len = newline ? (size_t)(newline - title) : strlen(title);
    /* A rebind to the text the label already shows must not repaint it: the title label is the
     * whole row, so a same-text set would invalidate the entire row for a subtitle change. */
    if (!label_shows(row, title, title_len)) {
        if (newline) lv_label_set_text_fmt(row, "%.*s", (int)(newline - title), title);
        else lv_label_set_text(row, title);
    }
    bool has_subtitle = subtitle && subtitle[0];
    const char * second = has_subtitle ? subtitle : "";
    if (!label_shows(secondary, second, strlen(second))) lv_label_set_text(secondary, second);
    lv_obj_set_user_data(secondary, (void *)(intptr_t)height);
    row_label_layout_identity(row, secondary, height);
}

lv_obj_t * build_list_section(lv_obj_t * parent, const char * title) {
    lv_obj_t * label = lv_label_create(parent);
    lv_label_set_text(label, title);
    lv_obj_set_width(label, LIST_ROW_WIDTH_WIDE);
    lv_obj_set_style_pad_left(label, GUI_TEXT_INSET, 0);
    lv_obj_set_style_pad_top(label, 16, 0);
    lv_obj_set_style_pad_bottom(label, 4, 0);
    lv_obj_set_style_text_font(label, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    lv_obj_add_style(label, &style_theme_text_muted, 0);
    return label;
}

/* One bounded, marquee-capable label of a music row, before its text is set. */
static lv_obj_t * music_row_label(lv_obj_t * row, lv_style_t * color_style, const lv_font_t * font,
                                  int32_t width) {
    lv_obj_t * label = lv_label_create(row);
    lv_obj_add_style(label, color_style, 0);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_pos(label, GUI_TEXT_INSET, 0);
    lv_obj_set_width(label, width);
    row_label_apply_bounded_height(label, font);
    row_label_enable_marquee(label);
    return label;
}

lv_obj_t * build_music_list_row(lv_obj_t * parent, const char * title, const char * subtitle,
                               int32_t trailing_space) {
    lv_obj_t * row = lv_obj_create(parent);
    lv_obj_add_style(row, &pill_row_bg_style, 0);
    lv_obj_add_style(row, &list_row_pressed_style, LV_STATE_PRESSED);
    lv_obj_set_size(row, LIST_ROW_WIDTH, ui_music_row_height());
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_user_data(row, &music_list_row_layout_marker);

    const char * newline = title ? strchr(title, '\n') : NULL;
    if (!subtitle && newline) subtitle = newline + 1;
    /* The text goes in last: font, width, height and the scroll mode are settled first, so each
     * label measures its text once instead of after every one of those changes. */
    int32_t label_width = LIST_ROW_WIDTH - GUI_TEXT_INSET -
                          (trailing_space > 0 ? trailing_space : GUI_TEXT_INSET);
    lv_obj_t * primary = music_row_label(row, &style_theme_text_primary,
                                         gui_theme_font(GUI_FONT_ROLE_ROW), label_width);
    if (newline) lv_label_set_text_fmt(primary, "%.*s", (int)(newline - title), title);
    else lv_label_set_text(primary, title ? title : "");

    lv_obj_t * secondary = music_row_label(row, &style_theme_text_muted,
                                           gui_theme_font(GUI_FONT_ROLE_SUBTEXT), label_width);
    lv_label_set_text(secondary, subtitle ? subtitle : "");
    if (!subtitle || !subtitle[0]) lv_obj_add_flag(secondary, LV_OBJ_FLAG_HIDDEN);
    layout_music_list_row(row);
    return row;
}

lv_obj_t * build_list_message(lv_obj_t * parent, const char * title, const char * detail) {
    lv_obj_t * box = lv_obj_create(parent);
    lv_obj_set_size(box, LIST_ROW_WIDTH, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, GUI_TEXT_INSET, 0);
    lv_obj_set_style_pad_row(box, GUI_ROW_GAP, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t * heading = lv_label_create(box);
    lv_obj_set_width(heading, lv_pct(100));
    lv_label_set_text(heading, title);
    lv_obj_add_style(heading, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(heading, gui_theme_font(GUI_FONT_ROLE_ROW), 0);
    if (detail && detail[0]) {
        lv_obj_t * description = lv_label_create(box);
        lv_obj_set_width(description, lv_pct(100));
        lv_label_set_text(description, detail);
        lv_obj_add_style(description, &style_theme_text_muted, 0);
        lv_obj_set_style_text_font(description, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    }
    return box;
}
