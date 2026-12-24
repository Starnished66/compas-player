/* The confirmation, menu and progress popups a plugin can show. */
#include "gui_plugins.h"
#include "../../plugins/manager/plugin_manager.h"
#include "../text/i18n/i18n.h"
#include "../widgets/builders/screen_builders.h"
#include "../shell/gui_navigation.h"
#include "../../hardware/device/device_config.h"
#include <stdio.h>

/* A plugin progress overlay is deliberately independent of navigation: a
 * download can continue while the user dismisses this small status card. */
static lv_obj_t * plugin_progress_card;
static lv_obj_t * plugin_progress_title;
static lv_obj_t * plugin_progress_message;
static lv_obj_t * plugin_progress_bar;
static lv_obj_t * plugin_progress_percent;
static int plugin_progress_percent_value = INT_MIN;
/* One plugin confirmation at a time. The modal owns only LVGL objects; its
 * callback ref and Lua owner stay in plugin_ui_bindings.c. */
static gui_popup_t plugin_confirmation_popup;

static void plugin_confirmation_object_deleted(lv_event_t * event) {
    if (lv_event_get_code(event) != LV_EVENT_DELETE) return;
    lv_obj_t * target = lv_event_get_target(event);
    if (plugin_confirmation_popup.popup == target || plugin_confirmation_popup.backdrop == target) {
        gui_popup_hide(&plugin_confirmation_popup);
        if (plugin_confirmation_popup.popup == target) plugin_confirmation_popup.popup = NULL;
        if (plugin_confirmation_popup.backdrop == target) plugin_confirmation_popup.backdrop = NULL;
    }
}

void gui_plugin_close_confirmation(void) {
    gui_popup_teardown(&plugin_confirmation_popup);
}

static void plugin_confirmation_dismiss_cb(lv_event_t * event) {
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
    gui_plugin_close_confirmation();
    plugin_manager_confirmation_cancelled();
}

static void plugin_confirmation_confirm_cb(lv_event_t * event) {
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
    /* Destroy both objects before dispatching Lua: the callback may
     * synchronously open another confirmation. */
    gui_plugin_close_confirmation();
    plugin_manager_confirmation_confirmed();
}

bool gui_plugin_show_confirmation(const char * title, const char * confirm_label) {
    lv_display_t * display = lv_display_get_default();
    if (!display || !lv_layer_top() || plugin_confirmation_popup.popup || plugin_confirmation_popup.backdrop)
        return false;
    plugin_confirmation_popup.popup = build_confirm_popup(title, LV_LABEL_LONG_WRAP,
        NULL, NULL, confirm_label, accent_lv_color(),
        plugin_confirmation_confirm_cb, NULL, TR("Cancel"), accent_lv_color(), plugin_confirmation_dismiss_cb,
        NULL,
        plugin_confirmation_dismiss_cb, &plugin_confirmation_popup.backdrop);
    if (!plugin_confirmation_popup.popup || !plugin_confirmation_popup.backdrop) {
        gui_popup_teardown(&plugin_confirmation_popup);
        return false;
    }
    lv_obj_add_event_cb(plugin_confirmation_popup.popup, plugin_confirmation_object_deleted, LV_EVENT_DELETE, NULL);
    lv_obj_add_event_cb(plugin_confirmation_popup.backdrop, plugin_confirmation_object_deleted, LV_EVENT_DELETE, NULL);
    gui_popup_show(&plugin_confirmation_popup);
    return true;
}

/* One plugin menu at a time: a titled popup of tappable rows plus Cancel.
 * Like the confirmation, it owns only LVGL objects; the callback ref lives
 * in plugin_ui_bindings.c. It is dismissed without a call if the screen it was
 * opened over goes away. */
static gui_popup_t plugin_menu_popup;
static lv_obj_t * plugin_menu_screen;
static lv_obj_t * plugin_menu_title;

static void plugin_menu_screen_event_cb(lv_event_t * event) {
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_DELETE) plugin_menu_screen = NULL;
    else if (code != LV_EVENT_SCREEN_UNLOAD_START) return;
    gui_plugin_close_menu();
    plugin_manager_menu_cancelled();
}

static void plugin_menu_object_deleted(lv_event_t * event) {
    lv_obj_t * target = lv_event_get_target(event);
    if (plugin_menu_popup.popup == target || plugin_menu_popup.backdrop == target) {
        gui_popup_hide(&plugin_menu_popup);
        if (plugin_menu_popup.popup == target) plugin_menu_popup.popup = NULL;
        if (plugin_menu_popup.backdrop == target) plugin_menu_popup.backdrop = NULL;
    }
}

void gui_plugin_close_menu(void) {
    if (plugin_menu_screen) {
        lv_obj_remove_event_cb(plugin_menu_screen, plugin_menu_screen_event_cb);
        plugin_menu_screen = NULL;
    }
    gui_popup_teardown(&plugin_menu_popup);
    plugin_menu_title = NULL;
}

static void plugin_menu_cancel_cb(lv_event_t * event) {
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
    gui_plugin_close_menu();
    plugin_manager_menu_cancelled();
}

static void plugin_menu_row_cb(lv_event_t * event) {
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) return;
    int index = (int) (intptr_t) lv_event_get_user_data(event);
    /* Close before dispatching Lua: the callback may open another menu. */
    gui_plugin_close_menu();
    plugin_manager_menu_selected(index);
}

bool gui_plugin_show_menu(const char * title, const char * const * items, int count, int selected_index) {
    lv_display_t * display = lv_display_get_default();
    lv_obj_t * screen = lv_screen_active();
    if (!display || !lv_layer_top() || !screen || gui_navigation_transition_in_progress() ||
        plugin_menu_popup.popup || plugin_menu_popup.backdrop)
        return false;
    build_titled_popup(&plugin_menu_popup, plugin_menu_cancel_cb, &plugin_menu_title, NULL);
    if (!plugin_menu_popup.popup || !plugin_menu_popup.backdrop || !plugin_menu_title) {
        gui_popup_teardown(&plugin_menu_popup);
        return false;
    }
    lv_label_set_text(plugin_menu_title, title);
    lv_color_t text = lv_color_white();
    lv_style_value_t value;
    if (lv_style_get_prop(&style_theme_text_primary, LV_STYLE_TEXT_COLOR, &value) == LV_STYLE_RES_FOUND)
        text = value.color;
    for (int i = 0; i < count; i++) {
        add_popup_action_row(plugin_menu_popup.popup, items[i], i == selected_index ? accent_lv_color() : text,
                             plugin_menu_row_cb, (void *) (intptr_t) i);
    }
    add_popup_action_row(plugin_menu_popup.popup, TR("Cancel"), lv_color_hex(GUI_BREEZE_NEGATIVE),
                         plugin_menu_cancel_cb, NULL);
    lv_obj_add_event_cb(plugin_menu_popup.popup, plugin_menu_object_deleted, LV_EVENT_DELETE, NULL);
    lv_obj_add_event_cb(plugin_menu_popup.backdrop, plugin_menu_object_deleted, LV_EVENT_DELETE, NULL);
    plugin_menu_screen = screen;
    lv_obj_add_event_cb(screen, plugin_menu_screen_event_cb, LV_EVENT_ALL, NULL);
    gui_popup_show(&plugin_menu_popup);
    return true;
}

static bool plugin_progress_percent_valid(int percent) {
    return percent == -1 || (percent >= 0 && percent <= 100);
}

static void plugin_progress_bar_anim(void * object, int32_t start) {
    if (!object) return;
    lv_bar_set_start_value(object, start, LV_ANIM_OFF);
    lv_bar_set_value(object, start + 20, LV_ANIM_OFF);
}

static void plugin_progress_card_delete_cb(lv_event_t * event) {
    if (lv_event_get_code(event) != LV_EVENT_DELETE || plugin_progress_card != lv_event_get_target(event)) return;
    lv_obj_t * bar = plugin_progress_bar;
    if (bar) lv_anim_delete(bar, plugin_progress_bar_anim);
    plugin_progress_card = NULL;
    plugin_progress_title = NULL;
    plugin_progress_message = NULL;
    plugin_progress_bar = NULL;
    plugin_progress_percent = NULL;
    plugin_progress_percent_value = INT_MIN;
}

void gui_plugin_close_progress(void) {
    lv_obj_t * card = plugin_progress_card;
    lv_obj_t * bar = plugin_progress_bar;
    if (bar) lv_anim_delete(bar, plugin_progress_bar_anim);
    plugin_progress_card = NULL;
    plugin_progress_title = NULL;
    plugin_progress_message = NULL;
    plugin_progress_bar = NULL;
    plugin_progress_percent = NULL;
    plugin_progress_percent_value = INT_MIN;
    if (card) lv_obj_delete(card);
}

bool gui_plugin_progress_is_visible(void) {
    return plugin_progress_card != NULL;
}

static void plugin_progress_dismiss_cb(lv_event_t * event) {
    if (lv_event_get_code(event) == LV_EVENT_CLICKED) gui_plugin_close_progress();
}

static void plugin_progress_set_percent(int percent) {
    if (plugin_progress_percent_value == percent) return;
    plugin_progress_percent_value = percent;
    lv_anim_delete(plugin_progress_bar, plugin_progress_bar_anim);
    if (percent < 0) {
        lv_obj_add_flag(plugin_progress_percent, LV_OBJ_FLAG_HIDDEN);
        lv_bar_set_mode(plugin_progress_bar, LV_BAR_MODE_RANGE);
        lv_bar_set_start_value(plugin_progress_bar, 0, LV_ANIM_OFF);
        lv_bar_set_value(plugin_progress_bar, 20, LV_ANIM_OFF);
        lv_anim_t anim;
        lv_anim_init(&anim);
        lv_anim_set_var(&anim, plugin_progress_bar);
        lv_anim_set_exec_cb(&anim, plugin_progress_bar_anim);
        lv_anim_set_values(&anim, 0, 80);
        lv_anim_set_duration(&anim, 1100);
        lv_anim_set_playback_duration(&anim, 1100);
        lv_anim_set_repeat_count(&anim, LV_ANIM_REPEAT_INFINITE);
        lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
        lv_anim_start(&anim);
    } else {
        lv_bar_set_mode(plugin_progress_bar, LV_BAR_MODE_NORMAL);
        char text[16];
        snprintf(text, sizeof(text), "%d%%", percent);
        lv_label_set_text(plugin_progress_percent, text);
        lv_obj_remove_flag(plugin_progress_percent, LV_OBJ_FLAG_HIDDEN);
        lv_bar_set_value(plugin_progress_bar, percent, LV_ANIM_OFF);
    }
}

static void plugin_progress_set_message(const char * message) {
    char bounded[768];
    snprintf(bounded, sizeof(bounded), "%s", message ? message : "");
    lv_label_set_text(plugin_progress_message, bounded);
}

bool gui_plugin_show_progress(const char * title, const char * message, int percent) {
    if (!plugin_progress_percent_valid(percent)) return false;
    lv_display_t * display = lv_display_get_default();
    if (!display || !lv_layer_top()) return false;
    int32_t screen_w = lv_display_get_horizontal_resolution(display);
    if (screen_w <= 0 || lv_display_get_vertical_resolution(display) <= 0) return false;
    gui_plugin_close_progress();

    int32_t margin = BOARD_SCALE_PX(16);
    int32_t card_w = screen_w - margin * 2;
    int32_t preferred_w = BOARD_SCALE_PX(420);
    if (card_w > preferred_w) card_w = preferred_w;
    if (card_w < BOARD_SCALE_PX(180)) card_w = screen_w;

    lv_obj_t * card = lv_obj_create(lv_layer_top());
    if (!card) return false;
    plugin_progress_card = card;
    lv_obj_add_event_cb(card, plugin_progress_card_delete_cb, LV_EVENT_DELETE, NULL);
    lv_obj_add_style(card, &style_theme_card_bg, 0);
    lv_obj_set_width(card, card_w);
    lv_obj_set_height(card, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(card, BOARD_SCALE_PX(16), 0);
    lv_obj_set_style_pad_row(card, BOARD_SCALE_PX(8), 0);
    lv_obj_set_style_radius(card, BOARD_SCALE_PX(14), 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(card, LV_ALIGN_BOTTOM_MID, 0, -HOME_INDICATOR_CONTENT_INSET);

    lv_obj_t * header = lv_obj_create(card);
    lv_obj_set_width(header, LV_PCT(100));
    lv_obj_set_height(header, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(header, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_set_flex_flow(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    plugin_progress_title = lv_label_create(header);
    lv_obj_add_style(plugin_progress_title, &style_theme_text_primary, 0);
    const lv_font_t * title_font = gui_theme_font(GUI_FONT_ROLE_TITLE);
    lv_obj_set_style_text_font(plugin_progress_title, title_font, 0);
    lv_obj_set_height(plugin_progress_title, LV_SIZE_CONTENT);
    int32_t title_line_space = lv_obj_get_style_text_line_space(plugin_progress_title, LV_PART_MAIN);
    lv_obj_set_style_max_height(plugin_progress_title,
                                2 * title_font->line_height + title_line_space + BOARD_SCALE_PX(2), 0);
    lv_obj_set_width(plugin_progress_title, 0);
    lv_obj_set_flex_grow(plugin_progress_title, 1);
    lv_label_set_long_mode(plugin_progress_title, LV_LABEL_LONG_WRAP);
    char bounded_title[256];
    snprintf(bounded_title, sizeof(bounded_title), "%s", title ? title : "");
    lv_label_set_text(plugin_progress_title, bounded_title);

    lv_obj_t * close = lv_button_create(header);
    lv_obj_set_size(close, BOARD_SCALE_PX(36), BOARD_SCALE_PX(36));
    lv_obj_set_style_bg_opa(close, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(close, 0, 0);
    lv_obj_add_event_cb(close, plugin_progress_dismiss_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t * close_label = lv_label_create(close);
    lv_obj_add_style(close_label, &style_theme_text_muted, 0);
    lv_obj_set_style_text_font(close_label, gui_theme_font(GUI_FONT_ROLE_TITLE), 0);
    lv_label_set_text(close_label, "×");
    lv_obj_center(close_label);

    plugin_progress_message = lv_label_create(card);
    lv_obj_add_style(plugin_progress_message, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(plugin_progress_message, gui_theme_font(GUI_FONT_ROLE_BODY), 0);
    lv_obj_set_width(plugin_progress_message, LV_PCT(100));
    lv_obj_set_style_max_height(plugin_progress_message, BOARD_SCALE_PX(84), 0);
    lv_label_set_long_mode(plugin_progress_message, LV_LABEL_LONG_WRAP);
    plugin_progress_set_message(message);

    plugin_progress_bar = lv_bar_create(card);
    lv_obj_set_width(plugin_progress_bar, LV_PCT(100));
    lv_obj_set_height(plugin_progress_bar, BOARD_SCALE_PX(12));
    lv_bar_set_range(plugin_progress_bar, 0, 100);
    lv_obj_add_style(plugin_progress_bar, &style_theme_card_bg, LV_PART_MAIN);
    lv_obj_add_style(plugin_progress_bar, gui_theme_accent_style(), LV_PART_INDICATOR);

    plugin_progress_percent = lv_label_create(card);
    lv_obj_add_style(plugin_progress_percent, &style_theme_text_muted, 0);
    lv_obj_set_style_text_font(plugin_progress_percent, gui_theme_font(GUI_FONT_ROLE_STATUS), 0);
    lv_obj_set_width(plugin_progress_percent, LV_PCT(100));
    lv_obj_set_style_text_align(plugin_progress_percent, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_bg_color(plugin_progress_bar,
                              lv_obj_get_style_text_color(plugin_progress_percent, LV_PART_MAIN), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(plugin_progress_bar, LV_OPA_20, LV_PART_MAIN);
    plugin_progress_set_percent(percent);
    return true;
}

bool gui_plugin_update_progress(const char * message, int percent) {
    if (!gui_plugin_progress_is_visible() || !plugin_progress_percent_valid(percent)) return false;
    plugin_progress_set_message(message);
    plugin_progress_set_percent(percent);
    return true;
}
