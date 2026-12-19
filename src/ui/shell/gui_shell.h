#pragma once
#include <lvgl/lvgl.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Interactive Player, Back and Home swipes share this recognition threshold.
 * Drawer/widget drag jitter thresholds remain separate and unchanged. */
#define NAV_SWIPE_DEADZONE_PX 12

lv_obj_t * gui_shell_get_home_screen(void);
lv_obj_t * gui_shell_get_dac_home_screen(void);
void gui_shell_refresh_home(void);

/* Effective Wi-Fi enabled state: wifi_control_is_enabled(), except an
 * in-flight toggle's target state wins while it's still settling (see the
 * .c definition). Read-only -- exposes no way to drive the toggle itself. */
bool gui_shell_wifi_effective_enabled(void);
/* Ensure the existing asynchronous Wi-Fi toggle worker is headed to enabled.
 * Idempotent while already enabled or while an enable is in flight. */
bool gui_shell_wifi_ensure_enabled(void);
/* Drive the same worker toward a fixed state (what a quick-drawer tap does).
 * Returns true when accepted, including when already in that state. */
bool gui_shell_wifi_set_enabled(bool enabled);
/* Pieces of the plugin gate (gui_power_plugin_set_wifi). ui_ready is false
 * before the shell is built and after its teardown. */
bool gui_shell_wifi_ui_ready(void);
bool gui_shell_wifi_busy(void);
void gui_shell_wifi_remember_target(bool enabled);
/* plugin.set_wifi_enabled(): refuses while the shell is not built, around a
 * system suspend (until its Wi-Fi restore is taken), while radios are
 * idle-suspended, or while a toggle is settling and the request differs. */
bool gui_power_plugin_set_wifi(bool enabled);
void gui_shell_bt_request_power(bool powered);
bool gui_shell_wifi_enabled_and_settled(void);
/* Cached connection state from the shell's existing Wi-Fi status worker.
 * Does not require the Network settings page's IP/details snapshot. */
bool gui_shell_wifi_connected(void);

void gui_shell_update_quick_drawer_track(const char * title, const char * artist,
                                         const char * album);
/* Mirrors the Player's format badge text into the quick drawer. */
void gui_shell_update_quick_drawer_format(const char * text);
/* Refreshes the drawer's own small cover thumbnail from whatever
 * gui_player_get_current_cover_dsc() currently returns (or the default
 * placeholder if NULL) -- call whenever that changes, not just on a title/
 * artist change, since cover decode can complete later than metadata. */
void gui_shell_refresh_quick_drawer_cover(void);
/* Re-decodes the drawer's four "on" toggle icons with the current accent
 * baked into their circle (they ship with a fixed #009FF6 that LVGL's own
 * image_recolor cannot retint without flattening the glyph too) and
 * re-points the widgets at the new buffers. Call after the accent changes. */
void gui_shell_refresh_quick_drawer_toggle_accent(void);
void gui_shell_update_quick_drawer_play_state(bool is_playing);
typedef struct {
    lv_obj_t * cover;
    lv_obj_t * title;
    lv_obj_t * play;
} gui_shell_mini_player_widgets_t;
/* Shared cover/title/play widget constructor used by the drawer and Home. */
void gui_shell_build_mini_player_widgets(lv_obj_t * cover_parent, lv_obj_t * title_parent,
                                         lv_obj_t * play_parent,
                                         gui_shell_mini_player_widgets_t * out);

void gui_shell_init(uint32_t screen_width, uint32_t screen_height);
/* The screen-construction half of gui_shell_init(), without the Bluetooth-
 * adjacent startup calls it also makes -- see its own comment. Used by
 * gui_reload.c's in-process UI reload. */
void gui_shell_build_screens(uint32_t screen_width, uint32_t screen_height);
/* Deletes every screen/top-layer object gui_shell.c owns (Home, DAC Home,
 * status bar, home indicator bar, quick drawer) -- see its own comment.
 * Used by gui_reload.c before calling gui_shell_build_screens() again. */
void gui_shell_teardown(void);
void gui_shell_refresh_static_assets(void);
void refresh_clock_label(void);
void refresh_battery_topbar(void);
void refresh_volume_topbar(int32_t percent);
void gui_shell_apply_topbar_settings(void);
void quick_drawer_mark_snapshot_dirty(void);
/* Re-lays the drawer's card and slider values after a font change. */
void gui_shell_refresh_drawer_font_geometry(void);
/* Repaints the drawer and status bar from the current theme slots. */
void gui_shell_refresh_theme_colors(void);
/* The drawer's control-row surface, shared with the volume popup. */
lv_style_t * gui_shell_drawer_row_style(void);
/* Live theme tint shared by drawer and Settings brightness glyphs. */
lv_style_t * gui_shell_slider_glyph_style(void);
/* Bluetooth icon when audio goes to Bluetooth, otherwise wired_src. */
const char * gui_shell_output_icon_src(const char * wired_src);
/* True when line out is enabled and the active (or requested) route is local wired output. */
bool gui_line_out_holds_volume(void);
/* Greys or restores a volume slider to match the line-out hold. A slider under a
 * finger is left alone unless end_press is set; then, when held, the press is
 * ended first so its normal release handler applies and saves the last value.
 * Only the route poll and the line-out toggle pass end_press, never a volume
 * write, so a release never lands in the middle of another write. True when the
 * greyed state changed. Not for event callbacks. */
bool gui_line_out_sync_volume_slider(lv_obj_t * slider, bool end_press);
/* Re-syncs the volume popup and the Quick Drawer slider after the hold changed. */
void gui_line_out_sync_sliders(void);
/* Status-bar icon path for name in the active icon set. */
const char * topbar_icon(const char * name);
/* Frees the drawer's cached full-screen frames; quick_drawer_mark_snapshot_dirty()
 * rebuilds them. Used before an emulator runs. */
void gui_shell_release_memory_for_external_session(void);
void gui_shell_refresh_quick_drawer_volume_visibility(void);
/* Reflows the existing Quick Drawer widgets to the current saved/plugin UI
 * customization. Safe before the drawer is built. */
void gui_shell_apply_customization(void);
void register_swipe_dead_zone(lv_obj_t * obj);
void unregister_swipe_dead_zone(lv_obj_t * obj);
/* For gui_reload.c's in-process UI reload -- see its own comment. Must run
 * before any screen's sliders are actually deleted. */
void reset_swipe_dead_zones(void);
bool gui_shell_quick_drawer_visible(void);
void open_quick_drawer(void);
void close_quick_drawer(void);

bool gui_shell_is_bt_audio_connected(void);
/* Copies the UI-thread Bluetooth codec snapshot populated by the existing
 * asynchronous status refresh; does not query BlueALSA or spawn a process. */
bool gui_shell_get_bt_audio_codec(char * out, size_t out_size);
bool gui_shell_get_bt_audio_device_mac(char * out, size_t out_size);
typedef struct {
    char mac[18];
    char name[64];
    bool connected;
} gui_shell_bt_output_device_t;
void gui_shell_request_bt_output_devices(void);
int gui_shell_get_bt_output_devices(gui_shell_bt_output_device_t * out, int capacity);
void gui_shell_notify_bt_audio_disconnected(void);
/* Cancels persisted-device auto-reconnect and suppresses it for the current
 * powered Bluetooth cycle. Manual connect/forget actions use this so an
 * automatic worker cannot race the user's explicit choice. */
void gui_shell_cancel_bt_reconnect(void);

void gui_shell_poll(void);
void refresh_quick_drawer_crossfade_icon(void);

/* Re-reads the quick drawer's expanded-row tiles (AirPlay/DLNA/Gapless/RC
 * and any plugin tiles) from their authoritative sources. Safe before the
 * drawer is built. Call after changing one of those settings from outside
 * the drawer, so its tile doesn't show a stale state next time it opens. */
void gui_shell_refresh_quick_drawer_expansion_toggles(void);
bool quick_drawer_sleep_timer_is_active(void);
void quick_drawer_sleep_timer_set_active(bool active);
int quick_drawer_sleep_timer_remaining_seconds(void);
void gui_shell_resume_connections(bool wifi_was_on, bool bt_was_on);

void gui_shell_suspend_connections(bool * wifi_was_on, bool * bt_was_on);

void gui_shell_update_topbar(bool screen_just_woke);

bool point_in_swipe_dead_zone(lv_point_t p);
void gui_shell_reset_drag_state(void);
/* Set the raw-touch guard after an external session reset. Held contacts stay
 * suppressed until their release; when no contact is held, the next tap works. */
void gui_shell_set_external_touch_held(bool held);
/* Narrow counterpart to gui_shell_reset_drag_state() above -- resets only
 * the interactive slide-swipe tracking state (player_swipe_* and
 * back_swipe_*) without touching quick-drawer or home-gesture state,
 * and does NOT call slide_transition_cancel().
 * Called by gui_navigation.c on compositor-failure recovery
 * (slide_transition_anim_x_cb()) before freeing the slide_transition_ctx_t.
 * Takes void* so this header does not need gui_navigation.h's type definition. */
void gui_shell_player_swipe_recover(void * ctx);
/* True from press-down until release whenever that press was eligible for
 * the live-tracking back-swipe (regardless of whether its own deadzone ever
 * confirmed a direction) -- screen_gesture_event_cb() must stand down its
 * own LV_DIR_RIGHT handling for the whole press when this is true, since
 * LVGL's native gesture recognition can win the race against this poll-
 * based deadzone check for the exact same direction on a fast swipe. */
bool gui_shell_back_swipe_owns_press(void);
void gui_shell_install_indev_hooks(lv_indev_t * indev);
/* Not just lv_indev_get_next(NULL) -- the host simulator also registers a
 * keyboard indev, so which one enumerates first isn't guaranteed. Shared by
 * every raw-touch-polling timer in this codebase -- see the .c definition's
 * own comment. */
lv_indev_t * find_pointer_indev(void);

bool gui_shell_has_background_work(void);
bool gui_shell_boot_prompt_blocked(void);
void gui_shell_cancel_background_work(void);


lv_obj_t * gui_shell_get_status_bar_band(void);
lv_obj_t * gui_shell_get_home_indicator_band(void);
/* Whether the global status bar is hidden for this screen by the Player / Lyrics policy. */
#if defined(BOARD_TEMPOTEC_V1)
bool gui_shell_player_topbar_hidden(lv_obj_t * screen);
#else
#define gui_shell_player_topbar_hidden(screen) \
    (current_settings.hide_player_topbar && \
     ((screen) == gui_player_get_screen() || (screen) == gui_lyrics_get_screen()))

#endif
void gui_shell_set_status_bar_screen_context(lv_obj_t * screen);
void gui_shell_set_home_indicator_visible(bool visible);

bool gui_shell_usb_dac_owns_output(void);
void poll_usb_dac_session(void);
void gui_shell_usb_dac_release(void);
bool gui_shell_bt_dac_owns_output(void);
bool gui_shell_bt_dac_receiving(void);
bool gui_shell_bt_dac_failed(void);
bool gui_shell_bt_dac_busy(void);
/* A phone is connected as the A2DP source, or audio is received or routed. Cached reads only. */
bool gui_shell_bt_dac_in_use(void);
bool gui_shell_bt_dac_profile_ready(void);
void gui_shell_bt_dac_release(void);
/* Leave Bluetooth DAC; restore_source also brings back the source profile (false when powering off). */
bool gui_shell_bt_dac_suspended(void);
void gui_shell_bt_dac_powered_off(void);
/* True once when the DAC stops being in use (phone gone, audio ended, apply finished). */
bool gui_shell_bt_dac_went_idle(void);
/* Back from a suspend or aborted power off that left Bluetooth powered: no power edge will come,
 * so restore now, once any post-resume Bluetooth restore has finished. */
void gui_shell_bt_dac_resumed(void);
bool gui_shell_bt_dac_shutdown(bool restore_source);
/* Turn Bluetooth DAC back on once Bluetooth has gone off and come back on. */
void gui_shell_bt_dac_remember(bool restore);
void gui_shell_bt_dac_finish_profiles(void);


bool gui_shell_bt_dac_profile_failed(void);
