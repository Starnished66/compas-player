/* The popup that offers store plugins for one purpose, such as a theme. */
#include "gui_plugin_store_internal.h"
#include "../../text/i18n/i18n.h"
#include <stdio.h>

void store_add_plugin_row(int index) {
    plugin_store_result_t * row = &store_rows[index];
    plugin_store_details_t details = {0};
    (void) plugin_store_get_details(row->id, &details);
    char status[64];
    const char * secondary = store_row_status(row, status, sizeof(status));
    lv_obj_t * pill = add_pill_row_base(store_list, row->name[0] ? row->name : row->id);
    lv_obj_delete(lv_obj_get_child(pill, 0)); /* Replace the base row's one-line title. */
    const lv_font_t * body_font = gui_theme_font(GUI_FONT_ROLE_BODY);
    const lv_font_t * subtext_font = gui_theme_font(GUI_FONT_ROLE_SUBTEXT);
    int32_t subtext_line = lv_font_get_line_height(subtext_font);
    int32_t row_height = lv_font_get_line_height(body_font) + 3 * subtext_line +
                         2 * BOARD_SCALE_PX(4) + 2 * BOARD_SCALE_PX(10);
    if (row_height < GUI_SETTINGS_ROW_HEIGHT + BOARD_SCALE_PX(8))
        row_height = GUI_SETTINGS_ROW_HEIGHT + BOARD_SCALE_PX(8);
    lv_obj_set_height(pill, row_height);

    lv_obj_t * text = lv_obj_create(pill);
    lv_obj_remove_style_all(text);
    lv_obj_set_size(text, pill_row_default_width() - GUI_TEXT_INSET - BOARD_SCALE_PX(72),
                    LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(text, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(text, BOARD_SCALE_PX(4), 0);
    lv_obj_align(text, LV_ALIGN_LEFT_MID, GUI_TEXT_INSET, 0);
    lv_obj_remove_flag(text, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t * title = lv_label_create(text);
    lv_label_set_text(title, row->name[0] ? row->name : row->id);
    lv_obj_set_width(title, lv_pct(100));
#if defined(BOARD_TEMPOTEC_V1)
    /* V1 rows reserve one body-font title line plus the description and
     * status lines below. Keep long catalog names on that line; the full
     * title remains available in its details popup. */
    lv_obj_set_height(title, lv_font_get_line_height(body_font));
#endif
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_add_style(title, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(title, body_font, 0);
    lv_obj_t * description = lv_label_create(text);
    lv_label_set_text(description, details.description[0] ? details.description : TR("No description"));
    lv_obj_set_width(description, lv_pct(100));
    lv_obj_set_height(description, 2 * subtext_line);
    lv_label_set_long_mode(description, LV_LABEL_LONG_DOT);
    lv_obj_add_style(description, &style_theme_text_muted, 0);
    lv_obj_set_style_text_font(description, subtext_font, 0);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(description, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    if (secondary[0]) {
        lv_obj_t * label = lv_label_create(text);
        lv_label_set_text(label, secondary);
        lv_obj_set_width(label, lv_pct(100));
#if defined(BOARD_TEMPOTEC_V1)
        lv_obj_set_height(label, subtext_line);
#endif
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        lv_obj_add_style(label, &style_theme_text_muted, 0);
        lv_obj_set_style_text_font(label, subtext_font, 0);
        lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }
    build_navigation_chevron(pill, BOARD_SCALE_PX(20), false, 0);
    lv_obj_add_flag(pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(pill, store_row_clicked_cb, LV_EVENT_CLICKED, (void *) (intptr_t) index);
}

static void add_picker_popup_row(int index) {
    plugin_store_result_t * row = &store_rows[index];
    plugin_store_details_t details = {0};
    (void) plugin_store_get_details(row->id, &details);
    bool incompatible = row->incompatible || row->state == PLUGIN_STORE_PLUGIN_INCOMPATIBLE;
    bool removed = row->state == PLUGIN_STORE_PLUGIN_REMOVED;
    bool disabled = incompatible || removed;
    bool selected = store_picker_is_selected && store_picker_is_selected(row->id);
    char status[80];
    const char * status_text = NULL;
    if (incompatible) status_text = TR("Needs newer firmware");
    else if (removed) status_text = TR("No longer in the catalog");
    else if (row->state == PLUGIN_STORE_PLUGIN_INSTALLED) status_text = TR("Already installed");
    else if (row->state == PLUGIN_STORE_PLUGIN_MANUAL) status_text = TR("Installed manually");
    else if (row->state == PLUGIN_STORE_PLUGIN_UPDATE) {
        if (row->version[0]) snprintf(status, sizeof(status), TR("Update available · %s"), row->version);
        else snprintf(status, sizeof(status), "%s", TR("Update available"));
        status_text = status;
    }
    lv_obj_t * row_obj = lv_obj_create(store_picker_list);
    lv_obj_set_width(row_obj, lv_pct(100));
    lv_obj_set_height(row_obj, LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(row_obj, ui_list_row_height(), 0);
    lv_obj_set_style_radius(row_obj, BOARD_SCALE_PX(10), 0);
    lv_obj_add_style(row_obj, &pill_row_bg_style, 0);
    lv_obj_set_style_bg_opa(row_obj, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_hor(row_obj, BOARD_SCALE_PX(12), 0);
    lv_obj_set_style_pad_ver(row_obj, BOARD_SCALE_PX(6), 0);
    lv_obj_set_style_pad_column(row_obj, BOARD_SCALE_PX(10), 0);
    lv_obj_add_style(row_obj, &list_row_pressed_style, LV_STATE_PRESSED);
    lv_obj_set_flex_flow(row_obj, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row_obj, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(row_obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(row_obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(row_obj, store_picker_row_clicked_cb, LV_EVENT_CLICKED, (void *) (intptr_t) index);

    lv_obj_t * text = lv_obj_create(row_obj);
    lv_obj_remove_style_all(text);
    lv_obj_set_width(text, 0);
    lv_obj_set_flex_grow(text, 1);
    lv_obj_set_height(text, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(text, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(text, BOARD_SCALE_PX(2), 0);
    lv_obj_remove_flag(text, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t * title = lv_label_create(text);
    lv_label_set_text(title, row->name[0] ? row->name : row->id);
    lv_obj_set_width(title, lv_pct(100));
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_add_style(title, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(title, gui_theme_font(GUI_FONT_ROLE_ROW), 0);
    lv_obj_t * desc = lv_label_create(text);
    lv_label_set_text(desc, removed ? TR("No longer in the catalog") :
                      details.description[0] ? details.description : TR("No description"));
    lv_obj_set_width(desc, lv_pct(100));
    lv_obj_set_height(desc, 2 * lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_SUBTEXT)));
    lv_label_set_long_mode(desc, LV_LABEL_LONG_DOT);
    lv_obj_add_style(desc, &style_theme_text_muted, 0);
    lv_obj_set_style_text_font(desc, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    lv_obj_remove_flag(title, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(desc, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    if (status_text) {
        lv_obj_t * status_label = lv_label_create(text);
        lv_label_set_text(status_label, status_text);
        lv_obj_set_width(status_label, lv_pct(100));
        lv_label_set_long_mode(status_label, LV_LABEL_LONG_DOT);
        lv_obj_add_style(status_label, &style_theme_text_muted, 0);
        lv_obj_set_style_text_font(status_label, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
        lv_obj_remove_flag(status_label, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }

    build_check_box(row_obj, selected);
    if (disabled) {
        lv_obj_set_style_opa(row_obj, LV_OPA_50, 0);
        lv_obj_add_state(row_obj, LV_STATE_DISABLED);
    }
}

void store_populate_picker_popup(bool preserve_scroll) {
    if (!store_picker_list || !store_picker_mode || !store_rows) return;
    int32_t scroll_y = preserve_scroll ? lv_obj_get_scroll_y(store_picker_list) : 0;
    lv_obj_clean(store_picker_list);
    bool any = false;
    for (size_t i = 0; i < store_row_count; ++i) {
        if (store_rows[i].player_layout || store_rows[i].theme_pack) continue;
        add_picker_popup_row((int) i);
        any = true;
    }
    if (!any) {
        lv_obj_t * empty = lv_label_create(store_picker_list);
        lv_label_set_text(empty, TR("No plugins are available in the catalog."));
        lv_obj_add_style(empty, &style_theme_text_muted, 0);
        lv_obj_set_style_text_font(empty, gui_theme_font(GUI_FONT_ROLE_BODY), 0);
        lv_obj_set_width(empty, lv_pct(100));
        lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    }
    lv_obj_update_layout(store_picker_list);
    lv_obj_scroll_to_y(store_picker_list, scroll_y, LV_ANIM_OFF);
}

void store_show_picker_popup(void) {
    if (!store_picker_mode || !store_picker_is_selected || !store_picker_toggle) return;
    store_populate_picker_popup(false);
    gui_popup_show(&store_picker_popup);
}

void store_resolve_pending_picker(void) {
    if (store_origin_on_top(store_picker_origin)) {
        store_picker_pending = false;
        store_show_picker_popup();
    } else {
        store_clear_picker_request();
    }
}
