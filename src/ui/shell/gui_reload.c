#include "../widgets/controls/gui_rating_popup.h"
/* Reload order: cancel drags, join artwork/search jobs, clear swipe dead zones and nav state before module teardowns delete screens/timers.
 * Drop the LVGL image cache and deinit plugins after screens are gone, then reset styles (skipping boot-only fallback font init) and reinit plugins before rebuilding screens so plugin rows populate.
 * Never re-runs boot-only audio, settings, library load, update_timer_cb, or Bluetooth startup side effects. */

#include "gui_reload.h"
#include "../settings/setup/gui_setup.h"

#include "lvgl/lvgl.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <unistd.h>

#include "../application/gui.h"
#include "../assets/assets.h"
#include "../appearance/gui_theme.h"
#include "gui_navigation.h"
#include "gui_shell.h"
#include "../player/screen/gui_player.h"
#include "../player/screen/gui_lyrics.h"
#include "../text/rendering/gui_text_input.h"
#include "../text/rendering/gui_text_view.h"
#include "../network/subsonic/gui_subsonic.h"
#include "../network/subsonic/gui_subsonic_menu.h"
#include "../library/browse/gui_library.h"
#include "../network/gui_network.h"
#include "../settings/gui_settings.h"
#include "../library/collections/gui_books.h"
#include "../library/browse/gui_file_manager.h"
#include "../plugins/emulators/gui_emulator_store.h"
#include "../plugins/emulators/gui_emulators.h"
#include "../plugins/apps/gui_apps.h"
#include "../player/screen/gui_queue.h"
#include "../plugins/gui_plugins.h"
#include "../../plugins/manager/plugin_manager.h"
#include "../plugins/manage/gui_plugin_manage.h"
#include "../plugins/manage/gui_plugin_store.h"
#include "../settings/setup/gui_setup_plugins.h"
#include "../settings/lock/gui_lock_screen.h"
#include "../appearance/gui_themes.h"
#include "../../network/store/plugins/plugin_store.h"
#include "../../core/system/logging/db_log.h"

/* The optional cover flow module: absent when src/ui/widgets/cover_flow is removed. */
extern void cover_flow_shutdown(void) __attribute__((weak));

/* Reload steps go to reload_diag.log (fsync per line) when debug logging is
 * on, so a crash mid-reload shows its last step. */
static void reload_diag(const char * step) {
    if (db_log_enabled()) reload_diag_log("%s", step);
}

static int32_t reload_display_width(void) {
    lv_display_t * display = lv_display_get_default();
    int32_t width = display ? lv_display_get_horizontal_resolution(display) : BOARD_SCREEN_WIDTH;
    return width > 0 ? width : BOARD_SCREEN_WIDTH;
}

static int32_t reload_display_height(void) {
    lv_display_t * display = lv_display_get_default();
    int32_t height = display ? lv_display_get_vertical_resolution(display) : BOARD_SCREEN_HEIGHT;
    return height > 0 ? height : BOARD_SCREEN_HEIGHT;
}

static void gui_soft_reload_with_artwork(bool preserve_artwork,
                                         const gui_nav_reload_state_t * restore_state) {
    gui_nav_reload_state_t settings_path;
    if (!restore_state && gui_navigation_capture_settings_path(&settings_path)) restore_state = &settings_path;
    reload_diag("gui_soft_reload: begin");
    assets_invalidate_path_cache(); /* the rebuilt screens resolve their assets afresh */
    int32_t screen_width = reload_display_width();
    int32_t screen_height = reload_display_height();

    reload_diag("gui_shell_reset_drag_state: before");
    gui_shell_reset_drag_state();
    reload_diag("gui_library_prepare_for_ui_reload: before");
    gui_library_prepare_for_ui_reload(preserve_artwork);
    reload_diag("reset_swipe_dead_zones: before");
    reset_swipe_dead_zones();
    reload_diag("gui_navigation_teardown: before");
    gui_navigation_teardown();
    gui_setup_teardown();

    reload_diag("gui_themes_teardown: before");
    gui_themes_teardown();
    reload_diag("gui_player_teardown: before");
    gui_player_teardown();
    reload_diag("gui_lyrics_teardown: before");
    gui_lyrics_teardown();
    reload_diag("gui_text_input_teardown: before");
    gui_text_input_teardown();
    gui_text_view_teardown();
    reload_diag("gui_subsonic_teardown: before");
    gui_subsonic_teardown();
    reload_diag("gui_library_teardown: before");
    gui_library_teardown();
    reload_diag("gui_network_teardown: before");
    gui_network_teardown();
    reload_diag("gui_settings_teardown: before");
    gui_settings_teardown();
    reload_diag("gui_plugin_manage_teardown: before");
    gui_plugin_manage_teardown();
    reload_diag("gui_plugin_store_teardown: before");
    gui_plugin_store_teardown();
    reload_diag("gui_lock_screen_teardown: before");
    gui_lock_screen_teardown();
    reload_diag("gui_file_manager_teardown: before");
    gui_file_manager_teardown();
    reload_diag("gui_books_teardown: before");
    gui_books_teardown();
    reload_diag("gui_emulators_teardown: before");
    gui_emulators_teardown();
    reload_diag("gui_emulator_store_teardown: before");
    gui_emulator_store_teardown();
    reload_diag("gui_apps_teardown: before");
    gui_apps_teardown();
    reload_diag("gui_queue_teardown: before");
    gui_queue_teardown();
    gui_rating_popup_teardown();
    if (cover_flow_shutdown) cover_flow_shutdown();
    reload_diag("gui_plugins_teardown: before");
    gui_plugins_teardown();
    reload_diag("gui_stream_media_teardown: before");
    gui_stream_media_teardown();
    reload_diag("gui_shell_teardown: before");
    gui_shell_teardown();

    reload_diag("lv_image_cache_drop: before");
    lv_image_cache_drop(NULL);

    reload_diag("plugin_manager_deinit: before");
    plugin_manager_deinit();
    reload_diag("plugin_manager_deinit: after");

    reload_diag("gui_theme_reload_styles: before");
    gui_theme_reload_styles();

    reload_diag("gui_themes_init: before");
    gui_themes_init();
    reload_diag("gui_themes_init: after");

    reload_diag("plugin_manager_init: before");
    plugin_manager_init();
    reload_diag("plugin_manager_init: after");

    reload_diag("gui_themes_apply_active: before");
    gui_themes_apply_active();
    reload_diag("gui_themes_apply_active: after");

    reload_diag("gui_player_init: before");
    gui_player_init((uint32_t) screen_width, (uint32_t) screen_height);
    reload_diag("gui_lyrics_init: before");
    gui_lyrics_init();
    reload_diag("gui_text_input_init: before");
    gui_text_input_init();
    gui_text_view_init();
    reload_diag("gui_stream_media_rebuild: before");
    gui_stream_media_rebuild();
    reload_diag("gui_subsonic_init: before");
    gui_subsonic_init();
    reload_diag("gui_library_init: before");
    gui_library_init();
    reload_diag("gui_network_init: before");
    gui_network_init();
    reload_diag("gui_settings_init: before");
    gui_settings_init();
    reload_diag("gui_plugin_manage_init: before");
    gui_plugin_manage_init();
    reload_diag("gui_plugin_store_init: before");
    gui_plugin_store_init();
    reload_diag("gui_emulator_store_init: before");
    gui_emulator_store_init();
    reload_diag("gui_lock_screen_init: before");
    gui_lock_screen_init();
    reload_diag("gui_books_init: before");
    gui_books_init();
    reload_diag("build_power_off_countdown_popup: before");
    build_power_off_countdown_popup();
    reload_diag("gui_queue_init: before");
    gui_queue_init();
    reload_diag("gui_plugins_init: before");
    gui_plugins_init();
    reload_diag("gui_shell_build_screens: before");
    gui_shell_build_screens((uint32_t) screen_width, (uint32_t) screen_height);
    /* Theme setters ran mid-rebuild and skipped these (see gui_plugins.c). */
    gui_shell_refresh_theme_colors();
    gui_player_update_backdrop_contrast();

    reload_diag("gui_navigation_init: before");
    gui_navigation_init();
    if (restore_state) (void)gui_navigation_restore_path(restore_state);
    gui_setup_show_if_needed();
    gui_setup_after_reload();
    reload_diag("gui_soft_reload: end");
}

void gui_soft_reload(void) {
    gui_soft_reload_with_artwork(false, NULL);
}

/* gui_reload_request()'s scheduling state -- see its own comment. */
static bool reload_scheduled = false;
static bool reload_in_progress = false;
static bool reload_preserve_artwork = false;
static bool reload_restore_plugin_manager = false;
static uint32_t last_reload_tick = 0;

/* How often the pending-reload timer rechecks gui_navigation_transition_in_
 * progress() while deferring -- NAV_ANIM_TIME_MS (gui_navigation.c) is on
 * the order of a couple hundred ms, so this converges in a handful of
 * ticks without meaningfully delaying the reload a user is waiting on. */
#define RELOAD_RETRY_PERIOD_MS 20
#define RELOAD_BUSY_RETRY_MS 250

/* Minimum gap between the end of one full reload and the start of the next.
 * Rejects (does not queue) runaway non-nested requests such as a plugin interval timer; nested calls are blocked by reload_in_progress. */
#define RELOAD_COOLDOWN_MS 250

static void reload_trigger_cb(lv_timer_t * timer) {
    if (gui_navigation_transition_in_progress()) return;
    /* Native store/setup workers can update plugin files while the UI is
     * being rebuilt. Defer both layout-only and full reloads until their
     * ownership ends; keep this timer and the coalesced request intact. */
    if (plugin_store_busy() || gui_setup_plugins_busy()) {
        lv_timer_set_period(timer, RELOAD_BUSY_RETRY_MS);
        return;
    }
    if (reload_preserve_artwork) {
        /* Layout changes replace only the Player tree. Leave navigation,
         * plugin Lua states, audio/DSP and every other screen alive. Keep
         * the latest request queued while Player owns an interaction or
         * an artwork worker; dropping it would leave the old layout shown. */
        reload_in_progress = true;
        bool rebuilt = gui_player_rebuild_layout((uint32_t) reload_display_width(),
                                                 (uint32_t) reload_display_height());
        reload_in_progress = false;
        if (!rebuilt) return;
        lv_timer_del(timer);
        reload_scheduled = false;
        reload_preserve_artwork = false;
        last_reload_tick = lv_tick_get();
        return;
    }
    if (gui_library_navigation_blocked() || gui_library_scan_active()) {
        /* A database scan can last minutes; polling it at the transition
         * cadence would waste UI-thread time throughout the scan. */
        lv_timer_set_period(timer, RELOAD_BUSY_RETRY_MS);
        return;
    }
    lv_timer_del(timer);
    reload_scheduled = false;
    /* Set before gui_soft_reload_with_artwork(): reload_scheduled is already cleared and last_reload_tick is stale,
     * so this flag blocks nested gui_reload_request() calls from plugin top-level code during plugin_manager_init(). */
    reload_in_progress = true;
    bool preserve_artwork = reload_preserve_artwork;
    reload_preserve_artwork = false;
    bool restore_plugin_manager = reload_restore_plugin_manager;
    reload_restore_plugin_manager = false;
    gui_nav_reload_state_t restore_state;
    if (restore_plugin_manager &&
        !gui_navigation_capture_plugin_manager_path(&restore_state)) {
        restore_plugin_manager = false;
    }
    gui_soft_reload_with_artwork(preserve_artwork,
                                 restore_plugin_manager ? &restore_state : NULL);
    reload_in_progress = false;
    last_reload_tick = lv_tick_get();
}

static bool gui_reload_schedule(bool preserve_artwork) {
    if (reload_in_progress) return false;
    if (reload_scheduled) {
        /* A full asset/theme reload takes precedence over layout-only reuse. */
        reload_preserve_artwork = reload_preserve_artwork && preserve_artwork;
        return true;
    } /* coalesce -- one pending/running reload covers any others requested meanwhile */
    if (!preserve_artwork && last_reload_tick != 0 &&
        lv_tick_elaps(last_reload_tick) < RELOAD_COOLDOWN_MS) {
        LV_LOG_WARN("gui_reload_request: ignored -- another reload finished under %dms ago "
                     "(a plugin calling plugin.reload_ui() unconditionally from its own top-level "
                     "code would look exactly like this, since that code re-runs on every reload)",
                     RELOAD_COOLDOWN_MS);
        return false;
    }
    if (!lv_timer_create(reload_trigger_cb, RELOAD_RETRY_PERIOD_MS, NULL)) return false;
    reload_preserve_artwork = preserve_artwork;
    reload_scheduled = true;
    return true;
}

bool gui_reload_in_progress(void) {
    return reload_in_progress;
}

bool gui_reload_pending(void) {
    return reload_scheduled || reload_in_progress;
}

void gui_reload_request(void) {
    (void)gui_reload_schedule(false);
}

bool gui_reload_request_preserving_plugin_manager_page(void) {
    if (!gui_reload_schedule(false)) return false;
    reload_restore_plugin_manager = true;
    return true;
}

void gui_player_layout_reload_request(void) {
    (void)gui_reload_schedule(true);
}

static bool theme_refresh_scheduled = false;

static void theme_refresh_cb(lv_timer_t * timer) {
    if (reload_in_progress || reload_scheduled) {
        lv_timer_del(timer);
        theme_refresh_scheduled = false;
        return;
    }
    if (gui_navigation_transition_in_progress()) return;
    lv_timer_del(timer);
    theme_refresh_scheduled = false;
    lv_image_cache_drop(NULL);
    gui_player_refresh_static_assets();
    gui_player_refresh_frosted_background();
    gui_shell_refresh_static_assets();
    /* Drop old bases before replacement. Each replacement registers one
     * fresh base; invalidating afterwards would immediately destroy those
     * three new full-screen buffers and allocate them a second time in the
     * async rebuild, creating avoidable peak memory pressure during rapid
     * theme switching. */
    gui_navigation_invalidate_theme_snapshots();
    gui_shell_refresh_home();
    gui_library_refresh_music_screen();
    gui_subsonic_menu_refresh();
    gui_stream_media_refresh();
    gui_network_refresh_wireless_screen();
    quick_drawer_mark_snapshot_dirty();
    player_transition_mark_dirty();
    lv_obj_invalidate(lv_screen_active());
    lv_obj_invalidate(lv_layer_top());
}

void gui_theme_refresh_request(void) {
    if (reload_in_progress || reload_scheduled || theme_refresh_scheduled) return;
    theme_refresh_scheduled = lv_timer_create(theme_refresh_cb, RELOAD_RETRY_PERIOD_MS, NULL) != NULL;
}
