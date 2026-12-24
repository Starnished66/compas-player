#include "gui_plugin_store.h"
#include "gui_plugin_store_internal.h"
#include "../../assets/assets.h"
#include "../../text/i18n/i18n.h"

#include "../../shell/gui_navigation.h"
#include "../../shell/gui_notifications.h"
#include "../../shell/gui_reload.h"
#include "../../shell/gui_shell.h"
#include "../../network/gui_network.h"
#include "../../appearance/gui_theme.h"
#include "../../settings/setup/gui_setup.h"
#include "../../../network/store/plugins/plugin_store.h"
#include "../../widgets/builders/screen_builders.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { ACTION_INSTALL, ACTION_UPDATE, ACTION_REPLACE, ACTION_REMOVE,
               ACTION_CANCEL, ACTION_CLOSE, ACTION_PRIMARY, ACTION_DISMISS,
               ACTION_PICKER_DONE, ACTION_PICKER_CANCEL } store_action_t;

static lv_obj_t * store_screen;
lv_obj_t * store_list;
static lv_obj_t * store_title;
plugin_store_result_t * store_rows;
size_t store_row_count;
static uint64_t store_result_generation_seen;
static bool store_changed_dirty;
static bool store_ui_active;
static bool store_open_when_ready;
static lv_obj_t * store_open_origin;
static bool store_is_refresh;
static gui_plugin_store_view_t store_view;
/* Start Update all as soon as the Updates view has opened. */
static bool store_auto_update_all;
static bool store_pending_update_all;
static bool store_push_pending; /* open the store once the busy screen's pop has finished */
static bool store_confirm_pending; /* likewise for the replace-files question */
bool store_picker_mode;
bool store_picker_pending;
static bool store_picker_refresh_pending;
lv_obj_t * store_picker_origin;
bool (*store_picker_is_selected)(const char * id);
void (*store_picker_toggle)(const char * id, const char * name);
static void (*store_picker_done)(void);
static bool store_layout_picker_mode;
static bool store_layout_picker_pending;
static lv_obj_t * store_layout_picker_origin;
static bool (*store_layout_is_selected)(const char * id);
static void (*store_layout_select)(const char * id, const char * name);
static bool store_setup_catalog_pending;
static bool store_setup_catalog_ready;
static lv_obj_t * store_setup_origin;
static uint64_t store_preview_generation_seen;
static int store_selected_index = -1;
static store_action_t detail_primary_action;
static char store_selected_id[64];
static gui_busy_handle_t store_busy;
static gui_popup_t store_detail_popup, store_remove_popup, store_confirm_popup;
static lv_obj_t * store_detail_title, *store_detail_body, *store_remove_title, *store_confirm_title, *store_picker_title;
gui_popup_t store_picker_popup;
lv_obj_t * store_picker_list;
static lv_obj_t * store_header_review_updates_btn;

static void populate_store_screen(bool preserve_scroll);
static bool start_catalog_refresh(gui_plugin_store_view_t view);
static void player_layout_refresh_cb(lv_event_t * e);
static void layout_picker_card_cb(lv_event_t * e);
static void review_updates_cb(lv_event_t * e);
static void store_updates_refresh_cb(lv_event_t * e);
static void theme_store_refresh_cb(lv_event_t * e);

static bool ensure_store_rows(void) {
    if (store_rows) return true;
    store_rows = calloc(PLUGIN_STORE_MAX_RESULTS, sizeof(*store_rows));
    if (!store_rows) return false;
    store_row_count = 0;
    store_result_generation_seen = UINT64_MAX;
    return true;
}

static void release_store_rows(void) {
    free(store_rows);
    store_rows = NULL;
    store_row_count = 0;
    store_result_generation_seen = UINT64_MAX;
    store_setup_catalog_ready = false;
    store_setup_catalog_pending = false;
    store_setup_origin = NULL;
}

static bool setup_catalog_in_use(void) {
    return (store_setup_origin && gui_navigation_contains(store_setup_origin)) ||
           (store_picker_mode && store_picker_origin && gui_navigation_contains(store_picker_origin)) ||
           (store_picker_pending && store_picker_origin && gui_navigation_contains(store_picker_origin)) ||
           (store_layout_picker_mode && store_layout_picker_origin &&
            gui_navigation_contains(store_layout_picker_origin)) ||
           (store_layout_picker_pending && store_layout_picker_origin &&
            gui_navigation_contains(store_layout_picker_origin));
}

static bool store_refresh_allowed(void) {
    if (!gui_shell_wifi_connected()) {
        show_error_toast(TR("No network detected. Connect to a network to download plugins."));
        return false;
    }
    if (gui_plugin_store_operation_active()) {
        show_error_toast(TR("A plugin operation is already in progress"));
        return false;
    }
    return true;
}

static void set_store_title(void) {
    if (!store_title) return;
    if (store_view == STORE_VIEW_LAYOUTS)
        lv_label_set_text(store_title, TR("Download layouts"));
    else if (store_view == STORE_VIEW_THEMES)
        lv_label_set_text(store_title, TR("Download themes"));
    else if (store_view == STORE_VIEW_UPDATES)
        lv_label_set_text(store_title, TR("Extension updates"));
    else
        lv_label_set_text(store_title, TR("Plugin Store"));
}

bool store_origin_on_top(lv_obj_t * o) {
    return o && gui_navigation_is_top(o);
}

static void begin_picker_request(bool (*is_selected)(const char * id),
                                 void (*toggle)(const char * id, const char * name),
                                 void (*done)(void)) {
    store_view = STORE_VIEW_PLUGINS;
    set_store_title();
    store_picker_mode = true;
    store_picker_origin = lv_screen_active();
    store_picker_is_selected = is_selected;
    store_picker_toggle = toggle;
    store_picker_done = done;
}

void store_clear_picker_request(void) {
    store_picker_mode = false;
    store_picker_pending = false;
    store_picker_refresh_pending = false;
    store_picker_origin = NULL;
    store_picker_is_selected = NULL;
    store_picker_toggle = NULL;
    store_picker_done = NULL;
}

static void clear_layout_picker_request(void) {
    store_layout_picker_mode = false;
    store_layout_picker_pending = false;
    store_layout_picker_origin = NULL;
    store_layout_is_selected = NULL;
    store_layout_select = NULL;
}

bool gui_plugin_store_operation_active(void) {
    return store_ui_active || plugin_store_busy() || store_push_pending || store_confirm_pending ||
           store_picker_pending || store_picker_mode || store_layout_picker_mode ||
           store_layout_picker_pending || store_setup_catalog_pending;
}

static bool result_is_installed(const plugin_store_result_t * row) {
    return row->state == PLUGIN_STORE_PLUGIN_INSTALLED ||
           row->state == PLUGIN_STORE_PLUGIN_UPDATE ||
           row->state == PLUGIN_STORE_PLUGIN_REMOVED;
}

/* The store was left (Back, Home), not just covered by the busy screen. */
static bool store_left(void) {
    return !store_screen || !gui_navigation_contains(store_screen);
}

static bool store_preview_popup_visible(void) {
    return gui_popup_is_visible(&store_detail_popup) || gui_popup_is_visible(&store_remove_popup) ||
           gui_popup_is_visible(&store_confirm_popup) || gui_popup_is_visible(&store_picker_popup);
}

static void reset_store_list_to_rows(void) {
    lv_obj_set_flex_flow(store_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(store_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(store_list, 0, 0);
    lv_obj_set_style_pad_right(store_list, 0, 0);
    lv_obj_set_style_pad_column(store_list, GUI_ROW_GAP, 0);
    lv_obj_set_style_pad_row(store_list, GUI_ROW_GAP, 0);
    lv_obj_set_style_pad_top(store_list, GUI_ROW_GAP, 0);
    lv_obj_set_style_pad_bottom(store_list, BOARD_SCALE_PX(8), 0);
}

static bool store_can_prepare_previews(void) {
    /* An arriving preview must not replace the card under a pressed finger
     * or interrupt a scroll gesture while rebuilding the grid. */
    if (store_list && lv_obj_is_scrolling(store_list)) return false;
    for (lv_indev_t * indev = lv_indev_get_next(NULL); indev; indev = lv_indev_get_next(indev))
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER &&
            lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) return false;
    return (store_view == STORE_VIEW_LAYOUTS || store_view == STORE_VIEW_THEMES) && store_screen && store_list &&
           gui_navigation_is_top(store_screen) && !gui_navigation_transition_in_progress() &&
           !store_ui_active && !plugin_store_busy() && !store_push_pending &&
           !store_confirm_pending && !store_picker_pending && !store_picker_mode &&
           !store_preview_popup_visible();
}

static void store_prepare_previews_if_ready(plugin_store_state_t state) {
    if (state != PLUGIN_STORE_READY || !store_can_prepare_previews()) return;
    const char * ids[PLUGIN_STORE_PREVIEW_CAPACITY];
    size_t count = 0;
    lv_obj_update_layout(store_list);
    lv_area_t viewport;
    lv_obj_get_coords(store_list, &viewport);
    lv_area_t nearby = viewport;
    int32_t half_screen = lv_display_get_vertical_resolution(lv_display_get_default()) / 2;
    nearby.y1 -= half_screen;
    nearby.y2 += half_screen;

    /* Prioritize the cards the user can see, then prepare the next screenful
     * in either scroll direction while keeping the request bounded. */
    for (int pass = 0; pass < 2 && count < PLUGIN_STORE_PREVIEW_CAPACITY; pass++) {
        uint32_t child_count = lv_obj_get_child_count(store_list);
        for (uint32_t child_i = 0; child_i < child_count && count < PLUGIN_STORE_PREVIEW_CAPACITY; child_i++) {
            lv_obj_t * card = lv_obj_get_child(store_list, (int32_t) child_i);
            intptr_t encoded_index = (intptr_t) lv_obj_get_user_data(card);
            if (encoded_index <= 0 || (size_t) (encoded_index - 1) >= store_row_count) continue;
            int index = (int) (encoded_index - 1);
            if (!store_rows[index].player_layout && !store_rows[index].theme_pack) continue;
            lv_area_t card_area;
            lv_obj_get_coords(card, &card_area);
            if (card_area.x2 < viewport.x1 || card_area.x1 > viewport.x2) continue;
            bool visible = card_area.y2 >= viewport.y1 && card_area.y1 <= viewport.y2;
            bool near = card_area.y2 >= nearby.y1 && card_area.y1 <= nearby.y2;
            if ((pass == 0 && !visible) || (pass == 1 && (!near || visible))) continue;
            ids[count++] = store_rows[index].id;
        }
    }
    if (count) (void) plugin_store_prepare_previews(ids, count);
}

static void apply_changes(void) {
    store_changed_dirty = false;
    show_info_toast(TR("Refreshing plugins..."));
    gui_reload_request();
}

/* Plugins changed on the card: reload now if the user already left the
 * store, otherwise once they leave it. */
static void note_changed(bool changed) {
    if (!changed) return;
    store_changed_dirty = true;
    if (store_left()) apply_changes();
}

static void store_screen_unloaded_cb(lv_event_t * e) {
    (void) e;
    plugin_store_cancel_previews();
    if (store_left()) {
        gui_popup_hide(&store_detail_popup);
        gui_popup_hide(&store_remove_popup);
        gui_popup_hide(&store_confirm_popup);
        gui_popup_hide(&store_picker_popup);
    }
    if (store_picker_mode && store_left()) store_clear_picker_request();
    if (store_layout_picker_mode && store_left()) clear_layout_picker_request();
    if (store_changed_dirty && store_left()) apply_changes();
    if (store_left() && !store_open_when_ready && !store_push_pending &&
        !setup_catalog_in_use())
        release_store_rows();
}

static void store_screen_loaded_cb(lv_event_t * e) {
    (void) e;
    populate_store_screen(false);
}

static void store_action_cb(lv_event_t * e);

static lv_obj_t * add_action_row(lv_obj_t * popup, const char * text, lv_color_t color,
                                 store_action_t action) {
    return add_popup_action_row(popup, text, color, store_action_cb, (void *) (intptr_t) action);
}

static void popup_backdrop_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    gui_popup_hide(&store_detail_popup);
    gui_popup_hide(&store_remove_popup);
    gui_popup_hide(&store_confirm_popup);
    gui_popup_hide(&store_picker_popup);
    store_clear_picker_request();
}

static void create_popup(gui_popup_t * popup, lv_obj_t ** title_out, lv_obj_t ** body_out,
                         bool with_body) {
    build_titled_popup(popup, popup_backdrop_cb, title_out, with_body ? body_out : NULL);
}

static void build_popups(void) {
    create_popup(&store_detail_popup, &store_detail_title, &store_detail_body, true);
    add_action_row(store_detail_popup.popup, TR("Install"), accent_lv_color(), ACTION_PRIMARY);
    add_action_row(store_detail_popup.popup, TR("Update"), accent_lv_color(), ACTION_UPDATE);
    add_action_row(store_detail_popup.popup, TR("Replace"), accent_lv_color(), ACTION_REPLACE);
    add_action_row(store_detail_popup.popup, TR("Remove"), lv_color_hex(GUI_BREEZE_NEGATIVE), ACTION_REMOVE);
    add_action_row(store_detail_popup.popup, TR("Cancel"), lv_color_hex(GUI_BREEZE_NEGATIVE), ACTION_CANCEL);

    create_popup(&store_remove_popup, &store_remove_title, NULL, false);
    lv_obj_t * body = lv_label_create(store_remove_popup.popup);
    lv_label_set_text(body, TR("Its settings stay on the card."));
    lv_obj_set_width(body, lv_pct(100));
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_style(body, &style_theme_text_muted, 0);
    lv_obj_set_style_text_font(body, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
    add_action_row(store_remove_popup.popup, TR("Remove"), lv_color_hex(GUI_BREEZE_NEGATIVE), ACTION_REMOVE);
    add_action_row(store_remove_popup.popup, TR("Cancel"), lv_color_hex(GUI_BREEZE_NEGATIVE), ACTION_CANCEL);

    create_popup(&store_confirm_popup, &store_confirm_title, NULL, false);
    add_action_row(store_confirm_popup.popup, TR("Replace"), accent_lv_color(), ACTION_REPLACE);
    add_action_row(store_confirm_popup.popup, TR("Update individually"), accent_lv_color(), ACTION_CLOSE);
    add_action_row(store_confirm_popup.popup, TR("Cancel"), lv_color_hex(GUI_BREEZE_NEGATIVE), ACTION_CANCEL);

    create_popup(&store_picker_popup, &store_picker_title, NULL, false);
    lv_label_set_text(store_picker_title, TR("Choose plugins"));
    store_picker_list = lv_obj_create(store_picker_popup.popup);
    lv_obj_remove_style_all(store_picker_list);
    lv_obj_set_width(store_picker_list, lv_pct(100));
    lv_obj_set_height(store_picker_list, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(store_picker_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(store_picker_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(store_picker_list, BOARD_SCALE_PX(6), 0);
    lv_obj_set_scroll_dir(store_picker_list, LV_DIR_VER);
    screen_builders_configure_scrollbar(store_picker_list);
    lv_obj_add_flag(store_picker_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(store_picker_list, LV_OBJ_FLAG_CLICKABLE);
    int32_t popup_height = lv_display_get_vertical_resolution(lv_display_get_default()) -
                           2 * STATUS_BAR_CLEARANCE;
    int32_t picker_fixed_height = 2 * BOARD_SCALE_PX(12) +
        lv_font_get_line_height(gui_theme_font(GUI_FONT_ROLE_ROW)) +
        3 * GUI_ROW_GAP + 2 * BOARD_SCALE_PX(88);
    int32_t popup_list_max = popup_height - picker_fixed_height;
    lv_obj_set_style_max_height(store_picker_list, LV_MAX(BOARD_SCALE_PX(48), popup_list_max), 0);
    add_action_row(store_picker_popup.popup, TR("Done"), accent_lv_color(), ACTION_PICKER_DONE);
    add_action_row(store_picker_popup.popup, TR("Cancel"), lv_color_hex(GUI_BREEZE_NEGATIVE), ACTION_PICKER_CANCEL);
    lv_obj_remove_flag(store_picker_popup.popup, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(store_picker_popup.popup, LV_DIR_NONE);
}

static const char * plugin_status_label(const plugin_store_result_t * row) {
    if (row->incompatible || row->state == PLUGIN_STORE_PLUGIN_INCOMPATIBLE)
        return TR("Needs newer firmware");
    switch (row->state) {
        case PLUGIN_STORE_PLUGIN_UPDATE:
            return TR("Update available");
        case PLUGIN_STORE_PLUGIN_INSTALLED:
            return TR("Installed");
        case PLUGIN_STORE_PLUGIN_REMOVED:
            return TR("Removed");
        case PLUGIN_STORE_PLUGIN_MANUAL:
            return TR("Installed manually");
        default:
            return TR("Available");
    }
}

const char * store_row_status(const plugin_store_result_t * row, char * out, size_t cap) {
    if (row->incompatible || row->state == PLUGIN_STORE_PLUGIN_INCOMPATIBLE)
        return plugin_status_label(row);
    switch (row->state) {
        case PLUGIN_STORE_PLUGIN_UPDATE:
            snprintf(out, cap, TR("Update available · %s"), row->version);
            return out;
        case PLUGIN_STORE_PLUGIN_INSTALLED:
            if (row->version[0]) {
                snprintf(out, cap, TR("Installed · %s"), row->version);
                return out;
            }
            return plugin_status_label(row);
        case PLUGIN_STORE_PLUGIN_REMOVED:
        case PLUGIN_STORE_PLUGIN_MANUAL:
            return plugin_status_label(row);
        default:
            if (row->version[0]) {
                snprintf(out, cap, TR("Available · %s"), row->version);
                return out;
            }
            return plugin_status_label(row);
    }
}

static void show_details(void) {
    if (!store_rows || store_selected_index < 0 ||
        (size_t) store_selected_index >= store_row_count) return;
    const plugin_store_result_t * row = &store_rows[store_selected_index];
    snprintf(store_selected_id, sizeof(store_selected_id), "%s", row->id);
    plugin_store_details_t details = {0};
    bool has_details = plugin_store_get_details(row->id, &details);
    char title[128], body[800], metadata[160];
    snprintf(title, sizeof(title), "%s", row->name[0] ? row->name : row->id);
    const char * state = plugin_status_label(row);
    if (row->version[0]) snprintf(metadata, sizeof(metadata), TR("Version %s · %s"), row->version, state);
    else snprintf(metadata, sizeof(metadata), "%s", state);
    char author_line[160] = "";
    if (has_details && details.author[0]) snprintf(author_line, sizeof(author_line), TR("By %s"), details.author);
    snprintf(body, sizeof(body), "%s\n\n%s%s%s",
             has_details && details.description[0] ? details.description : TR("No description"), metadata,
             author_line[0] ? "\n\n" : "", author_line);
    lv_label_set_text(store_detail_title, title);
    lv_label_set_text(store_detail_body, body);

    bool installed = result_is_installed(row);
    bool manual = row->state == PLUGIN_STORE_PLUGIN_MANUAL;
    bool update = row->state == PLUGIN_STORE_PLUGIN_UPDATE;
    bool removed = row->state == PLUGIN_STORE_PLUGIN_REMOVED;
    bool incompatible = row->incompatible || row->state == PLUGIN_STORE_PLUGIN_INCOMPATIBLE;
    lv_obj_t * primary = lv_obj_get_child(store_detail_popup.popup, 2);
    lv_obj_t * update_row = lv_obj_get_child(store_detail_popup.popup, 3);
    lv_obj_t * replace_row = lv_obj_get_child(store_detail_popup.popup, 4);
    lv_obj_t * remove_row = lv_obj_get_child(store_detail_popup.popup, 5);
    if (primary) {
        lv_label_set_text(lv_obj_get_child(primary, 0), incompatible ? TR("Close") :
                          manual ? TR("Replace") : update ? TR("Update") : TR("Install"));
        detail_primary_action = incompatible ? ACTION_DISMISS : update ? ACTION_UPDATE :
                                manual ? ACTION_REPLACE : ACTION_INSTALL;
        if (removed || (installed && !update && !incompatible)) lv_obj_add_flag(primary, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_clear_flag(primary, LV_OBJ_FLAG_HIDDEN);
    }
    if (update_row) lv_obj_add_flag(update_row, LV_OBJ_FLAG_HIDDEN);
    if (replace_row) lv_obj_add_flag(replace_row, LV_OBJ_FLAG_HIDDEN);
    if (remove_row && installed) lv_obj_clear_flag(remove_row, LV_OBJ_FLAG_HIDDEN);
    else if (remove_row) lv_obj_add_flag(remove_row, LV_OBJ_FLAG_HIDDEN);
    lv_obj_scroll_to_y(lv_obj_get_parent(store_detail_body), 0, LV_ANIM_OFF);
    gui_popup_show(&store_detail_popup);
}

void store_row_clicked_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    store_selected_index = (int) (intptr_t) lv_event_get_user_data(e);
    show_details();
}

void store_picker_row_clicked_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || !store_picker_mode || !store_picker_toggle) return;
    int index = (int) (intptr_t) lv_event_get_user_data(e);
    if (index < 0 || (size_t) index >= store_row_count) return;
    const plugin_store_result_t * row = &store_rows[index];
    if (row->incompatible || row->state == PLUGIN_STORE_PLUGIN_INCOMPATIBLE ||
        row->state == PLUGIN_STORE_PLUGIN_REMOVED) return;
    store_picker_toggle(row->id, row->name[0] ? row->name : row->id);
    /* Rebuild on the next poll, after LVGL has finished dispatching this row's click. */
    store_picker_refresh_pending = true;
}

static bool layout_picker_row_enabled(const plugin_store_result_t * row) {
    return row && row->player_layout && !row->incompatible &&
           row->state != PLUGIN_STORE_PLUGIN_INCOMPATIBLE &&
           row->state != PLUGIN_STORE_PLUGIN_REMOVED;
}

static void layout_picker_card_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || !store_layout_picker_mode ||
        !store_layout_select) return;
    int index = (int) (intptr_t) lv_event_get_user_data(e);
    if (index < 0 || (size_t) index >= store_row_count ||
        !layout_picker_row_enabled(&store_rows[index])) return;
    const plugin_store_result_t * row = &store_rows[index];
    void (*select)(const char *, const char *) = store_layout_select;
    char id[sizeof(row->id)], name[sizeof(row->name)];
    snprintf(id, sizeof(id), "%s", row->id);
    snprintf(name, sizeof(name), "%s", row->name[0] ? row->name : row->id);
    clear_layout_picker_request();
    select(id, name);
    nav_pop();
}

typedef struct {
    char id[64];
    void (*select)(const char * id, const char * name);
} layout_suggestion_ctx_t;

static void layout_suggestion_card_cb(lv_event_t * e) {
    layout_suggestion_ctx_t * ctx = lv_event_get_user_data(e);
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || !ctx || !ctx->select) return;
    const plugin_store_result_t * row = NULL;
    for (size_t i = 0; i < store_row_count; ++i) {
        if (strcmp(store_rows[i].id, ctx->id) == 0 && layout_picker_row_enabled(&store_rows[i])) {
            row = &store_rows[i];
            break;
        }
    }
    if (!row) return;
    char id[sizeof(row->id)], name[sizeof(row->name)];
    snprintf(id, sizeof(id), "%s", row->id);
    snprintf(name, sizeof(name), "%s", row->name[0] ? row->name : row->id);
    ctx->select(id, name);
}

static void layout_suggestion_card_delete_cb(lv_event_t * e) {
    lv_free(lv_event_get_user_data(e));
}

static void start_update_all(void) {
    if (!plugin_store_update_all()) {
        show_error_toast(TR("A plugin operation is already in progress"));
        return;
    }
    store_setup_catalog_ready = false;
    store_ui_active = true;
    store_is_refresh = false;
    store_pending_update_all = true;
    store_busy = gui_busy_show(TR("Updating plugins"), TR("This may take a while"));
    gui_busy_set_progress(store_busy, 0);
}

static void update_all_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (store_view != STORE_VIEW_UPDATES) return;
    start_update_all();
}

static void review_updates_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (store_picker_mode || store_layout_picker_mode || gui_plugin_store_operation_active()) return;
    plugin_store_cancel_previews();
    store_view = STORE_VIEW_UPDATES;
    set_store_title();
    populate_store_screen(false);
}

static void store_updates_refresh_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!store_refresh_allowed()) return;
    (void) start_catalog_refresh(STORE_VIEW_UPDATES);
}

static bool row_has_update(size_t i) {
    return store_rows[i].state == PLUGIN_STORE_PLUGIN_UPDATE && !store_rows[i].incompatible;
}

static bool any_row_has_update(void) {
    for (size_t i = 0; i < store_row_count; i++)
        if (row_has_update(i)) return true;
    return false;
}

static bool row_belongs_to_view(size_t i) {
    if (store_view == STORE_VIEW_LAYOUTS) return store_rows[i].player_layout;
    if (store_view == STORE_VIEW_THEMES) return store_rows[i].theme_pack;
    return !store_rows[i].player_layout && !store_rows[i].theme_pack;
}

static void add_empty_label(const char * text) {
    lv_obj_t * empty = lv_label_create(store_list);
    lv_label_set_text(empty, text);
    lv_obj_add_style(empty, &style_theme_text_muted, 0);
    lv_obj_set_style_text_font(empty, gui_theme_font(GUI_FONT_ROLE_BODY), 0);
    lv_obj_set_width(empty, lv_pct(90));
    lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(empty, BOARD_SCALE_PX(48), 0);
}

static void populate_updates(bool has_any_updates, bool ready) {
    if (has_any_updates) {
        add_section_header(store_list, TR("Updates"));
        add_pill_chevron_row(store_list, TR("Update All"), update_all_cb);
        for (size_t i = 0; i < store_row_count; i++)
            if (row_has_update(i)) store_add_plugin_row((int) i);
    } else if (ready) {
        add_empty_label(TR("No updates available."));
        add_pill_chevron_row(store_list, TR("Refresh plugin catalog"), store_updates_refresh_cb);
    }
}

static void populate_empty_view(bool has_any_updates) {
    if (store_view == STORE_VIEW_PLUGINS && has_any_updates && !store_picker_mode) {
        add_section_header(store_list, TR("Updates"));
        add_pill_chevron_row(store_list, TR("Review updates"), review_updates_cb);
    }
    const char * text = TR("No plugins are available in the catalog.");
    lv_event_cb_t refresh_cb = gui_plugin_store_row_cb;
    if (store_view == STORE_VIEW_LAYOUTS) {
        text = TR("No layouts are available in the catalog.");
        refresh_cb = player_layout_refresh_cb;
    } else if (store_view == STORE_VIEW_THEMES) {
        text = TR("No themes are available in the catalog.");
        refresh_cb = theme_store_refresh_cb;
    }
    add_empty_label(text);
    if (!store_layout_picker_mode && !store_picker_mode)
        add_pill_chevron_row(store_list, TR("Refresh plugin catalog"), refresh_cb);
}

static void add_store_card(size_t i) {
    const plugin_store_result_t * row = &store_rows[i];
    char preview[512], resolved[520], status_text[96];
    const char * preview_src = NULL;
    if (plugin_store_get_preview(row->id, preview, sizeof(preview))) {
        snprintf(resolved, sizeof(resolved), "S:%s", preview);
        preview_src = resolved;
    }
    const char * label = row->name[0] ? row->name : row->id;
    lv_event_cb_t on_click = store_layout_picker_mode ? layout_picker_card_cb : store_row_clicked_cb;
    lv_obj_t * card = add_cover_card(store_list, label, preview_src, 2,
                                      on_click, (void *) (intptr_t) i);
    if (card) lv_obj_set_user_data(card, (void *) (intptr_t) (i + 1));
    if (card && store_layout_picker_mode) {
        bool selected = store_layout_is_selected && store_layout_is_selected(row->id);
        lv_obj_set_style_radius(card, BOARD_SCALE_PX(10), 0);
        lv_obj_set_style_outline_width(card, selected ? BOARD_SCALE_PX(2) : 0, 0);
        lv_obj_set_style_outline_color(card, accent_lv_color(), 0);
        lv_obj_set_style_outline_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_outline_pad(card, BOARD_SCALE_PX(2), 0);
        if (!layout_picker_row_enabled(row))
            lv_obj_set_style_opa(card, LV_OPA_50, 0);
    }
    /* The worker already fits the RGB565 thumbnail to these bounds.
     * File-backed binary images stream by row and cannot transform. */
    if (card && preview_src) {
        lv_obj_t * cover = lv_obj_get_child(card, 0);
        lv_obj_t * image = cover ? lv_obj_get_child(cover, 0) : NULL;
        if (image && lv_obj_check_type(image, &lv_image_class))
            lv_image_set_scale(image, LV_SCALE_NONE);
    }
    const char * status_label = store_row_status(row, status_text, sizeof(status_text));
    if (card && status_label && status_label[0]) {
        lv_obj_t * status = lv_label_create(card);
        lv_label_set_text(status, status_label);
        lv_obj_set_width(status, lv_pct(100));
        lv_label_set_long_mode(status, LV_LABEL_LONG_WRAP);
        lv_obj_add_style(status, &style_theme_text_muted, 0);
        lv_obj_set_style_text_font(status, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
        lv_obj_set_style_text_align(status, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_remove_flag(status, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    }
}

static void populate_cards(void) {
    configure_cover_card_grid(store_list, 2);
    if (store_layout_picker_mode) {
        lv_obj_set_style_pad_top(store_list, BOARD_SCALE_PX(6), 0);
        lv_obj_set_style_pad_bottom(store_list, BOARD_SCALE_PX(6), 0);
    }
    for (size_t i = 0; i < store_row_count; i++)
        if (row_belongs_to_view(i)) add_store_card(i);
}

/* The rows of this view that are installed, or those that are not, under a heading. */
static void add_rows_section(const char * heading, bool installed) {
    bool headed = false;
    for (size_t i = 0; i < store_row_count; i++) {
        if (!row_belongs_to_view(i) || result_is_installed(&store_rows[i]) != installed) continue;
        if (!headed) add_section_header(store_list, heading);
        headed = true;
        store_add_plugin_row((int) i);
    }
}

static void populate_rows(bool has_any_updates) {
    if (has_any_updates && !store_picker_mode) {
        add_section_header(store_list, TR("Updates"));
        add_pill_chevron_row(store_list, TR("Review updates"), review_updates_cb);
        for (size_t i = 0; i < store_row_count; i++)
            if (row_belongs_to_view(i) && row_has_update(i)) store_add_plugin_row((int) i);
    }
    add_rows_section(TR("Installed"), true);
    add_rows_section(TR("Available"), false);
}

static void populate_store_screen(bool preserve_scroll) {
    if (!store_screen || !store_list || !store_rows) return;
    int32_t scroll_y = preserve_scroll ? lv_obj_get_scroll_y(store_list) : 0;
    uint64_t generation_snapshot = plugin_store_preview_generation();
    plugin_store_status_t status;
    plugin_store_get_status(&status, store_rows, PLUGIN_STORE_MAX_RESULTS);
    store_row_count = status.result_count;
    store_result_generation_seen = status.result_generation;
    reset_store_list_to_rows();
    lv_obj_clean(store_list);

    bool has_any_updates = any_row_has_update();
    if (store_header_review_updates_btn) {
        if (store_view == STORE_VIEW_LAYOUTS && has_any_updates && !store_layout_picker_mode && !store_picker_mode) {
            lv_obj_remove_flag(store_header_review_updates_btn, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(store_header_review_updates_btn, LV_OBJ_FLAG_HIDDEN);
        }
    }

    bool any_visible = false;
    for (size_t i = 0; i < store_row_count; i++) any_visible = any_visible || row_belongs_to_view(i);

    bool cards = false;
    if (store_view == STORE_VIEW_UPDATES) {
        populate_updates(has_any_updates, status.state == PLUGIN_STORE_READY);
    } else if (!any_visible && status.state == PLUGIN_STORE_READY) {
        populate_empty_view(has_any_updates);
    } else if (any_visible && (store_view == STORE_VIEW_LAYOUTS || store_view == STORE_VIEW_THEMES)) {
        cards = true;
        populate_cards();
    } else {
        populate_rows(has_any_updates);
    }
    store_preview_generation_seen = generation_snapshot;
    lv_obj_update_layout(store_list);
    if (preserve_scroll) lv_obj_scroll_to_y(store_list, scroll_y, LV_ANIM_OFF);
    if (cards) store_prepare_previews_if_ready(status.state);
}

static bool start_operation(plugin_store_state_t state, bool force) {
    bool started = state == PLUGIN_STORE_INSTALLING ? plugin_store_install(store_selected_id, force) :
                   state == PLUGIN_STORE_UPDATING ? plugin_store_update(store_selected_id, force) :
                   state == PLUGIN_STORE_UNINSTALLING ? plugin_store_uninstall(store_selected_id) : false;
    if (!started) {
        show_error_toast(TR("Could not start the plugin operation"));
        return false;
    }
    store_setup_catalog_ready = false;
    store_ui_active = true;
    store_is_refresh = false;
    store_pending_update_all = false;
    const char * title = state == PLUGIN_STORE_INSTALLING ? TR("Installing plugin") :
                         state == PLUGIN_STORE_UPDATING ? TR("Updating plugins") : TR("Removing plugin");
    store_busy = gui_busy_show(title, TR("This may take a while"));
    gui_busy_set_progress(store_busy, 0);
    return true;
}

static void store_action_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    store_action_t action = (store_action_t) (intptr_t) lv_event_get_user_data(e);
    if (action == ACTION_PICKER_DONE || action == ACTION_PICKER_CANCEL) {
        void (*done)(void) = action == ACTION_PICKER_DONE ? store_picker_done : NULL;
        gui_popup_hide(&store_picker_popup);
        store_clear_picker_request();
        if (done) done();
        return;
    }
    if (action == ACTION_CANCEL) {
        gui_popup_hide(&store_detail_popup);
        gui_popup_hide(&store_remove_popup);
        gui_popup_hide(&store_confirm_popup);
        return;
    }
    if (action == ACTION_REMOVE && gui_popup_is_visible(&store_detail_popup)) {
        if (!store_rows || store_selected_index < 0 ||
            (size_t) store_selected_index >= store_row_count) return;
        const plugin_store_result_t * row = &store_rows[store_selected_index];
        char title[128];
        snprintf(title, sizeof(title), TR("Remove %s?"), row->name[0] ? row->name : row->id);
        lv_label_set_text(store_remove_title, title);
        gui_popup_hide(&store_detail_popup);
        gui_popup_show(&store_remove_popup);
        return;
    }
    if (action == ACTION_REMOVE && gui_popup_is_visible(&store_remove_popup)) {
        gui_popup_hide(&store_remove_popup);
        (void) start_operation(PLUGIN_STORE_UNINSTALLING, false);
        return;
    }
    if (action == ACTION_REPLACE && gui_popup_is_visible(&store_confirm_popup)) {
        gui_popup_hide(&store_confirm_popup);
        if (store_pending_update_all) {
            show_info_toast(TR("Update these plugins individually"));
            store_pending_update_all = false;
        } else if (store_selected_index >= 0 && (size_t) store_selected_index < store_row_count) {
            (void) start_operation(store_rows[store_selected_index].state == PLUGIN_STORE_PLUGIN_UPDATE ?
                                   PLUGIN_STORE_UPDATING : PLUGIN_STORE_INSTALLING, true);
        }
        return;
    }
    if (action == ACTION_CLOSE) {
        gui_popup_hide(&store_detail_popup);
        gui_popup_hide(&store_confirm_popup);
        show_info_toast(TR("Update these plugins individually"));
        store_pending_update_all = false;
        return;
    }
    if (action == ACTION_DISMISS) {
        gui_popup_hide(&store_detail_popup);
        return;
    }
    if (action == ACTION_PRIMARY) action = detail_primary_action;
    if (gui_popup_is_visible(&store_confirm_popup)) return;
    gui_popup_hide(&store_detail_popup);
    if (action == ACTION_INSTALL || action == ACTION_REPLACE)
        (void) start_operation(PLUGIN_STORE_INSTALLING, false);
    else if (action == ACTION_UPDATE)
        (void) start_operation(PLUGIN_STORE_UPDATING, false);
}

static bool start_catalog_refresh(gui_plugin_store_view_t view) {
    if (!gui_shell_wifi_effective_enabled()) {
        show_error_toast(TR("Turn on Wi-Fi and connect first"));
        return false;
    }
    if (gui_plugin_store_operation_active()) {
        show_error_toast(TR("A plugin operation is already in progress"));
        return false;
    }
    if (!ensure_store_rows()) {
        show_error_toast(TR("Not enough memory to load the plugin store"));
        return false;
    }
    if (!plugin_store_refresh()) {
        show_error_toast(TR("Could not start the plugin refresh"));
        return false;
    }
    store_view = view;
    store_setup_catalog_ready = false;
    store_open_origin = lv_screen_active();
    store_ui_active = true;
    store_is_refresh = true;
    store_open_when_ready = (store_open_origin != store_screen);
    set_store_title();
    const char * busy_title;
    if (store_view == STORE_VIEW_LAYOUTS) busy_title = TR("Loading layouts");
    else if (store_view == STORE_VIEW_THEMES) busy_title = TR("Loading themes");
    else if (store_view == STORE_VIEW_UPDATES) busy_title = TR("Loading updates");
    else busy_title = TR("Loading plugins");
    store_busy = gui_busy_show(busy_title, TR("This may take a while"));
    return true;
}

bool gui_plugin_store_open_player_layouts(void) {
    if (!store_refresh_allowed()) return false;
    clear_layout_picker_request();
    return start_catalog_refresh(STORE_VIEW_LAYOUTS);
}

bool gui_plugin_store_open_themes(void) {
    if (!store_refresh_allowed()) return false;
    clear_layout_picker_request();
    return start_catalog_refresh(STORE_VIEW_THEMES);
}

static void theme_store_refresh_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!store_refresh_allowed()) return;
    (void) start_catalog_refresh(STORE_VIEW_THEMES);
}

bool gui_plugin_store_open_updates(void) {
    if (!store_refresh_allowed()) return false;
    clear_layout_picker_request();
    return start_catalog_refresh(STORE_VIEW_UPDATES);
}

bool gui_plugin_store_open_updates_and_update_all(void) {
    if (!gui_plugin_store_open_updates()) return false;
    store_auto_update_all = true;
    return true;
}

bool gui_plugin_store_screen_open(void) {
    return !store_left();
}

static void player_layout_refresh_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!store_refresh_allowed()) return;
    (void) start_catalog_refresh(STORE_VIEW_LAYOUTS);
}

bool gui_plugin_store_setup_catalog_ready(void) {
    if (!store_rows) return false;
    plugin_store_status_t status;
    plugin_store_get_status(&status, NULL, 0);
    if (status.state == PLUGIN_STORE_READY) {
        /* A backend READY state can belong to an earlier Plugin Manager
         * session. Only trust rows fetched by this setup request, an existing
         * fresh cache, or the store UI's own in-flight catalog refresh. */
        if (store_setup_catalog_pending || store_setup_catalog_ready ||
            (store_ui_active && store_is_refresh)) {
            if (status.result_generation != store_result_generation_seen) {
                plugin_store_get_status(&status, store_rows, PLUGIN_STORE_MAX_RESULTS);
                store_row_count = status.result_count;
                store_result_generation_seen = status.result_generation;
            }
            store_setup_catalog_ready = true;
            store_setup_catalog_pending = false;
        }
    } else if (status.state == PLUGIN_STORE_FAILED || status.state == PLUGIN_STORE_IDLE) {
        if (store_setup_catalog_pending) store_setup_catalog_pending = false;
        store_setup_catalog_ready = false;
    } else {
        store_setup_catalog_ready = false;
    }
    return store_setup_catalog_ready;
}

static bool setup_catalog_prepare_for(lv_obj_t * origin) {
    if (store_setup_catalog_pending) return true;
    /* Entering the setup plugin step must validate catalog data with a new
     * request even when the shared backend still says READY from an older
     * store visit. */
    store_setup_catalog_ready = false;
    if (gui_plugin_store_operation_active()) return false;
    if (!gui_shell_wifi_connected()) {
        show_error_toast(TR("No network detected. Connect to a network to download plugins."));
        return false;
    }
    if (!ensure_store_rows()) {
        show_error_toast(TR("Not enough memory to load the plugin store"));
        return false;
    }
    if (!plugin_store_refresh()) {
        show_error_toast(TR("Could not start the plugin refresh"));
        return false;
    }
    store_setup_origin = origin ? origin : lv_screen_active();
    store_view = STORE_VIEW_PLUGINS;
    set_store_title();
    store_setup_catalog_ready = false;
    store_setup_catalog_pending = true;
    return true;
}

bool gui_plugin_store_setup_catalog_prepare(void) {
    lv_obj_t * setup_screen = gui_setup_get_screen();
    return setup_catalog_prepare_for(setup_screen ? setup_screen : lv_screen_active());
}

bool gui_plugin_store_setup_get_plugin(const char * id, plugin_store_result_t * row,
                                      plugin_store_details_t * details) {
    if (!id || !id[0] || !row || !details || !gui_plugin_store_setup_catalog_ready()) return false;
    for (size_t i = 0; i < store_row_count; ++i) {
        if (store_rows[i].state == PLUGIN_STORE_PLUGIN_REMOVED || strcmp(store_rows[i].id, id) != 0) continue;
        *row = store_rows[i];
        return plugin_store_get_details(id, details);
    }
    return false;
}

uint64_t gui_plugin_store_setup_populate_layout_suggestions(
    lv_obj_t * parent, bool (*is_selected)(const char * id),
    void (*select)(const char * id, const char * name)) {
    uint64_t generation = plugin_store_preview_generation();
    if (!gui_plugin_store_setup_catalog_ready()) return generation;

    /* Pin a stable bounded set, including ready entries. Cycling through
     * missing-only batches would repeatedly evict and redownload previews. */
    const char * preview_ids[PLUGIN_STORE_PREVIEW_CAPACITY];
    size_t preview_count = 0;
    int vinyl_index = -1;
    for (size_t i = 0; i < store_row_count; ++i) {
        if (strcmp(store_rows[i].id, GUI_SETUP_LAYOUT_PLUGIN_ID) == 0 &&
            layout_picker_row_enabled(&store_rows[i])) {
            vinyl_index = (int) i;
            break;
        }
    }
    if (vinyl_index >= 0) {
        preview_ids[preview_count++] = store_rows[vinyl_index].id;
    }
    for (size_t i = 0; i < store_row_count && preview_count < PLUGIN_STORE_PREVIEW_CAPACITY; ++i) {
        const plugin_store_result_t * candidate = &store_rows[i];
        if ((int) i == vinyl_index || !layout_picker_row_enabled(candidate)) continue;
        preview_ids[preview_count++] = candidate->id;
    }
    if (preview_count) (void) plugin_store_prepare_previews(preview_ids, preview_count);

    if (!parent || !is_selected || !select || vinyl_index < 0)
        return generation;

    plugin_store_result_t * row = &store_rows[vinyl_index];
    char preview[512], resolved[520];
    const char * preview_src = NULL;
    if (plugin_store_get_preview(row->id, preview, sizeof(preview))) {
        snprintf(resolved, sizeof(resolved), "S:%s", preview);
        preview_src = resolved;
    }
    const char * label = row->name[0] ? row->name : row->id;
    layout_suggestion_ctx_t * ctx = lv_malloc(sizeof(*ctx));
    if (ctx) {
        snprintf(ctx->id, sizeof(ctx->id), "%s", row->id);
        ctx->select = select;
    }
    lv_obj_t * card = add_cover_card(parent, label, preview_src, 2,
                                     ctx ? layout_suggestion_card_cb : NULL, ctx);
    if (!card && ctx) lv_free(ctx);
    if (card) {
        if (ctx) lv_obj_add_event_cb(card, layout_suggestion_card_delete_cb, LV_EVENT_DELETE, ctx);
        bool selected = is_selected(row->id);
        lv_obj_set_style_radius(card, BOARD_SCALE_PX(10), 0);
        lv_obj_set_style_outline_width(card, selected ? BOARD_SCALE_PX(2) : 0, 0);
        lv_obj_set_style_outline_color(card, accent_lv_color(), 0);
        lv_obj_set_style_outline_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_outline_pad(card, BOARD_SCALE_PX(2), 0);
    }
    return generation;
}

bool gui_plugin_store_open_layout_picker(bool (*is_selected)(const char * id),
                                         void (*select)(const char * id, const char * name)) {
    if (!is_selected || !select || store_layout_picker_mode || store_picker_mode ||
        store_ui_active || store_push_pending || store_confirm_pending ||
        (plugin_store_busy() && !store_setup_catalog_pending))
        return false;

    bool ready = gui_plugin_store_setup_catalog_ready();
    if (!ready && !store_setup_catalog_pending &&
        !setup_catalog_prepare_for(lv_screen_active())) return false;

    clear_layout_picker_request();
    store_view = STORE_VIEW_LAYOUTS;
    set_store_title();
    store_layout_picker_mode = true;
    store_layout_picker_pending = true;
    store_layout_picker_origin = lv_screen_active();
    store_layout_is_selected = is_selected;
    store_layout_select = select;
    if (ready) store_push_pending = true;
    return true;
}

bool gui_plugin_store_open_picker(bool (*is_selected)(const char * id),
                                  void (*toggle)(const char * id, const char * name),
                                  void (*done)(void)) {
    if (!is_selected || !toggle) return false;
    if (store_layout_picker_mode || store_layout_picker_pending) return false;
    clear_layout_picker_request();
    if (!gui_shell_wifi_connected()) {
        show_error_toast(TR("No network detected. Connect to a network to download plugins."));
        return false;
    }
    if (store_picker_mode) return false;
    if (store_setup_catalog_pending) {
        begin_picker_request(is_selected, toggle, done);
        store_picker_pending = true;
        return true;
    }
    if (store_ui_active || store_push_pending || store_confirm_pending || plugin_store_busy()) {
        show_error_toast(TR("A plugin operation is already in progress"));
        return false;
    }
    if (gui_plugin_store_setup_catalog_ready()) {
        begin_picker_request(is_selected, toggle, done);
        store_show_picker_popup();
        return true;
    }
    if (!setup_catalog_prepare_for(lv_screen_active())) {
        return false;
    }
    begin_picker_request(is_selected, toggle, done);
    store_picker_pending = true;
    return true;
}

void gui_plugin_store_row_cb(lv_event_t * e) {
    if (e && lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!store_refresh_allowed()) return;
    clear_layout_picker_request();
    (void) start_catalog_refresh(STORE_VIEW_PLUGINS);
}

/* Forgets a picker whose origin screen is gone. */
static void drop_abandoned_pickers(void) {
    if (store_picker_mode && !store_picker_pending && store_picker_origin &&
        !gui_navigation_is_top(store_picker_origin)) {
        gui_popup_hide(&store_picker_popup);
        store_clear_picker_request();
    }
    if (store_picker_pending && store_picker_origin && !gui_navigation_is_top(store_picker_origin))
        store_clear_picker_request();
    if (store_layout_picker_mode && !store_layout_picker_pending && store_left())
        clear_layout_picker_request();
    if (store_layout_picker_pending && store_layout_picker_origin &&
        !gui_navigation_is_top(store_layout_picker_origin))
        clear_layout_picker_request();
}

static void poll_layout_picker(void) {
    if (store_layout_picker_pending && store_origin_on_top(store_layout_picker_origin)) {
        plugin_store_status_t layout_status;
        plugin_store_get_status(&layout_status, NULL, 0);
        if (layout_status.state == PLUGIN_STORE_READY && gui_plugin_store_setup_catalog_ready()) {
            store_push_pending = true;
        } else if ((layout_status.state == PLUGIN_STORE_FAILED ||
                    layout_status.state == PLUGIN_STORE_IDLE) && !store_setup_catalog_pending) {
            clear_layout_picker_request();
            if (layout_status.state == PLUGIN_STORE_FAILED && layout_status.error[0])
                show_error_toast(layout_status.error);
        }
    }
}

static void poll_plugin_picker(void) {
    /* A setup screen may poll catalog readiness before this module's poll.
     * Readiness must still complete a waiting More request even if that poll
     * already consumed store_setup_catalog_pending. */
    if (store_picker_pending) {
        plugin_store_status_t pending_status;
        plugin_store_get_status(&pending_status, NULL, 0);
        if (gui_plugin_store_setup_catalog_ready()) {
            store_resolve_pending_picker();
        } else if (pending_status.state == PLUGIN_STORE_FAILED || pending_status.state == PLUGIN_STORE_IDLE) {
            store_clear_picker_request();
            show_error_toast(pending_status.error[0] ? pending_status.error : TR("Could not load the plugin catalog."));
        }
    }
}

static void poll_setup_catalog(void) {
    if (store_setup_catalog_pending) {
        plugin_store_status_t setup_status;
        plugin_store_get_status(&setup_status, NULL, 0);
        if (setup_status.state == PLUGIN_STORE_READY) {
            (void) gui_plugin_store_setup_catalog_ready();
            if (store_layout_picker_pending && store_origin_on_top(store_layout_picker_origin)) store_push_pending = true;
            if (store_picker_pending) {
                store_resolve_pending_picker();
            }
        } else if (setup_status.state == PLUGIN_STORE_FAILED || setup_status.state == PLUGIN_STORE_IDLE) {
            store_setup_catalog_pending = false;
            store_setup_catalog_ready = false;
            if (store_layout_picker_pending) {
                clear_layout_picker_request();
                if (setup_status.state == PLUGIN_STORE_FAILED && setup_status.error[0])
                    show_error_toast(setup_status.error);
            }
            if (store_picker_pending) {
                store_clear_picker_request();
                if (setup_status.state == PLUGIN_STORE_FAILED && setup_status.error[0])
                    show_error_toast(setup_status.error);
            }
        }
    }
}

/* Opens the store, unless the screen that asked for it is gone. */
static void push_store_screen(void) {
    /* Pushing while the busy screen still slides away would let that
     * animation load Plugin Manager over the store. */
    if (gui_navigation_transition_in_progress()) return;
    store_push_pending = false;
    if (store_picker_pending &&
        !store_origin_on_top(store_picker_origin)) {
        store_clear_picker_request();
        store_open_origin = NULL;
        return;
    }
    if (store_layout_picker_pending &&
        !store_origin_on_top(store_layout_picker_origin)) {
        clear_layout_picker_request();
        store_open_origin = NULL;
        return;
    }
    if (store_open_origin && !gui_navigation_is_top(store_open_origin)) {
        store_open_origin = NULL;
        return;
    }
    store_open_origin = NULL;
    nav_push(store_screen);
    store_picker_pending = false;
    store_layout_picker_pending = false;
}

/* True when Update All was started. */
static bool poll_auto_update_all(void) {
    if (store_auto_update_all && !store_ui_active && !store_push_pending && !store_open_when_ready &&
        store_view == STORE_VIEW_UPDATES && gui_navigation_is_top(store_screen) &&
        !gui_navigation_transition_in_progress()) {
        store_auto_update_all = false;
        start_update_all();
        return true;
    }
    if (store_auto_update_all && !store_ui_active && !store_push_pending && !store_open_when_ready &&
        store_left())
        store_auto_update_all = false; /* the user left before the view opened */
    return false;
}

static void show_replace_confirm(void) {
    /* Replace starts a new busy screen, which is not pushed while the
     * old one is still sliding away: ask only once it is gone. */
    if (gui_navigation_transition_in_progress()) return;
    store_confirm_pending = false;
    gui_popup_show(&store_confirm_popup);
}

/* True when new previews redrew the list. */
static bool poll_store_previews(void) {
    if ((store_view == STORE_VIEW_LAYOUTS || store_view == STORE_VIEW_THEMES) && store_can_prepare_previews()) {
        plugin_store_status_t preview_status;
        plugin_store_get_status(&preview_status, NULL, 0);
        if (preview_status.state == PLUGIN_STORE_READY) {
            store_prepare_previews_if_ready(preview_status.state);
            uint64_t generation = plugin_store_preview_generation();
            if (generation != store_preview_generation_seen) {
                populate_store_screen(true);
                return true;
            }
        }
    }
    return false;
}

static void operation_needs_confirm(const plugin_store_status_t * status) {
    gui_busy_hide(store_busy);
    store_ui_active = false;
    note_changed(status->changed);
    lv_label_set_text(store_confirm_title, TR("Some plugin files were changed on the card. Replace them?"));
    /* Update All cannot force a batch: offer "Update individually"
     * instead of Replace. Both rows are set each time. */
    lv_obj_t * replace = lv_obj_get_child(store_confirm_popup.popup, 1);
    lv_obj_t * individual = lv_obj_get_child(store_confirm_popup.popup, 2);
    if (replace) lv_obj_set_flag(replace, LV_OBJ_FLAG_HIDDEN, store_pending_update_all);
    if (individual) lv_obj_set_flag(individual, LV_OBJ_FLAG_HIDDEN, !store_pending_update_all);
    store_confirm_pending = true;
}

static void operation_failed(const plugin_store_status_t * status) {
    gui_busy_hide(store_busy);
    store_ui_active = false;
    store_open_when_ready = false;
    store_pending_update_all = false;
    store_auto_update_all = false;
    store_setup_catalog_ready = false;
    store_setup_catalog_pending = false;
    store_clear_picker_request();
    note_changed(status->changed); /* Update All may have updated some before failing */
    populate_store_screen(false);
    show_error_toast(status->error[0] ? status->error : TR("Plugin operation failed"));
}

static void operation_done(const plugin_store_status_t * status) {
    gui_busy_hide(store_busy);
    store_ui_active = false;
    store_setup_catalog_pending = false;
    store_setup_catalog_ready = store_is_refresh;
    if (!store_is_refresh) note_changed(status->changed);
    populate_store_screen(false);
    if (status->error[0]) show_error_toast(status->error); /* damaged installed record */
    if (store_open_when_ready) {
        store_open_when_ready = false;
        store_push_pending = true;
    }
    store_is_refresh = false;
    store_pending_update_all = false;
}

/* Follows the refresh, install, update or removal in progress. */
static void poll_store_operation(void) {
    if (!store_ui_active) return;
    plugin_store_status_t status;
    plugin_store_get_status(&status, NULL, 0);
    if (status.state == PLUGIN_STORE_IDLE) {
        /* Reset underneath us (a UI reload): nothing left to report. */
        gui_busy_hide(store_busy);
        store_ui_active = false;
        store_open_when_ready = false;
        store_pending_update_all = false;
        store_auto_update_all = false;
        store_clear_picker_request();
        return;
    }
    if (status.state == PLUGIN_STORE_REFRESHING || status.state == PLUGIN_STORE_INSTALLING ||
        status.state == PLUGIN_STORE_UPDATING || status.state == PLUGIN_STORE_UPDATING_ALL ||
        status.state == PLUGIN_STORE_UNINSTALLING) {
        gui_busy_set_progress(store_busy, status.percent);
        return;
    }
    if (status.state == PLUGIN_STORE_NEEDS_CONFIRM) operation_needs_confirm(&status);
    else if (status.state == PLUGIN_STORE_FAILED) operation_failed(&status);
    else if (status.state == PLUGIN_STORE_READY) operation_done(&status);
}

void poll_plugin_store(void) {
    /* Home can drop the store from the navigation stack without unloading it.
     * A setup flow keeps its catalog until that setup screen leaves too. */
    if (store_left() && !store_open_when_ready && !store_push_pending &&
        !setup_catalog_in_use())
        release_store_rows();
    drop_abandoned_pickers();
    poll_layout_picker();
    poll_plugin_picker();
    poll_setup_catalog();
    if (store_picker_refresh_pending) {
        store_picker_refresh_pending = false;
        if (gui_popup_is_visible(&store_picker_popup)) store_populate_picker_popup(true);
    }
    /* Home drops a covered store from the stack without unloading it. */
    if (store_changed_dirty && !store_ui_active && !store_push_pending && store_left()) apply_changes();
    if (store_open_when_ready && store_ui_active && store_is_refresh &&
        !gui_navigation_is_top(gui_busy_get_screen())) {
        /* The user backed out of the loading screen. Let the catalog worker
         * finish, but do not later open the store. */
        store_open_when_ready = false;
        store_open_origin = NULL;
        store_auto_update_all = false;
        store_clear_picker_request();
    }
    if (store_push_pending) {
        push_store_screen();
        return;
    }
    if (poll_auto_update_all()) return;
    if (store_confirm_pending) {
        show_replace_confirm();
        return;
    }
    if (poll_store_previews()) return;
    poll_store_operation();
}

void gui_plugin_store_init(void) {
    release_store_rows();
    store_result_generation_seen = UINT64_MAX;
    store_row_count = 0;
    store_view = STORE_VIEW_PLUGINS;
    clear_layout_picker_request();
    store_preview_generation_seen = plugin_store_preview_generation();
    store_screen = build_subsonic_list_screen(TR("Plugin Store"), &store_title, &store_list);
    store_header_review_updates_btn = build_top_right_icon_button(store_screen,
                                                                 asset_path("stream_media/download.png"),
                                                                 review_updates_cb);
    if (store_header_review_updates_btn)
        lv_obj_add_flag(store_header_review_updates_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(store_screen, store_screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
    lv_obj_add_event_cb(store_screen, store_screen_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
    build_popups();
}

void gui_plugin_store_teardown(void) {
    plugin_store_cancel_previews();
    store_clear_picker_request();
    clear_layout_picker_request();
    store_setup_catalog_pending = false;
    store_setup_catalog_ready = false;
    gui_popup_teardown(&store_detail_popup);
    gui_popup_teardown(&store_remove_popup);
    gui_popup_teardown(&store_confirm_popup);
    gui_popup_teardown(&store_picker_popup);
    if (store_screen) {
        lv_obj_delete(store_screen);
        store_screen = NULL;
        store_list = NULL;
        store_header_review_updates_btn = NULL;
    }
    release_store_rows();
    store_view = STORE_VIEW_PLUGINS;
    store_title = NULL;
    store_push_pending = false;
    store_confirm_pending = false;
    store_open_when_ready = false;
    store_open_origin = NULL;
    store_auto_update_all = false;
    /* A running worker keeps reporting to the rebuilt screens; otherwise
     * start over. */
    if (!plugin_store_busy()) {
        plugin_store_reset();
        store_ui_active = false;
        store_open_when_ready = false;
        store_pending_update_all = false;
    }
}
