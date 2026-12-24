/* List screens a plugin shows with ui.list(). */
#include "gui_plugins_internal.h"
#include "../text/i18n/i18n.h"
#include "../application/gui.h"
#include "../widgets/builders/screen_builders.h"
#include "../../hardware/device/device_config.h"
#include <string.h>

static int plugin_list_pool_next = 0;

static void plugin_list_row_click_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    intptr_t packed = (intptr_t) lv_event_get_user_data(e);
    int slot = (int) (packed >> 16);
    int index = (int) (packed & 0xFFFF);
    /* Lua may replace this screen in place. Apply the click highlight to
     * the old rows before dispatch so a new page keeps its own selection. */
    if (plugin_list_selected_indices[slot] >= 0)
        plugin_list_apply_selection(slot, index);
    plugin_manager_list_item_selected(slot, index);
}

/* A long press that the plugin handles must not also select the row on
 * release, so the pending release is swallowed only when on_hold ran. */
static void plugin_list_row_hold_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_LONG_PRESSED) return;
    intptr_t packed = (intptr_t) lv_event_get_user_data(e);
    lv_indev_t * indev = lv_indev_active();
    if (plugin_manager_list_item_held((int) (packed >> 16), (int) (packed & 0xFFFF)) && indev)
        lv_indev_wait_release(indev);
}

/* A fixed single-line box is what makes LVGL's circular long mode a marquee
 * rather than allowing the label itself to grow over adjacent UI. The mode
 * has no visible effect when the text already fits. */
void configure_scrolling_row_label(lv_obj_t * label, int32_t width) {
    if (width < BOARD_SCALE_PX(40)) width = BOARD_SCALE_PX(40);
    lv_obj_set_width(label, width);
    const lv_font_t * font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    /* Not a bare lv_obj_set_height(label, line_height) -- see that
     * function's own comment (screen_builders.c) for why the font's line
     * height alone still clipped descenders and misfired
     * LV_LABEL_LONG_SCROLL_CIRCULAR's vertical scroll below. */
    row_label_apply_bounded_height(label, font);
    row_label_enable_marquee(label);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
}

/* Plugin screens share the native header, but plugin supplied titles can be
 * much longer than native labels. Keep the display bounded and show the
 * beginning of the title without continuously scrolling it. */
void configure_plugin_screen_title(lv_obj_t * label) {
    int32_t screen_w = lv_display_get_horizontal_resolution(lv_display_get_default());
    int32_t width = screen_w - BOARD_SCALE_PX(96);
    if (width < BOARD_SCALE_PX(80)) width = BOARD_SCALE_PX(80);
    lv_obj_set_width(label, width);
    lv_obj_set_style_text_font(label, gui_theme_font(GUI_FONT_ROLE_TITLE), 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
}

void add_plugin_empty_state(lv_obj_t * list, const char * message) {
    lv_obj_t * label = lv_label_create(list);
    lv_label_set_text(label, message);
    lv_obj_add_style(label, &style_theme_text_muted, 0);
    lv_obj_set_style_text_font(label, gui_theme_font(GUI_FONT_ROLE_BODY), 0);
    lv_obj_set_width(label, lv_pct(90));
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_pad_top(label, BOARD_SCALE_PX(48), 0);
}

/* show_list(..., { layout = "grid" }): the same items as cards in a
 * wrapping grid, each a cover area (the row's icon, or the label when there
 * is none) over a two-line title. Taps, selection and the screen pool are
 * the list's own. */
static void plugin_grid_build(int slot, lv_obj_t * list, const char * const * labels,
                              const char * const * images, int columns, int count) {
    configure_cover_card_grid(list, columns);

    for (int i = 0; i < count; i++) {
        char resolved[600];
        const char * image_src = NULL;
        if (images && images[i]) {
            if (images[i][0] == '/') snprintf(resolved, sizeof(resolved), "S:%s", images[i]);
            else snprintf(resolved, sizeof(resolved), "S:%s/.plugins/%s", MUSIC_ROOT_DIR, images[i]);
            image_src = resolved;
        }
        intptr_t packed = ((intptr_t) slot << 16) | (intptr_t) (i & 0xFFFF);
        lv_obj_t * card = add_cover_card(list, labels[i], image_src, columns, plugin_list_row_click_cb, (void *) packed);
        if (card) lv_obj_add_event_cb(card, plugin_list_row_hold_cb, LV_EVENT_LONG_PRESSED, (void *) packed);
    }
}

/* Wrapped rows keep their minimum height and expand for the measured text. */
void configure_plugin_row_label(lv_obj_t * row, lv_obj_t * label, int32_t width, bool wrap) {
    if (!wrap) {
        configure_scrolling_row_label(label, width);
        return;
    }
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(label, width);
    lv_obj_set_height(label, LV_SIZE_CONTENT);
    lv_obj_update_layout(label);
    int32_t needed = lv_obj_get_height(label) + BOARD_SCALE_PX(48);
    if (needed > lv_obj_get_height(row)) lv_obj_set_height(row, needed);
}

    /* Same liveness rule as the settings pool: plain round-robin reused a
     * slot still on the navigation stack after a few open/Back visits to a
     * submenu, replacing an ancestor's rows and callback. Only when every
     * slot is stacked (nesting deeper than the pool) is one overwritten. */
static int take_list_slot(void) {
    int slot = plugin_list_pool_next;
    for (int i = 0; i < PLUGIN_LIST_SCREEN_POOL_SIZE; i++) {
        int candidate = (plugin_list_pool_next + i) % PLUGIN_LIST_SCREEN_POOL_SIZE;
        if (!gui_navigation_contains(plugin_list_screens[candidate])) {
            slot = candidate;
            break;
        }
    }
    plugin_list_pool_next = (slot + 1) % PLUGIN_LIST_SCREEN_POOL_SIZE;
    return slot;
}

static int finish_list(int slot, int selected_index, int32_t keep_scroll_y, bool push) {
    lv_obj_t * list = plugin_list_lists[slot];
    plugin_list_apply_selection(slot, selected_index);
    if (keep_scroll_y > 0) {
        lv_obj_update_layout(list);
        lv_obj_scroll_to_y(list, keep_scroll_y, LV_ANIM_OFF);
    }
    if (push) nav_push(plugin_list_screens[slot]);
    return slot;
}

static bool any_text(const char * const * values, int count) {
    for (int i = 0; i < count && values; i++)
        if (values[i]) return true;
    return false;
}

static void add_list_row_events(lv_obj_t * row, int slot, int i) {
    intptr_t packed = ((intptr_t) slot << 16) | (intptr_t) (i & 0xFFFF);
    lv_obj_add_event_cb(row, plugin_list_row_click_cb, LV_EVENT_CLICKED, (void *) packed);
    lv_obj_add_event_cb(row, plugin_list_row_hold_cb, LV_EVENT_LONG_PRESSED, (void *) packed);
}

static lv_obj_t * add_plain_list_row(lv_obj_t * list, const char * label, const char * text_size, int32_t row_w,
                                     int32_t row_h, bool native_height) {
    lv_obj_t * row = lv_label_create(list);
    lv_obj_add_style(row, &list_row_style, 0);
    lv_obj_add_style(row, &list_row_pressed_style, LV_STATE_PRESSED);
    if (native_height) lv_obj_add_style(row, &native_row_min_style, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_label_set_text(row, label);
    lv_obj_set_style_text_font(row, pill_row_resolve_text_size(text_size), 0);
    row_label_enable_marquee(row);
    if (row_w != LIST_ROW_WIDTH) lv_obj_set_style_width(row, row_w, 0);
    lv_obj_set_height(row, row_h);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    return row;
}

static void add_two_line_label(lv_obj_t * row, const char * source, const char * newline, const char * icon,
                               const char * text_size, int32_t label_left, int32_t label_width) {
    /* Backward-compatible convention for wrapped plugin rows:
     * `title\nsecondary metadata` gives the title primary styling
     * and the remaining line a quieter metadata style. The public
     * Lua API still passes one label string and click indexes are
     * unchanged. */
    lv_obj_t * title = lv_label_create(row);
    lv_label_set_text_fmt(title, "%.*s", (int) (newline - source), source);
    lv_obj_add_style(title, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(title, pill_row_resolve_text_size(text_size), 0);
    lv_obj_set_width(title, label_width);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, label_left, BOARD_SCALE_PX(10));
    lv_obj_update_layout(title);

    lv_obj_t * metadata = lv_label_create(row);
    lv_label_set_text(metadata, newline + 1);
    lv_obj_add_style(metadata, &style_theme_text_muted, 0);
    lv_obj_set_style_text_font(metadata, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    lv_obj_set_width(metadata, label_width);
    lv_label_set_long_mode(metadata, LV_LABEL_LONG_DOT);
    int32_t metadata_y = BOARD_SCALE_PX(10) + lv_obj_get_height(title) + BOARD_SCALE_PX(3);
    lv_obj_align(metadata, LV_ALIGN_TOP_LEFT, label_left, metadata_y);

    int32_t needed = metadata_y + lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_SUBTEXT)) +
                     BOARD_SCALE_PX(10);
    if (needed > lv_obj_get_height(row)) lv_obj_set_height(row, needed);
    pill_row_apply_icon(row, title, icon, LIST_ROW_ICON_SIZE, LV_ALIGN_LEFT_MID, LIST_ROW_ICON_INSET, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, label_left, BOARD_SCALE_PX(10));
    lv_obj_align(metadata, LV_ALIGN_TOP_LEFT, label_left, metadata_y);
}

static lv_obj_t * add_container_list_row(lv_obj_t * list, const char * source, const char * icon,
                                         const char * text_size, bool wrap, int32_t row_w, int32_t row_h,
                                         bool native_height) {
    lv_obj_t * row = lv_obj_create(list);
    lv_obj_set_size(row, row_w, row_h);
    if (native_height) lv_obj_add_style(row, &native_row_min_style, 0);
    lv_obj_set_style_radius(row, LIST_ROW_RADIUS, 0);
    lv_obj_add_style(row, &pill_row_bg_style, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_style(row, &list_row_pressed_style, LV_STATE_PRESSED);

    int32_t label_left = icon ? LIST_ROW_LABEL_WITH_ICON_INSET : LIST_ROW_LABEL_INSET;
    int32_t label_width = row_w - label_left - LIST_ROW_LABEL_INSET;
    const char * newline = wrap ? strchr(source, '\n') : NULL;
    if (newline) {
        add_two_line_label(row, source, newline, icon, text_size, label_left, label_width);
    } else {
        lv_obj_t * label = lv_label_create(row);
        lv_label_set_text(label, source);
        lv_obj_add_style(label, &style_theme_text_primary, 0);
        /* Unspecified plugin text follows the native themed body font,
         * including the user's font tier and custom font. */
        lv_obj_set_style_text_font(label, pill_row_resolve_text_size(text_size), 0);
        lv_obj_align(label, LV_ALIGN_LEFT_MID, label_left, 0);
        pill_row_apply_icon(row, label, icon, LIST_ROW_ICON_SIZE, LV_ALIGN_LEFT_MID, LIST_ROW_ICON_INSET, 0);
        /* The icon helper sets a compact default inset; match the native
         * category text column after installing the plugin's icon. */
        lv_obj_align(label, LV_ALIGN_LEFT_MID, label_left, 0);
        configure_plugin_row_label(row, label, label_width, wrap);
    }
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    return row;
}

int gui_plugin_show_list(const char * title, const char * const * labels, const char * const * icon_paths,
                          const char * const * text_sizes, const bool * wrap_labels, int32_t height, int32_t width,
                          int selected_index, int count, int columns, int replace_slot) {
    int slot = replace_slot;
    if (replace_slot >= 0 && !gui_plugin_list_is_top(replace_slot)) return -1;
    if (replace_slot < 0) {
        slot = take_list_slot();
    }

    lv_label_set_text(plugin_list_title_labels[slot], title);
    configure_plugin_screen_title(plugin_list_title_labels[slot]);
    lv_obj_t * list = plugin_list_lists[slot];
    int32_t keep_scroll_y = replace_slot >= 0 ? lv_obj_get_scroll_y(list) : 0;
    lv_obj_clean(list);
    if (replace_slot < 0) lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);

    if (columns > 0 && count > 0) {
        plugin_grid_build(slot, list, labels, icon_paths, columns, count);
        return finish_list(slot, selected_index, keep_scroll_y, replace_slot < 0);
    }
    /* A pooled screen may have been a grid last time. */
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(list, 0, 0);
    lv_obj_set_style_pad_right(list, 0, 0);
    lv_obj_set_style_pad_gap(list, GUI_ROW_GAP, 0);

    if (count <= 0) {
        add_plugin_empty_state(list, TR("No entries to display"));
    }

    /* Any icon anywhere in this call, or an explicit height, means every row
     * in it builds as a small icon+label container instead of the original
     * bare list_row_style label -- a call with neither anywhere keeps
     * today's exact fast, plain-label path untouched. */
    bool any_wrap = false;
    for (int i = 0; i < count && wrap_labels; i++) any_wrap = any_wrap || wrap_labels[i];
    /* A plain label row inherits list_row_style's font-aware shared height
     * and padding. Per-row font overrides use a container so its label can
     * center against that row's own font metrics. */
    bool use_container_rows = any_text(icon_paths, count) || any_text(text_sizes, count) || any_wrap || height > 0 || width > 0;

    int32_t row_h = ui_list_row_height();
    if (height > 0) {
        row_h = height;
        if (row_h < PILL_ROW_HEIGHT_MIN) row_h = PILL_ROW_HEIGHT_MIN;
        if (row_h > PILL_ROW_HEIGHT_MAX) row_h = PILL_ROW_HEIGHT_MAX;
    }
    int32_t row_w = LIST_ROW_WIDTH;
    if (width > 0) row_w = pill_row_clamp_width(width);

    for (int i = 0; i < count; i++) {
        const char * icon = icon_paths ? icon_paths[i] : NULL;
        const char * text_size = text_sizes ? text_sizes[i] : NULL;

        if (!use_container_rows) {
            lv_obj_t * row = add_plain_list_row(list, labels[i], text_size, row_w, row_h, height <= 0);
            add_list_row_events(row, slot, i);
            continue;
        }

        lv_obj_t * row = add_container_list_row(list, labels[i] ? labels[i] : "", icon, text_size,
                                                wrap_labels && wrap_labels[i], row_w, row_h, height <= 0);
        add_list_row_events(row, slot, i);
    }

    return finish_list(slot, selected_index, keep_scroll_y, replace_slot < 0);
}

bool gui_plugin_list_is_top(int slot) {
    return slot >= 0 && slot < PLUGIN_LIST_SCREEN_POOL_SIZE && plugin_list_screens[slot] &&
           gui_navigation_is_top(plugin_list_screens[slot]);
}

bool gui_plugin_list_reset_scroll(int slot) {
    if (!gui_plugin_list_is_top(slot) || !plugin_list_lists[slot]) return false;
    lv_obj_update_layout(plugin_list_lists[slot]);
    lv_obj_scroll_to_y(plugin_list_lists[slot], 0, LV_ANIM_OFF);
    return true;
}
