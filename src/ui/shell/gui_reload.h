#pragma once

#include <stdbool.h>

/* In-process soft UI reload: tears down and rebuilds LVGL screens, styles,
 * image cache, and plugin Lua states so theme/icon changes take full effect
 * without restarting. Leaves audio playback and network/BT/D-Bus state intact. */

/* Safe to call from anywhere, including from inside a plugin's own Lua
 * callback -- this is what plugin.reload_ui() calls. Schedules
 * gui_soft_reload() to run from a one-shot LVGL timer on the next main-loop
 * pass, strictly after the triggering call has fully returned and control
 * is back in gui.c's lv_timer_handler() loop. */
void gui_reload_request(void);
/* True while a soft reload is tearing down and rebuilding the UI. */
bool gui_reload_in_progress(void);
/* True while a soft reload is queued or running. */
bool gui_reload_pending(void);

/* Explicit Plugin Manager refresh: rebuilds plugin UI, then restores its
 * supported native navigation path and scroll position from semantic IDs. */
bool gui_reload_request_preserving_plugin_manager_page(void);

/* Replace only Player widgets after the current callback returns. Preserve
 * navigation, other screens, plugin state and playback; keep a visible
 * Player's old frame until its replacement is ready. Latest layout wins.
 * A coalesced full asset/plugin reload still takes precedence. */
void gui_player_layout_reload_request(void);

/* Applies already-written theme assets/config after the caller returns.
 * Rebuilds Home and render caches only; screens, plugins, navigation,
 * playback, and connection-owning services remain alive. */
void gui_theme_refresh_request(void);
