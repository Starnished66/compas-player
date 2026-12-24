#include "gui_plugins.h"
#include "../player/transport/player_volume_popup.h"
#include "gui_plugins_internal.h"
#include "plugin_control_dashboard.h"
#include "plugin_status.h"
#include "../text/i18n/i18n.h"
#include "../application/gui.h"
#include "../library/browse/gui_file_manager.h"
#include "../../library/browser/files/file_browser.h"
#include "../appearance/gui_theme.h"
#include "../appearance/gui_color_picker.h"
#include "../shell/gui_notifications.h"
#include "../library/browse/gui_library.h"
#include "../player/screen/gui_queue.h"
#include "../player/screen/gui_player.h"
#include "../shell/gui_reload.h"
#include "../text/rendering/gui_text_input.h"
#include "../widgets/builders/screen_builders.h"
#include "../shell/gui_navigation.h"
#include "../shell/gui_shell.h"
#include "../../library/metadata/parsing/metadata.h"
#include "../../audio/engine/audio.h"
#include "../../core/persistence/settings.h"
#include "../assets/assets.h"
#include "../../hardware/device/device_config.h"
#include "../../library/browser/paths/library_paths.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

/* Reusable pool of plugin list screens because nav_push() treats pushing the
 * current top screen as a reload, so chained plugin.show_list() calls need
 * distinct screens for Back. Four slots bound typical nesting under NAV_STACK_MAX. */
lv_obj_t * plugin_list_screens[PLUGIN_LIST_SCREEN_POOL_SIZE];
lv_obj_t * plugin_list_title_labels[PLUGIN_LIST_SCREEN_POOL_SIZE];
lv_obj_t * plugin_list_lists[PLUGIN_LIST_SCREEN_POOL_SIZE];
int plugin_list_selected_indices[PLUGIN_LIST_SCREEN_POOL_SIZE];

/* Native picker screens (file, color). A picker reports a copied result after
 * navigation has left its screen, so plugin code never runs inside an LVGL
 * event. The screen is reusable and kept until the next open or teardown. */
typedef struct {
    lv_obj_t * screen;
    lv_timer_t * timer;
    bool active;
    bool finishing; /* a result is chosen or the picker is being cancelled */
    void (*dispatch)(void); /* hands the result to the plugin manager */
} plugin_picker_t;

static void plugin_file_picker_dispatch(void);
static void plugin_color_picker_dispatch(void);
static plugin_picker_t plugin_file_picker = { .dispatch = plugin_file_picker_dispatch };
static plugin_picker_t plugin_color_picker = { .dispatch = plugin_color_picker_dispatch };
static file_browser_t * plugin_picker_browser;
static char plugin_picker_result[PATH_MAX];
static int32_t plugin_color_result = -1; /* -1: cancelled */
static lv_obj_t * plugin_color_widget;

/* The picker is still open while it is on top, or while the shared keyboard
 * it opened (a color picker's hex entry) sits directly above it. */
static bool plugin_picker_open(const plugin_picker_t * p) {
    int depth = gui_navigation_get_depth();
    return gui_navigation_is_top(p->screen) ||
           (depth >= 2 && gui_navigation_get_screen_at(depth - 1) == gui_text_input_get_screen() &&
            gui_navigation_get_screen_at(depth - 2) == p->screen);
}

static void plugin_picker_timer_cb(lv_timer_t * timer) {
    plugin_picker_t * p = lv_timer_get_user_data(timer);
    if (!p->active || gui_navigation_transition_in_progress()) return;
    if (plugin_picker_open(p)) return;
    p->finishing = true;
    p->active = false;
    /* Back/Home may leave the reusable screen below other navigation items.
     * Remove every occurrence only after transitions have settled. */
    for (int i = gui_navigation_get_depth() - 1; i >= 0; i--)
        if (gui_navigation_get_screen_at(i) == p->screen) nav_remove_stack_slot(i);
    p->timer = NULL;
    lv_timer_delete(timer);
    p->dispatch();
}

/* Pushes the built screen and starts watching for it to leave the stack. */
static bool plugin_picker_start(plugin_picker_t * p) {
    /* A push during a slide can be lost when the slide loads its destination. */
    if (gui_navigation_transition_in_progress()) return false;
    if (p->timer) lv_timer_delete(p->timer);
    p->timer = lv_timer_create(plugin_picker_timer_cb, 25, p);
    if (!p->timer) return false;
    nav_push(p->screen);
    p->active = true;
    return true;
}

/* Drops the screen without navigating (it is off the stack or being torn down). */
static void plugin_picker_discard(plugin_picker_t * p) {
    p->active = false;
    p->finishing = true;
    if (p->timer) { lv_timer_delete(p->timer); p->timer = NULL; }
    if (!p->screen) return;
    gui_navigation_remove_screen_instances(&p->screen, 1);
    lv_obj_delete(p->screen);
    p->screen = NULL;
}

static void plugin_picker_cancel(plugin_picker_t * p) {
    p->finishing = true;
    p->active = false;
    if (p->timer) { lv_timer_delete(p->timer); p->timer = NULL; }
    if (!p->screen) return;
    if (gui_navigation_is_top(p->screen)) nav_pop();
    else gui_navigation_remove_screen_instances(&p->screen, 1);
}

static void plugin_file_picker_dispatch(void) {
    char result[PATH_MAX];
    snprintf(result, sizeof(result), "%s", plugin_picker_result);
    plugin_file_picker.active = false;
    plugin_picker_result[0] = '\0';
    plugin_manager_file_picker_complete(result[0] ? result : NULL);
}

static void plugin_color_picker_dispatch(void) {
    int32_t result = plugin_color_result;
    plugin_color_picker.active = false;
    plugin_color_result = -1;
    plugin_manager_color_picker_complete(result);
}

static void plugin_picker_file_selected(const char * path) {
    if (plugin_file_picker.finishing) return;
    snprintf(plugin_picker_result, sizeof(plugin_picker_result), "%s", path ? path : "");
    plugin_file_picker.finishing = true;
    nav_pop();
}

/* Tags the check mark a selected row carries, so it can be found again. */
static const char plugin_list_check_tag = 0;

/* Marks the selected row as native option rows do (add_pill_option_row()):
 * an accent outline and a check mark at the end of the row. */
void plugin_list_apply_selection(int slot, int selected_index) {
    lv_obj_t * list = plugin_list_lists[slot];
    uint32_t count = lv_obj_get_child_count(list);
    for (uint32_t i = 0; i < count; i++) {
        lv_obj_t * row = lv_obj_get_child(list, (int32_t) i);
        bool selected = (int) i == selected_index;
        lv_obj_set_style_outline_width(row, selected ? 3 : 0, 0);
        lv_obj_t * check = NULL;
        for (uint32_t c = 0; c < lv_obj_get_child_count(row); c++) {
            lv_obj_t * child = lv_obj_get_child(row, (int32_t) c);
            if (lv_obj_get_user_data(child) == &plugin_list_check_tag) check = child;
        }
        if (selected) {
            lv_obj_set_style_outline_color(row, accent_lv_color(), 0);
            lv_obj_set_style_outline_pad(row, -3, 0);
            if (!check) {
                check = lv_label_create(row);
                lv_obj_set_user_data(check, (void *) &plugin_list_check_tag);
                lv_label_set_text(check, LV_SYMBOL_OK);
                lv_obj_add_style(check, gui_theme_accent_style(), 0);
                lv_obj_set_style_text_font(check, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
                lv_obj_align(check, LV_ALIGN_RIGHT_MID, BOARD_SCALE_PX(-20), 0);
                lv_obj_remove_flag(check, LV_OBJ_FLAG_CLICKABLE);
            }
        } else if (check) {
            lv_obj_delete(check);
        }
    }
    plugin_list_selected_indices[slot] = selected_index;
}

void gui_plugin_play_paths(const char * const * paths, int count, int start_index, bool open_player) {
    if (count <= 0) return;
    if (start_index < 0) start_index = 0;
    if (start_index >= count) start_index = count - 1;

    char ** new_playlist = malloc(sizeof(char *) * count);
    if (!new_playlist) return;
    for (int i = 0; i < count; i++) {
        new_playlist[i] = paths[i] ? strdup(paths[i]) : strdup("");
    }
    if (open_player) on_file_selected(new_playlist, count, start_index);
    else on_file_selected_stay(new_playlist, count, start_index);
}

/* Builds synthetic "remote://<provider>/<track_id>" playlist entries and
 * publishes the metadata table all-or-nothing before handoff. Re-validates
 * every key and allocation so any failure leaves current playback untouched. */
void gui_plugin_play_remote_tracks(const remote_track_meta_t * tracks, int count, int start_index) {
    if (count <= 0) return;
    if (!gui_player_local_playback_allowed()) return;
    if (start_index < 0) start_index = 0;
    if (start_index >= count) start_index = count - 1;

    char ** new_playlist = malloc(sizeof(char *) * (size_t) count);
    if (!new_playlist) return;

    int built = 0;
    for (; built < count; built++) {
        char key[256];
        if (!remote_track_make_key(tracks[built].provider, tracks[built].track_id, key, sizeof(key))) break;
        new_playlist[built] = strdup(key);
        if (!new_playlist[built]) break;
    }
    if (built != count) {
        for (int j = 0; j < built; j++) free(new_playlist[j]);
        free(new_playlist);
        return;
    }

    if (!remote_track_meta_set_all(tracks, count)) {
        for (int j = 0; j < count; j++) free(new_playlist[j]);
        free(new_playlist);
        return;
    }

    clear_player_source(); /* a remote queue has no on-device list to go back to -- same as a Subsonic stream queue */
    on_file_selected(new_playlist, count, start_index);
}

void gui_plugin_show_toast(const char * msg, uint32_t duration_ms) {
    show_info_toast_for(msg, duration_ms);
}

void gui_plugin_set_background_color(const char * slot, uint32_t rgb) {
    lv_color_t color = lv_color_hex(rgb);

    if (strcmp(slot, "screen") == 0) {
        lv_style_set_bg_color(&style_theme_screen_bg, color);
        lv_obj_report_style_change(&style_theme_screen_bg);
    } else if (strcmp(slot, "card") == 0) {
        lv_style_set_bg_color(&style_theme_card_bg, color);
        lv_obj_report_style_change(&style_theme_card_bg);
        gui_theme_update_surface_contrast();
    } else if (strcmp(slot, "list_row") == 0) {
        lv_style_set_bg_color(&list_row_style, color);
        lv_obj_report_style_change(&list_row_style);
        /* pill_row_bg_style is the same "list_row" slot for pill rows --
         * see its own comment in screen_builders.h for why it's a separate
         * style object rather than reusing list_row_style directly. */
        lv_style_set_bg_color(&pill_row_bg_style, color);
        lv_obj_report_style_change(&pill_row_bg_style);
        gui_theme_update_surface_contrast();
    }
    /* Else: unknown slot -- plugin_ui_bindings.c's l_plugin_set_background_color()
     * already validates against the three known names and raises a Lua
     * error before ever reaching here, so this is unreachable in practice;
     * silently ignored rather than asserting, matching this file's own
     * "degraded but working" tolerance elsewhere. */
    /* A reload rebuilds these widgets and refreshes them once it is done. */
    if (!gui_reload_in_progress()) {
        gui_shell_refresh_theme_colors();
        gui_player_update_backdrop_contrast();
    }
}

/* Same shape as gui_plugin_set_background_color() above, for text color --
 * see screen_builders.h's own comment on style_theme_text_primary/
 * style_theme_text_muted for scope (destructive-red and accent-tinted text
 * are deliberately not covered). "primary" also mutates list_row_style's
 * own text_color so list rows -- which attach list_row_style directly, not
 * style_theme_text_primary -- stay in sync with the rest of the app's
 * primary text. */
void gui_plugin_set_text_color(const char * slot, uint32_t rgb) {
    lv_color_t color = lv_color_hex(rgb);

    if (strcmp(slot, "primary") == 0) {
        lv_style_set_text_color(&style_theme_text_primary, color);
        lv_style_set_image_recolor(&style_theme_text_primary, color);
        lv_obj_report_style_change(&style_theme_text_primary);
        lv_style_set_text_color(&list_row_style, color);
        lv_obj_report_style_change(&list_row_style);
        gui_theme_update_surface_contrast();
    } else if (strcmp(slot, "muted") == 0) {
        lv_style_set_text_color(&style_theme_text_muted, color);
        lv_style_set_image_recolor(&style_theme_text_muted, color);
        lv_obj_report_style_change(&style_theme_text_muted);
    }
    /* Else: unreachable -- see gui_plugin_set_background_color()'s own
     * comment on l_plugin_set_text_color() validating first. */
    /* A reload rebuilds these widgets and refreshes them once it is done. */
    if (!gui_reload_in_progress()) {
        gui_shell_refresh_theme_colors();
        gui_player_update_backdrop_contrast();
    }
}

/* Backing storage for plugin.set_home_layout() -- gui_settings.c's
 * build_home_screen() reads this directly (extern via home_layout.h), same
 * "shared mutable state declared in the owning header, written here"
 * pattern this file already uses for list_row_style/style_theme_* above.
 * Unlike those, storing the config never touches LVGL; plugin.refresh_theme()
 * separately rebuilds Home after the calling Lua callback returns. */
home_layout_config_t home_layout_config = { 0 };
launcher_layout_config_t launcher_layout_config = { 0 };
player_layout_config_t player_layout_config = { 0 };

/* plugin_ui_bindings.c's l_plugin_set_home_layout() has already validated every
 * enum-like field (key -> array index, mode, align, text_size) before
 * building *config, so this is a plain copy -- see home_layout.h's own
 * comment for why a call made after boot only affects the NEXT app start. */
void gui_plugin_set_home_layout(const home_layout_config_t * config) {
    home_layout_config = *config;
}

/* See gui.h's own comment. */
void gui_plugin_reset_home_layout(void) {
    home_layout_config = (home_layout_config_t) { 0 };
}

void gui_plugin_set_launcher_layout(const launcher_layout_config_t * config) {
    launcher_layout_config = *config;
}

void gui_plugin_reset_launcher_layout(void) {
    launcher_layout_config = (launcher_layout_config_t) { 0 };
}

void gui_plugin_set_player_layout(const player_layout_config_t * config) {
    player_layout_config = *config;
}

void gui_plugin_reset_player_layout(void) {
    player_layout_config = (player_layout_config_t) { 0 };
}

/* ---- Playback control bridges -- see gui.h's own comment on why these
 * can't just call audio_toggle_pause()/audio_stop()/audio_set_volume()
 * directly from plugin_playback_bindings.c the way plugin.eq_*() calls peq_* directly.
 * Each of these calls the exact same local helper the native UI itself uses
 * for that action, so a plugin-driven change looks identical to a
 * button/remote-control-driven one. ---- */

void gui_plugin_toggle_pause(void) {
    toggle_play_pause();
}

void gui_plugin_stop(void) {
    if (audio_is_playing()) {
        audio_stop();
        set_play_button_state(false);
        plugin_manager_notify_stopped();
    }
}

void gui_plugin_next_track(void) {
    gui_player_step_manual(1);
}

void gui_plugin_prev_track(void) {
    gui_player_step_manual(-1);
}

void gui_plugin_seek(double seconds) {
    audio_seek(seconds);
}

static void plugin_set_volume(int percent, bool show_popup, bool persist) {
    percent = audio_clamp_volume_percent(percent);

    gui_player_set_volume_percent(percent);
    audio_set_volume((float) percent / 100.0f);
    if (persist) {
        gui_player_remember_volume_percent(percent);
        settings_save(&current_settings);
    }
    if (show_popup) show_volume_popup(percent);
    refresh_volume_topbar(percent);
}

void gui_plugin_set_volume(int percent) {
    plugin_set_volume(percent, true, true);
}

void gui_plugin_set_volume_silent(int percent) {
    plugin_set_volume(percent, false, true);
}

void gui_plugin_set_volume_transient(int percent, bool show_popup) {
    plugin_set_volume(percent, show_popup, false);
}

bool gui_plugin_is_playing(void) {
    return audio_is_playing();
}

bool gui_plugin_is_paused(void) {
    return audio_is_paused();
}

double gui_plugin_get_position_seconds(void) {
    return audio_get_position_seconds();
}

double gui_plugin_get_duration_seconds(void) {
    return audio_get_duration_seconds();
}

bool gui_plugin_get_now_playing(char * title_out, size_t title_size, char * artist_out, size_t artist_size,
                                 char * album_out, size_t album_size, double * out_duration_seconds) {
    if (!plugin_now_playing_loaded) return false;

    snprintf(title_out, title_size, "%s", plugin_now_playing_title);
    snprintf(artist_out, artist_size, "%s", plugin_now_playing_artist);
    snprintf(album_out, album_size, "%s", plugin_now_playing_album);
    *out_duration_seconds = plugin_now_playing_duration;
    return true;
}

/* ---- plugin.set_interval()/clear_interval() -- a small fixed pool of
 * lv_timer_t*, same repeating-timer mechanism update_timer_cb()'s own
 * 500ms polling loop already uses (gui_init(), near the end of this file).
 * One shared timer callback for every slot -- its own slot index is read
 * back out via lv_timer_get_user_data() rather than needing one distinct
 * callback function per slot. ---- */
static lv_timer_t * plugin_interval_timers[PLUGIN_MAX_INTERVALS];

static void plugin_interval_timer_cb(lv_timer_t * timer) {
    int slot = (int) (intptr_t) lv_timer_get_user_data(timer);
    plugin_manager_interval_fired(slot);
}

void gui_plugin_set_interval(int slot, uint32_t period_ms) {
    if (slot < 0 || slot >= PLUGIN_MAX_INTERVALS) return;
    if (plugin_interval_timers[slot]) lv_timer_delete(plugin_interval_timers[slot]); /* defensive -- shouldn't happen, l_plugin_set_interval() only hands out a free slot */
    plugin_interval_timers[slot] = lv_timer_create(plugin_interval_timer_cb, period_ms, (void *) (intptr_t) slot);
}

void gui_plugin_clear_interval(int slot) {
    if (slot < 0 || slot >= PLUGIN_MAX_INTERVALS || !plugin_interval_timers[slot]) return;
    lv_timer_delete(plugin_interval_timers[slot]);
    plugin_interval_timers[slot] = NULL;
}

/* plugin.show_text_input() bridge -- wraps this file's own show_text_entry()
 * singleton screen (forward-declared above, defined further down alongside
 * text_entry_screen's own construction). numeric is always false here -- a
 * plugin wanting numeric-only input can validate/convert the returned
 * string itself, not worth a second Lua-facing parameter for. */
void plugin_text_entry_done_cb(const char * text, void * user_data) {
    (void) user_data;
    plugin_manager_text_input_submitted(text);
}

void gui_plugin_show_text_input(const char * title, const char * initial_text, bool is_password) {
    show_text_entry(title, initial_text, is_password, false, plugin_text_entry_done_cb, NULL);
}

typedef struct {
    int type; /* PLUGIN_SETTINGS_ROW_TAP/_TOGGLE/_SLIDER, plugin_manager.h */
    char label[512];
    bool wrap;
    bool toggle_value;
    int slider_min, slider_max, slider_value;
    char icon_path[256]; /* "" = none */
    int32_t row_height;  /* 0 = default, ignored for a slider row */
    int32_t row_width;   /* 0 = default; supported by all row types */
    char text_size[8];   /* "" = this row type's own default -- see populate_plugin_settings_list_screen() */
    char value[32];      /* "" = none; muted text at the row's right edge */
    int bar;             /* -1 = none; 0-100 accent bar under the label */
} plugin_settings_list_row_state_t;

static plugin_settings_list_row_state_t
    plugin_settings_list_row_state[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE][PLUGIN_SETTINGS_LIST_MAX_ROWS];
static int plugin_settings_list_row_state_count[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];

static lv_obj_t * plugin_settings_list_screens[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static lv_obj_t * plugin_settings_list_title_labels[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static lv_obj_t * plugin_settings_list_lists[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
/* Keep the source title separately from the rendered label. LV_LABEL_LONG_DOT
 * may rewrite the label's displayed text, which must not affect update lookup. */
static char * plugin_settings_list_titles[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static int plugin_settings_list_pool_next = 0;
static bool plugin_settings_status_enabled[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static plugin_status_options_t plugin_settings_status_options[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static plugin_status_view_t * plugin_settings_status_views[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static lv_obj_t * plugin_settings_row_objects[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE][PLUGIN_SETTINGS_LIST_MAX_ROWS];

bool gui_plugin_settings_is_top(int slot) {
    return slot >= 0 && slot < PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE &&
           gui_navigation_is_top(plugin_settings_list_screens[slot]);
}

static bool plugin_settings_list_preview_enabled[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static gui_lock_screen_options_t plugin_settings_list_previews[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static bool plugin_settings_list_dashboard_enabled[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static bool plugin_settings_list_faders_enabled[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
/* The fader bank is rebuilt on every update; keep its sideways scroll. */
static lv_obj_t * plugin_settings_fader_banks[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static int32_t plugin_settings_fader_scroll_x[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];
static plugin_control_dashboard_options_t plugin_settings_list_dashboard_options[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];

/* Which slider cards THIS slot registered as swipe dead zones on its last
 * populate -- unregistered (see unregister_swipe_dead_zone()'s own comment)
 * right before lv_obj_clean() frees them on the next populate of this same
 * slot, so swipe_dead_zones[] never holds a dangling pointer into a card
 * this pool slot already deleted. */
static lv_obj_t * plugin_settings_list_slider_cards[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE][PLUGIN_SETTINGS_LIST_MAX_SLIDERS];
static int plugin_settings_list_slider_card_count[PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE];

/* The row itself is now the slider. Its caption/value stay children 0/1;
 * callbacks no longer look for a child-2 rail in a separate card. */
static lv_obj_t * add_pill_slider_row(lv_obj_t * parent, const char * label_text, int min, int max, int value,
                                       lv_event_cb_t slider_event_cb, void * user_data, const char * icon_path,
                                       const char * text_size) {
    if (max <= min) max = min + 1;
    fill_slider_t fill = build_fill_slider(parent, &(fill_slider_cfg_t) {
        .width = pill_row_default_width(), .height = FILL_SLIDER_HEIGHT, .radius = FILL_SLIDER_RADIUS,
        .caption = label_text, .min = min, .max = max, .value = value, .value_format = "%d",
        .symmetrical = min < 0 && max > 0, .event_cb = slider_event_cb, .user_data = user_data,
    });
    lv_obj_t * label = lv_obj_get_child(fill.slider, 0);
    lv_obj_set_style_text_font(label, pill_row_resolve_text_size(text_size), 0);
    if (icon_path) {
        pill_row_apply_icon(fill.slider, label, icon_path, PILL_ROW_ICON_PX_DEFAULT,
                            LV_ALIGN_LEFT_MID, BOARD_SCALE_PX(18), 0);
        lv_obj_t * icon = lv_obj_get_child(fill.slider, 2);
        if (icon) lv_obj_add_flag(icon, LV_OBJ_FLAG_IGNORE_LAYOUT);
        lv_obj_set_style_pad_left(label, BOARD_SCALE_PX(18) + PILL_ROW_ICON_PX_DEFAULT + BOARD_SCALE_PX(12), 0);
    }
    return fill.slider;
}

/* Packs a pool slot + row index into one lv_event_cb_t user_data pointer --
 * PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE and PLUGIN_SETTINGS_LIST_MAX_ROWS
 * are both tiny (2 and 24), so 16 bits each leaves enormous headroom. */
static void * pack_plugin_settings_slot_row(int slot, int row) {
    return (void *) (intptr_t) (((intptr_t) slot << 16) | (intptr_t) (row & 0xFFFF));
}
static int unpack_plugin_settings_slot(void * packed) { return (int) (((intptr_t) packed) >> 16); }
static int unpack_plugin_settings_row(void * packed) { return (int) (((intptr_t) packed) & 0xFFFF); }

static void plugin_settings_tap_row_click_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    void * packed = lv_event_get_user_data(e);
    plugin_manager_settings_list_row_selected(unpack_plugin_settings_slot(packed), unpack_plugin_settings_row(packed));
}

/* Applies a plugin row's optional `height` -- no-op if unset (<=0). Only
 * used for toggle/tap rows (add_pill_row_base()-based, PNG pill background)
 * -- a slider row has its own fixed fill-row height with no
 * spare room to grow into, per plugin.show_settings_list()'s own documented
 * "height ignored for slider" rule. Switches the PNG sprite for a plain
 * rounded-rect fill -- see PILL_ROW_HEIGHT_MIN's own comment in
 * screen_builders.h for why a resized row can't just keep the PNG. */
static void apply_plugin_pill_row_resize(lv_obj_t * row_obj, int32_t row_height, int32_t row_width) {
    if (row_height <= 0 && row_width <= 0) return;
    if (row_height > 0) {
        lv_obj_remove_style(row_obj, &native_row_min_style, 0);
        int32_t height = row_height;
        if (height < PILL_ROW_HEIGHT_MIN) height = PILL_ROW_HEIGHT_MIN;
        if (height > PILL_ROW_HEIGHT_MAX) height = PILL_ROW_HEIGHT_MAX;
        lv_obj_set_height(row_obj, height);
    }
    if (row_width > 0) {
        lv_obj_set_width(row_obj, pill_row_clamp_width(row_width));
    }
    lv_obj_set_style_bg_image_src(row_obj, NULL, 0);
    lv_obj_set_style_radius(row_obj, LIST_ROW_RADIUS, 0);
    lv_obj_add_style(row_obj, &pill_row_bg_style, 0);
}

static void populate_plugin_settings_list_screen(int slot); /* forward -- toggle click rebuilds its own slot */

static void plugin_settings_toggle_row_click_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    void * packed = lv_event_get_user_data(e);
    int slot = unpack_plugin_settings_slot(packed);
    int row = unpack_plugin_settings_row(packed);

    plugin_settings_list_row_state_t * st = &plugin_settings_list_row_state[slot][row];
    st->toggle_value = !st->toggle_value;
    plugin_manager_settings_list_toggled(slot, row, st->toggle_value);
    /* Full rebuild to reflect the flipped on.png/off.png sprite -- same
     * "flip the setting, then repopulate" pattern every native dynamic pill
     * toggle row already uses (e.g. dlna_toggle_cb() -> populate_dlna_screen()),
     * rather than reaching into the row's own image object to swap it in
     * place. */
    if (plugin_settings_status_enabled[slot])
        gui_pill_toggle_row_set_checked(plugin_settings_row_objects[slot][row], st->toggle_value);
    else populate_plugin_settings_list_screen(slot);
}

/* Same VALUE_CHANGED-updates-live/RELEASED-notifies-Lua split as every
 * native settings slider (screen_timeout_slider_event_cb et al.) -- calling
 * back into Lua on every drag tick would hammer the plugin's on_change for a
 * value that only matters once the user lets go. */
static void plugin_settings_slider_event_cb(lv_event_t * e) {
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t * slider = lv_event_get_target(e);
    int32_t value = lv_slider_get_value(slider);
    void * packed = lv_event_get_user_data(e);
    int slot = unpack_plugin_settings_slot(packed);
    int row = unpack_plugin_settings_row(packed);

    bool fader = plugin_settings_list_faders_enabled[slot];

    if (code == LV_EVENT_VALUE_CHANGED) {
        /* A fader has no caption, so its value label is child 0 (build_fill_slider()).
         * For the list slider see add_pill_slider_row()'s own child-index comment. */
        lv_obj_t * value_label = lv_obj_get_child(slider, fader ? 0 : 1);
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", (int) value);
        lv_label_set_text(value_label, buf);
    } else if (code == LV_EVENT_RELEASED) {
        /* A drag that scrolled the fader bank still releases on the slider. */
        if (fader && plugin_settings_list_row_state[slot][row].slider_value == (int) value) return;
        plugin_settings_list_row_state[slot][row].slider_value = (int) value;
        plugin_manager_settings_list_slid(slot, row, (int) value);
    }
}

/* Dashboard tempo changes use the same existing Lua on_change bridge as the
 * list slider. Store the copied row value first because Lua may redraw this
 * pool slot while its event callback is still dispatching. */
static void plugin_settings_dashboard_value_cb(int slot, int row, int value) {
    if (slot < 0 || slot >= PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE || row < 0 ||
        row >= plugin_settings_list_row_state_count[slot]) return;
    plugin_settings_list_row_state[slot][row].slider_value = value;
    plugin_manager_settings_list_slid(slot, row, value);
}

static void clear_plugin_settings_rows(int slot) {
    lv_obj_t * list = plugin_settings_list_lists[slot];
    if (plugin_settings_status_enabled[slot] && plugin_settings_status_views[slot]) {
        /* Keep the status widgets even when ordinary rows change shape. */
        while (lv_obj_get_child_count(list) > 1) lv_obj_delete(lv_obj_get_child(list, -1));
    } else {
        lv_obj_clean(list);
        plugin_settings_status_views[slot] = NULL;
        if (plugin_settings_status_enabled[slot])
            plugin_settings_status_views[slot] = plugin_status_build(list, slot);
    }
    memset(plugin_settings_row_objects[slot], 0, sizeof(plugin_settings_row_objects[slot]));
    if (plugin_settings_status_enabled[slot])
        plugin_status_update(plugin_settings_status_views[slot], &plugin_settings_status_options[slot]);
}

static bool build_plugin_settings_dashboard(int slot) {
    plugin_control_dashboard_row_t rows[PLUGIN_SETTINGS_LIST_MAX_ROWS];
    /* A tile's text after its first newline is its second line. */
    static char titles[PLUGIN_SETTINGS_LIST_MAX_ROWS][sizeof(plugin_settings_list_row_state[0][0].label)];
    int count = plugin_settings_list_row_state_count[slot];
    for (int i = 0; i < count; i++) {
        plugin_settings_list_row_state_t * st = &plugin_settings_list_row_state[slot][i];
        snprintf(titles[i], sizeof(titles[i]), "%s", st->label);
        char * newline = strchr(titles[i], '\n');
        if (newline) *newline = '\0';
        rows[i].type = st->type;
        rows[i].label = titles[i];
        rows[i].toggle_value = st->toggle_value;
        rows[i].slider_min = st->slider_min;
        rows[i].slider_max = st->slider_max;
        rows[i].slider_value = st->slider_value;
        rows[i].icon_path = st->icon_path[0] ? st->icon_path : NULL;
        rows[i].detail = newline ? newline + 1 : NULL;
    }
    plugin_control_dashboard_callbacks_t callbacks = {
        .tap = plugin_manager_settings_list_row_selected,
        .value = plugin_settings_dashboard_value_cb
    };
    return plugin_control_dashboard_build(plugin_settings_list_lists[slot], rows, count, slot,
            &plugin_settings_list_dashboard_options[slot], &callbacks);
}

/* layout = "faders": every slider row becomes a vertical fill slider, side
 * by side in one bank, with its label underneath. */
#define PLUGIN_FADER_BANK_HEIGHT BOARD_SCALE_PY(360)
#define PLUGIN_FADER_GAP BOARD_SCALE_PX(4)
#define PLUGIN_FADER_MIN_WIDTH BOARD_SCALE_PX(30)

static int32_t plugin_fader_width_needed(int slot, const lv_font_t * caption_font, int32_t gap) {
    int32_t need = PLUGIN_FADER_MIN_WIDTH;
    int32_t prev_caption = -1;
    for (int row = 0; row < plugin_settings_list_row_state_count[slot]; row++) {
        plugin_settings_list_row_state_t * st = &plugin_settings_list_row_state[slot][row];
        if (st->type != PLUGIN_SETTINGS_ROW_SLIDER) continue;
        char value[2][16];
        snprintf(value[0], sizeof(value[0]), "%d", st->slider_min);
        snprintf(value[1], sizeof(value[1]), "%d", st->slider_max);
        lv_point_t size;
        lv_text_get_size(&size, st->label, caption_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        /* Captions may spill into the gap; neighbours must still keep
         * clear air between them (centres are col_w + gap apart). */
        int32_t pair = prev_caption >= 0 ? (prev_caption + size.x + 1) / 2 + 4 - gap : size.x / 2;
        if (pair > need) need = pair;
        prev_caption = size.x;
        for (int v = 0; v < 2; v++) {
            lv_text_get_size(&size, value[v], &app_font_player_meta, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            if (size.x + 2 > need) need = size.x + 2;
        }
    }
    return need;
}

static void add_plugin_fader(lv_obj_t * bank, int slot, int row, int32_t col_w, int32_t fader_h,
                             const lv_font_t * caption_font) {
    plugin_settings_list_row_state_t * st = &plugin_settings_list_row_state[slot][row];
    lv_obj_t * column = lv_obj_create(bank);
    lv_obj_remove_style_all(column);
    lv_obj_set_size(column, col_w, PLUGIN_FADER_BANK_HEIGHT);
    lv_obj_set_flex_flow(column, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(column, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(column, BOARD_SCALE_PY(6), 0);
    lv_obj_remove_flag(column, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    int min = LV_MIN(st->slider_min, INT_MAX - 1);
    int max = st->slider_max > min ? st->slider_max : min + 1;
    fill_slider_t fill = build_fill_slider(column, &(fill_slider_cfg_t) {
        .width = col_w, .height = fader_h, .radius = col_w / 2,
        .min = min, .max = max, .value = st->slider_value, .value_format = "%d",
        .symmetrical = min < 0 && max > 0, .event_cb = plugin_settings_slider_event_cb,
        .user_data = pack_plugin_settings_slot_row(slot, row),
    });
    st->slider_value = lv_slider_get_value(fill.slider); /* clamped to the range */
    /* The list theme draws rows flat on the page, so the track needs
     * its own faint fill to read as a fader at all. */
    lv_obj_set_style_bg_color(fill.slider, lv_obj_get_style_text_color(fill.label, LV_PART_MAIN), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(fill.slider, LV_OPA_10, LV_PART_MAIN);

    lv_obj_t * caption = lv_label_create(column);
    lv_label_set_text(caption, st->label);
    lv_obj_add_style(caption, &style_theme_text_primary, 0);
    lv_obj_set_style_text_font(caption, caption_font, 0);
    lv_obj_set_style_text_align(caption, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(caption, LV_SIZE_CONTENT);
    lv_obj_add_flag(column, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_remove_flag(caption, LV_OBJ_FLAG_CLICKABLE);
}

static void build_plugin_settings_fader_bank(int slot) {
    int sliders = 0;
    for (int row = 0; row < plugin_settings_list_row_state_count[slot]; row++)
        if (plugin_settings_list_row_state[slot][row].type == PLUGIN_SETTINGS_ROW_SLIDER) sliders++;
    if (sliders == 0) return;

    /* Inset like a row's label, so the outer faders line up with the text
     * above and below instead of touching the screen edge. */
    int32_t bank_w = pill_row_default_width();
    int32_t inner_w = bank_w - 2 * LIST_ROW_LABEL_INSET;
    const lv_font_t * caption_font = gui_theme_font(GUI_FONT_ROLE_SUBTEXT);
    int32_t caption_h = lv_font_get_line_height(caption_font);

    /* A fader is never narrower than its value or label needs, or
     * PLUGIN_FADER_MIN_WIDTH. If they don't all fit, the bank scrolls
     * sideways instead. */
    int32_t gap = LV_MAX(PLUGIN_FADER_GAP, 4);
    int32_t need = plugin_fader_width_needed(slot, caption_font, gap);
    int32_t col_w = (inner_w - gap * (sliders - 1)) / sliders;
    bool scrolls = col_w < need;
    if (scrolls) {
        /* Size the columns so the last visible one is cut about in half at
         * the screen edge, which shows that the bank scrolls. */
        int32_t span = bank_w - LIST_ROW_LABEL_INSET + gap; /* bleeds to the right edge */
        int32_t fit2 = (2 * span) / (need + gap);           /* columns that fit, x2 */
        int32_t target2 = (fit2 % 2) ? fit2 : fit2 - 1;     /* n + 0.5, rounded down */
        if (target2 < 3) target2 = 3;
        col_w = (2 * span) / target2 - gap;
        if (col_w < need) col_w = need;
    }
    int32_t fader_h = PLUGIN_FADER_BANK_HEIGHT - caption_h - BOARD_SCALE_PY(6);
    /* build_fill_slider() and LVGL pick the orientation from width < height,
     * so a few faders on a wide bank must not take all the width. */
    int32_t max_w = LV_MIN(LV_MAX(fader_h / 3, need), fader_h - 1);
    bool capped = !scrolls && col_w > max_w;
    if (capped) col_w = max_w;

    lv_obj_t * bank = lv_obj_create(plugin_settings_list_lists[slot]);
    plugin_settings_fader_banks[slot] = bank;
    lv_obj_remove_style_all(bank);
    lv_obj_set_size(bank, bank_w, PLUGIN_FADER_BANK_HEIGHT);
    lv_obj_set_style_pad_hor(bank, LIST_ROW_LABEL_INSET, 0);
    lv_obj_set_style_margin_ver(bank, BOARD_SCALE_PY(10), 0);
    lv_obj_set_flex_flow(bank, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(bank, LV_OBJ_FLAG_CLICKABLE);
    if (scrolls) {
        /* Faders scroll under the side padding to the screen edge. A sideways
         * drag on a vertical fader chains here (LVGL), so any fader is a
         * handle for scrolling the bank. */
        lv_obj_set_flex_align(bank, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_column(bank, gap, 0);
        lv_obj_set_scroll_dir(bank, LV_DIR_HOR);
        lv_obj_set_scrollbar_mode(bank, LV_SCROLLBAR_MODE_OFF);
        lv_obj_remove_flag(bank, LV_OBJ_FLAG_SCROLL_ELASTIC);
        lv_obj_add_flag(bank, LV_OBJ_FLAG_SCROLLABLE);
    } else if (capped) {
        lv_obj_set_flex_align(bank, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        int32_t spacing = col_w / 2;
        if (sliders > 1) spacing = LV_MIN(spacing, (inner_w - sliders * col_w) / (sliders - 1));
        lv_obj_set_style_pad_column(bank, spacing, 0);
        lv_obj_remove_flag(bank, LV_OBJ_FLAG_SCROLLABLE);
    } else {
        lv_obj_set_flex_align(bank, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
        lv_obj_remove_flag(bank, LV_OBJ_FLAG_SCROLLABLE);
    }

    for (int row = 0; row < plugin_settings_list_row_state_count[slot]; row++) {
        if (plugin_settings_list_row_state[slot][row].type != PLUGIN_SETTINGS_ROW_SLIDER) continue;
        add_plugin_fader(bank, slot, row, col_w, fader_h, caption_font);
    }

    if (scrolls) {
        /* Scrolling is clamped to the content, so only now can it go back
         * to where the last build left it. */
        lv_obj_update_layout(bank);
        lv_obj_scroll_to_x(bank, plugin_settings_fader_scroll_x[slot], LV_ANIM_OFF);
    }
}

static void build_plugin_settings_slider(int slot, int row) {
    plugin_settings_list_row_state_t * st = &plugin_settings_list_row_state[slot][row];
    lv_obj_t * card = add_pill_slider_row(plugin_settings_list_lists[slot], st->label,
        st->slider_min, st->slider_max, st->slider_value, plugin_settings_slider_event_cb,
        pack_plugin_settings_slot_row(slot, row), st->icon_path[0] ? st->icon_path : NULL,
        st->text_size[0] ? st->text_size : NULL);
    lv_obj_set_width(card, pill_row_clamp_width(st->row_width > 0 ? st->row_width : pill_row_default_width()));
    if (plugin_settings_list_slider_card_count[slot] < PLUGIN_SETTINGS_LIST_MAX_SLIDERS)
        plugin_settings_list_slider_cards[slot][plugin_settings_list_slider_card_count[slot]++] = card;
}

/* A row's optional right-hand value and its bar under the label. The value
 * ends where the label column ends; the bar spans the label and the value.
 * Returns the label width left over. */
static int32_t plugin_settings_row_extras(lv_obj_t * row_obj, lv_obj_t * label,
                                          const plugin_settings_list_row_state_t * st,
                                          int32_t left, int32_t label_width) {
    int32_t span = label_width;
    lv_obj_t * value = NULL;
    int32_t value_x = 0;
    if (st->value[0]) {
        value = lv_label_create(row_obj);
        lv_obj_add_style(value, &style_theme_text_muted, 0);
        lv_obj_set_style_text_font(value, gui_theme_font(GUI_FONT_ROLE_SUBTEXT), 0);
        lv_label_set_text(value, st->value);
        lv_obj_update_layout(value);
        /* A long value gives up its end, never the label's room. */
        if (lv_obj_get_width(value) > label_width / 2) {
            lv_label_set_long_mode(value, LV_LABEL_LONG_DOT);
            lv_obj_set_size(value, LV_MAX(label_width / 2, 0),
                            lv_font_get_line_height(lv_obj_get_style_text_font(value, LV_PART_MAIN)));
            lv_obj_update_layout(value);
        }
        value_x = left + label_width - lv_obj_get_width(value);
        label_width = LV_MAX(label_width - lv_obj_get_width(value) - BOARD_SCALE_PX(12), 0);
    }
    int32_t text_y = 0;
    if (st->bar >= 0) {
        int32_t bar_height = BOARD_SCALE_PX(6);
        int32_t gap = BOARD_SCALE_PX(8);
        int32_t text_height = lv_font_get_line_height(lv_obj_get_style_text_font(label, LV_PART_MAIN));
        lv_obj_t * bar = lv_bar_create(row_obj);
        lv_obj_set_size(bar, span, bar_height);
        lv_bar_set_range(bar, 0, 100);
        lv_bar_set_value(bar, st->bar, LV_ANIM_OFF);
        lv_obj_add_style(bar, gui_theme_accent_style(), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(bar, lv_obj_get_style_text_color(label, LV_PART_MAIN), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bar, LV_OPA_20, LV_PART_MAIN);
        lv_obj_remove_flag(bar, LV_OBJ_FLAG_CLICKABLE);
        /* Text and bar centred as one group, like a row's summary line. */
        int32_t needed = text_height + gap + bar_height + LIST_ROW_TEXT_VERTICAL_PADDING;
        if (lv_obj_get_height(row_obj) < needed) lv_obj_set_height(row_obj, needed);
        text_y = -(gap + bar_height) / 2;
        lv_obj_align(label, LV_ALIGN_LEFT_MID, left, text_y);
        lv_obj_align(bar, LV_ALIGN_LEFT_MID, left, (text_height + gap) / 2);
    }
    if (value) lv_obj_align(value, LV_ALIGN_LEFT_MID, value_x, text_y);
    return label_width;
}

static void build_plugin_settings_row(int slot, int row) {
    plugin_settings_list_row_state_t * st = &plugin_settings_list_row_state[slot][row];
    if (st->type == PLUGIN_SETTINGS_ROW_SLIDER) {
        build_plugin_settings_slider(slot, row);
        return;
    }
    lv_obj_t * list = plugin_settings_list_lists[slot];
    if (st->type == PLUGIN_SETTINGS_ROW_HEADER) {
        plugin_settings_row_objects[slot][row] = add_section_header(list, st->label);
        return;
    }
    bool toggle = st->type == PLUGIN_SETTINGS_ROW_TOGGLE;
    bool text_only = st->type == PLUGIN_SETTINGS_ROW_TEXT;
    lv_obj_t * row_obj = toggle ? add_pill_toggle_row(list, st->label, st->toggle_value, NULL)
        : text_only ? add_pill_row_base(list, st->label) : add_pill_chevron_row(list, st->label, NULL);
    if (text_only) lv_obj_remove_flag(row_obj, LV_OBJ_FLAG_CLICKABLE);
    plugin_settings_row_objects[slot][row] = row_obj;
    if (!text_only) lv_obj_add_event_cb(row_obj,
        toggle ? plugin_settings_toggle_row_click_cb : plugin_settings_tap_row_click_cb,
        LV_EVENT_CLICKED, pack_plugin_settings_slot_row(slot, row));
    lv_obj_t * label = lv_obj_get_child(row_obj, 0);
    const char * icon = st->icon_path[0] ? st->icon_path : NULL;
    lv_obj_set_style_text_font(label, pill_row_resolve_text_size(st->text_size[0] ? st->text_size : NULL), 0);
    pill_row_apply_icon(row_obj, label, icon, LIST_ROW_ICON_SIZE, LV_ALIGN_LEFT_MID, LIST_ROW_ICON_INSET, 0);
    apply_plugin_pill_row_resize(row_obj, st->row_height, st->row_width);
    int32_t left = icon ? LIST_ROW_LABEL_WITH_ICON_INSET : LIST_ROW_LABEL_INSET;
    lv_obj_align(label, LV_ALIGN_LEFT_MID, left, 0);
    int32_t label_width = toggle ? pill_row_toggle_label_width(row_obj, label, lv_obj_get_child(row_obj, 1))
        : pill_row_clamp_width(st->row_width > 0 ? st->row_width : pill_row_default_width()) - left
            - (text_only ? LIST_ROW_LABEL_INSET : LIST_ROW_CHEVRON_RESERVE);
    if (!toggle) label_width = plugin_settings_row_extras(row_obj, label, st, left, label_width);
    configure_plugin_row_label(row_obj, label, label_width, st->wrap);
}

/* Rebuild rows while preserving status widgets and the current scroll position. */
static void populate_plugin_settings_list_screen(int slot) {
    for (int i = 0; i < plugin_settings_list_slider_card_count[slot]; i++)
        unregister_swipe_dead_zone(plugin_settings_list_slider_cards[slot][i]);
    plugin_settings_list_slider_card_count[slot] = 0;
    lv_obj_t * list = plugin_settings_list_lists[slot];
    int32_t scroll_y = lv_obj_get_scroll_y(list);
    if (plugin_settings_fader_banks[slot]) {
        plugin_settings_fader_scroll_x[slot] = lv_obj_get_scroll_x(plugin_settings_fader_banks[slot]);
        plugin_settings_fader_banks[slot] = NULL; /* deleted by the clear below */
    }
    clear_plugin_settings_rows(slot);
    if (plugin_settings_list_preview_enabled[slot])
        gui_lock_screen_create_preview(list, &plugin_settings_list_previews[slot]);
    if (plugin_settings_list_dashboard_enabled[slot] && build_plugin_settings_dashboard(slot))
        goto restore_scroll;
    int count = plugin_settings_list_row_state_count[slot];
    if (count <= 0 && !plugin_settings_status_enabled[slot])
        add_plugin_empty_state(list, TR("No plugin settings available"));
    if (plugin_settings_list_faders_enabled[slot]) {
        /* Rows keep their order; the bank takes the place of the first
         * slider, so a switch above the sliders stays above the faders. */
        bool bank_built = false;
        for (int row = 0; row < count; row++) {
            if (plugin_settings_list_row_state[slot][row].type != PLUGIN_SETTINGS_ROW_SLIDER) {
                build_plugin_settings_row(slot, row);
            } else if (!bank_built) {
                build_plugin_settings_fader_bank(slot);
                bank_built = true;
            }
        }
        goto restore_scroll;
    }
    for (int row = 0; row < count; row++) build_plugin_settings_row(slot, row);
restore_scroll:
    lv_obj_update_layout(list);
    lv_obj_scroll_to_y(list, scroll_y, LV_ANIM_OFF);
}

static void refresh_plugin_settings_status(int slot) {
    plugin_status_update(plugin_settings_status_views[slot], &plugin_settings_status_options[slot]);
    for (int i = 0; i < plugin_settings_list_row_state_count[slot]; i++) {
        lv_obj_t * row = plugin_settings_row_objects[slot][i];
        plugin_settings_list_row_state_t * st = &plugin_settings_list_row_state[slot][i];
        if (st->type == PLUGIN_SETTINGS_ROW_HEADER) {
            lv_label_set_text(row, st->label);
            continue;
        }
        lv_obj_t * label = lv_obj_get_child(row, 0);
        lv_label_set_text(label, st->label);
        /* Width already includes the icon and switch/chevron reserves. */
        configure_plugin_row_label(row, label, lv_obj_get_width(label), st->wrap);
        if (st->type == PLUGIN_SETTINGS_ROW_TOGGLE)
            gui_pill_toggle_row_set_checked(row, st->toggle_value);
    }
}

/* A bar sits right under a one-line label, so such a row never wraps. */
static bool plugin_settings_row_wraps(int type, bool wrap, int bar) {
    return wrap && type != PLUGIN_SETTINGS_ROW_SLIDER && bar < 0;
}

static int find_live_settings_list(const char * raw_title) {
    /* Prefer the most deeply nested live screen with this title. This
     * lets a child settings chooser refresh its covered parent in place
     * without adding another navigation entry. */
    for (int depth = gui_navigation_get_depth() - 1; depth >= 0; depth--) {
        lv_obj_t * live = gui_navigation_get_screen_at(depth);
        for (int candidate = 0; candidate < PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE; candidate++) {
            if (plugin_settings_list_screens[candidate] == live &&
                plugin_settings_list_titles[candidate] &&
                strcmp(plugin_settings_list_titles[candidate], raw_title) == 0) {
                return candidate;
            }
        }
    }
    return -1;
}

/* Pick a slot not currently on the nav stack so opening a child list after
 * Back cannot overwrite its live parent. Falls back to round-robin if every
 * slot is simultaneously nested, overwriting an ancestor and its Lua refs. */
static int take_settings_list_slot(void) {
    int slot = plugin_settings_list_pool_next;
    for (int i = 0; i < PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE; i++) {
        int candidate = (plugin_settings_list_pool_next + i) % PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE;
        if (!gui_navigation_contains(plugin_settings_list_screens[candidate])) {
            slot = candidate;
            break;
        }
    }
    plugin_settings_list_pool_next = (slot + 1) % PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE;
    return slot;
}

static void set_settings_list_options(int slot, const gui_lock_screen_options_t * preview,
                                      const struct plugin_control_dashboard_options * dashboard,
                                      const struct plugin_status_options * status, bool faders) {
    plugin_settings_status_enabled[slot] = status != NULL;
    if (status) plugin_settings_status_options[slot] = *status;
    plugin_settings_list_preview_enabled[slot] = preview != NULL;
    if (preview) plugin_settings_list_previews[slot] = *preview;
    else memset(&plugin_settings_list_previews[slot], 0, sizeof(plugin_settings_list_previews[slot]));
    plugin_settings_list_dashboard_enabled[slot] = dashboard != NULL;
    plugin_settings_list_faders_enabled[slot] = faders;
    if (dashboard) plugin_settings_list_dashboard_options[slot] = *dashboard;
    else memset(&plugin_settings_list_dashboard_options[slot], 0, sizeof(plugin_settings_list_dashboard_options[slot]));
}

int gui_plugin_show_settings_list(const char * title, const int * row_types, const char * const * labels,
                                   const bool * toggle_initial, const int * slider_min, const int * slider_max,
                                   const int * slider_value, const char * const * icon_paths, const int32_t * heights,
                                   const int32_t * widths, const char * const * text_sizes,
                                   const bool * wrap_labels, const char * const * values,
                                   const int * bars, int count, bool update_existing,
                                   const gui_lock_screen_options_t * preview,
                                   const struct plugin_control_dashboard_options * dashboard,
                                   const struct plugin_status_options * status, bool faders) {
    const char * raw_title = title ? title : "";
    int slot = update_existing ? find_live_settings_list(raw_title) : -1;
    bool updating_existing = slot >= 0;
    if (slot < 0) slot = take_settings_list_slot();

    char * owned_title = strdup(raw_title);
    if (!owned_title) return -1;
    free(plugin_settings_list_titles[slot]);
    plugin_settings_list_titles[slot] = owned_title;

    /* The screen can be covered while its rows are rebuilt in place. Drop
     * the cached Back image before mutating that covered screen's contents. */
    if (updating_existing)
        gui_navigation_invalidate_back_snapshot(plugin_settings_list_screens[slot]);

    lv_label_set_text(plugin_settings_list_title_labels[slot], raw_title);
    configure_plugin_screen_title(plugin_settings_list_title_labels[slot]);

    int n = count;
    if (n > PLUGIN_SETTINGS_LIST_MAX_ROWS) n = PLUGIN_SETTINGS_LIST_MAX_ROWS;
    if (n < 0) n = 0;
    bool refresh_status = updating_existing && status && plugin_settings_status_enabled[slot] &&
                          plugin_settings_status_views[slot] && n == plugin_settings_list_row_state_count[slot];
    for (int i = 0; refresh_status && i < n; i++) {
        bool wrap = plugin_settings_row_wraps(row_types[i], wrap_labels && wrap_labels[i], bars ? bars[i] : -1);
        plugin_settings_list_row_state_t * old = &plugin_settings_list_row_state[slot][i];
        refresh_status = old->type == row_types[i] && old->row_height == heights[i] &&
                         old->row_width == widths[i] && old->wrap == wrap &&
                         strcmp(old->icon_path, icon_paths[i] ? icon_paths[i] : "") == 0 &&
                         strcmp(old->text_size, text_sizes[i] ? text_sizes[i] : "") == 0 &&
                         strcmp(old->value, values && values[i] ? values[i] : "") == 0 &&
                         old->bar == (bars ? bars[i] : -1);
    }
    for (int i = 0; i < n; i++) {
        plugin_settings_list_row_state_t * st = &plugin_settings_list_row_state[slot][i];
        st->type = row_types[i];
        st->wrap = plugin_settings_row_wraps(row_types[i], wrap_labels && wrap_labels[i], bars ? bars[i] : -1);
        snprintf(st->label, st->wrap ? sizeof(st->label) : 96, "%s", labels[i] ? labels[i] : "");
        st->toggle_value = toggle_initial[i];
        st->slider_min = slider_min[i];
        st->slider_max = slider_max[i];
        st->slider_value = slider_value[i];
        snprintf(st->icon_path, sizeof(st->icon_path), "%s", icon_paths[i] ? icon_paths[i] : "");
        st->row_height = heights[i];
        st->row_width = widths[i];
        snprintf(st->text_size, sizeof(st->text_size), "%s", text_sizes[i] ? text_sizes[i] : "");
        snprintf(st->value, sizeof(st->value), "%s", values && values[i] ? values[i] : "");
        st->bar = bars ? bars[i] : -1;
    }
    plugin_settings_list_row_state_count[slot] = n;

    set_settings_list_options(slot, preview, dashboard, status, faders);
    if (!updating_existing) { /* a new screen starts at the first fader */
        plugin_settings_fader_banks[slot] = NULL;
        plugin_settings_fader_scroll_x[slot] = 0;
    }

    if (!updating_existing)
        lv_obj_scroll_to_y(plugin_settings_list_lists[slot], 0, LV_ANIM_OFF);

    if (refresh_status) refresh_plugin_settings_status(slot);
    else populate_plugin_settings_list_screen(slot);
    if (!updating_existing) nav_push(plugin_settings_list_screens[slot]);
    return slot;
}

void gui_plugins_init(void) {
    for (int i = 0; i < PLUGIN_LIST_SCREEN_POOL_SIZE; i++) {
        plugin_list_screens[i] = build_subsonic_list_screen(TR("Plugin"), &plugin_list_title_labels[i], &plugin_list_lists[i]);
    }
    for (int i = 0; i < PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE; i++) {
        plugin_settings_list_screens[i] = build_subsonic_list_screen(TR("Plugin Settings"), &plugin_settings_list_title_labels[i], &plugin_settings_list_lists[i]);
        plugin_settings_list_preview_enabled[i] = false;
        memset(&plugin_settings_list_previews[i], 0, sizeof(plugin_settings_list_previews[i]));
        plugin_settings_status_enabled[i] = false;
        plugin_settings_status_views[i] = NULL;
        memset(plugin_settings_row_objects[i], 0, sizeof(plugin_settings_row_objects[i]));
        plugin_settings_list_dashboard_enabled[i] = false;
        memset(&plugin_settings_list_dashboard_options[i], 0, sizeof(plugin_settings_list_dashboard_options[i]));
        plugin_settings_list_faders_enabled[i] = false;
        plugin_settings_fader_banks[i] = NULL;
        plugin_settings_fader_scroll_x[i] = 0;
    }
}

/* For gui_reload.c's in-process UI reload -- deletes every pool screen this
 * module owns so gui_plugins_init() can rebuild them from a clean slate
 * without leaking the old objects. Also resets the slider card counts for
 * each slot -- while the slider card objects themselves are children of their
 * own plugin_settings_list_screens[] slot and get freed along with it, we
 * must reset the counts so that a subsequent populate_plugin_settings_list_screen()
 * doesn't iterate stale counts and call unregister_swipe_dead_zone() on
 * already-freed pointers. */
void gui_plugins_teardown(void) {
    gui_plugin_close_progress();
    gui_plugin_close_confirmation();
    plugin_manager_confirmation_cancelled();
    gui_plugin_close_menu();
    plugin_manager_menu_cancelled();
    plugin_picker_result[0] = '\0';
    plugin_color_result = -1;
    plugin_picker_discard(&plugin_file_picker);
    plugin_picker_browser = NULL;
    plugin_picker_discard(&plugin_color_picker);
    plugin_color_widget = NULL;
    for (int i = 0; i < PLUGIN_LIST_SCREEN_POOL_SIZE; i++) {
        ui_delete(&plugin_list_screens[i]);
    }
    for (int i = 0; i < PLUGIN_SETTINGS_LIST_SCREEN_POOL_SIZE; i++) {
        ui_delete(&plugin_settings_list_screens[i]);
        free(plugin_settings_list_titles[i]);
        plugin_settings_list_titles[i] = NULL;
        plugin_settings_list_slider_card_count[i] = 0;
        plugin_settings_list_preview_enabled[i] = false;
        memset(&plugin_settings_list_previews[i], 0, sizeof(plugin_settings_list_previews[i]));
        plugin_settings_status_enabled[i] = false;
        plugin_settings_status_views[i] = NULL;
        memset(plugin_settings_row_objects[i], 0, sizeof(plugin_settings_row_objects[i]));
        plugin_settings_list_dashboard_enabled[i] = false;
        memset(&plugin_settings_list_dashboard_options[i], 0, sizeof(plugin_settings_list_dashboard_options[i]));
        plugin_settings_list_faders_enabled[i] = false;
        plugin_settings_fader_banks[i] = NULL;
        plugin_settings_fader_scroll_x[i] = 0;
    }
}

bool gui_plugin_refresh_library(const char * folder, bool * invalid_folder) {
    bool whole = !folder || !folder[0];
    if (invalid_folder) *invalid_folder = !whole && !gui_library_folder_updatable(folder);
    if ((invalid_folder && *invalid_folder) || gui_library_has_background_work()) return false;
    if (whole) start_library_rescan();
    else if (!start_library_update_folder(folder)) return false;
    return true;
}

bool gui_plugin_open_file_manager(const char * folder) {
    return gui_file_manager_open(folder);
}

static void plugin_picker_back_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if (!file_browser_go_up_for_screen(plugin_file_picker.screen)) nav_pop();
}

bool gui_plugin_pick_file(const char * folder) {
    plugin_picker_t * p = &plugin_file_picker;
    if (p->active) return false;
    if (!p->screen) {
        p->screen = lv_obj_create(NULL);
        if (!p->screen) return false;
        lv_obj_add_style(p->screen, &style_theme_screen_bg, 0);
        build_screen_header(p->screen, TR("Select a file"), plugin_picker_back_cb, NULL, NULL);
    }
    p->finishing = false;
    plugin_picker_result[0] = '\0';
    if (!plugin_picker_browser) {
        file_browser_options_t options = { .on_pick_file = plugin_picker_file_selected };
        plugin_picker_browser = file_browser_create(p->screen, MUSIC_ROOT_DIR, &options);
        if (!plugin_picker_browser) return false;
        finalize_screen_navigation(p->screen);
    }
    if (!file_browser_open_dir(plugin_picker_browser, folder ? folder : MUSIC_ROOT_DIR)) return false;
    return plugin_picker_start(p);
}

void gui_plugin_cancel_file_picker(void) {
    plugin_picker_cancel(&plugin_file_picker);
}

static void plugin_color_done_cb(lv_event_t * e) {
    if (lv_event_get_code(e) != LV_EVENT_CLICKED || plugin_color_picker.finishing) return;
    plugin_color_result = (int32_t) gui_color_picker_get_rgb(plugin_color_widget);
    plugin_color_picker.finishing = true;
    nav_pop();
}

bool gui_plugin_pick_color(uint32_t rgb, const uint32_t * presets, int preset_count) {
    plugin_picker_t * p = &plugin_color_picker;
    /* The previous screen may still be sliding out after a cancel; it is
     * deleted below, so wait for the transition to settle. */
    if (p->active || gui_navigation_transition_in_progress()) return false;
    plugin_picker_discard(p);
    p->screen = lv_obj_create(NULL);
    if (!p->screen) return false;
    lv_obj_add_style(p->screen, &style_theme_screen_bg, 0);
    lv_obj_remove_flag(p->screen, LV_OBJ_FLAG_SCROLLABLE);
    build_screen_header(p->screen, TR("Select a color"), generic_back_cb, NULL, NULL);

    int32_t top = STATUS_BAR_CLEARANCE + TITLE_ROW_HEIGHT;
    int32_t card_w = BOARD_SCREEN_WIDTH - 2 * BOARD_SCALE_PX(20);
    int32_t done_h = BOARD_SCALE_PX(56);
    int32_t done_band = done_h + HOME_INDICATOR_CONTENT_INSET;

    lv_obj_t * body = lv_obj_create(p->screen);
    lv_obj_remove_style_all(body);
    lv_obj_set_size(body, BOARD_SCREEN_WIDTH, BOARD_SCREEN_HEIGHT - top - done_band);
    lv_obj_set_pos(body, 0, top);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(body, BOARD_SCALE_PX(8), 0);
    lv_obj_set_style_pad_bottom(body, BOARD_SCALE_PX(16), 0);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);
    plugin_color_widget = gui_color_picker_create(body, card_w, rgb, presets, preset_count, NULL, NULL);
    if (!plugin_color_widget) {
        plugin_picker_discard(p);
        return false;
    }

    lv_obj_t * done = gui_card_create(p->screen, card_w);
    lv_obj_set_size(done, card_w, done_h);
    lv_obj_align(done, LV_ALIGN_BOTTOM_MID, 0, -HOME_INDICATOR_CONTENT_INSET);
    lv_obj_add_flag(done, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(done, plugin_color_done_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t * done_label = gui_card_text(done, TR("Done"), GUI_FONT_ROLE_ROW, false);
    lv_obj_add_style(done_label, gui_theme_accent_style(), 0);
    lv_obj_center(done_label);

    finalize_screen_navigation(p->screen);
    p->finishing = false;
    plugin_color_result = -1;
    if (plugin_picker_start(p)) return true;
    plugin_picker_discard(p);
    return false;
}

void gui_plugin_cancel_color_picker(void) {
    plugin_picker_cancel(&plugin_color_picker);
}

void gui_plugin_refresh_file_browsers(void) {
    file_browser_refresh_all();
}
