#pragma once
#include <lvgl/lvgl.h>
#include <stdint.h>
#include <stdbool.h>

#define NAV_STACK_MAX 16
#define STATIC_SNAPSHOT_SCREEN_COUNT 9
#define GUI_NAV_RELOAD_PATH_MAX 4

typedef enum {
    GUI_NAV_PAGE_HOME,
    GUI_NAV_PAGE_MORE,
    GUI_NAV_PAGE_SETTINGS,
    GUI_NAV_PAGE_SETTINGS_SYSTEM,
    GUI_NAV_PAGE_PLUGIN_MANAGER,
    GUI_NAV_PAGE_SETTINGS_SOUND,
    GUI_NAV_PAGE_SETTINGS_PLAYBACK,
    GUI_NAV_PAGE_SETTINGS_DISPLAY,
    GUI_NAV_PAGE_SETTINGS_PERSONALIZE,
    GUI_NAV_PAGE_SETTINGS_ADVANCED_SOUND,
    GUI_NAV_PAGE_SETTINGS_BUTTONS,
    GUI_NAV_PAGE_SETTINGS_LYRICS,
    GUI_NAV_PAGE_SETTINGS_ABOUT,
    GUI_NAV_PAGE_COUNT,
} gui_nav_page_id_t;

/* Reload-safe navigation snapshot: semantic page IDs and scalar scroll state
 * only. It deliberately contains no LVGL object pointers. */
typedef struct {
    gui_nav_page_id_t pages[GUI_NAV_RELOAD_PATH_MAX];
    int depth;
    int32_t plugin_manager_scroll_y;
} gui_nav_reload_state_t;

typedef struct {
    lv_obj_t * overlay;
    lv_obj_t * img_from;
    lv_obj_t * img_to;
    lv_draw_buf_t * buf_from;
    lv_draw_buf_t * buf_to;
    bool buf_from_owned;
    bool buf_to_owned;
    bool fallback_bands_suppressed;
    bool home_indicator_was_hidden;
    int32_t to_offset;
    lv_obj_t * from_scr;
    lv_obj_t * to_scr;
    bool forward;
    bool commit;
    /* True for a vertical (Y-axis) slide -- e.g. swipe-up-to-Home. Set only
     * by begin_slide_transition_ex(); every existing horizontal caller goes
     * through begin_slide_transition(), which always leaves this false.
     * slide_transition_anim_x_cb() checks this to drive lv_obj_set_y()
     * instead of lv_obj_set_x(), and to skip the direct-framebuffer
     * compositor entirely for a vertical slide (that compositor's fast path
     * is horizontal-only; a vertical slide always uses the LVGL-overlay
     * fallback branch, same as any horizontal slide when the compositor is
     * unavailable). */
    bool vertical;
    /* EXPERIMENTAL (swipe-up-to-Home A/B test, see PROJECT_STATUS notes) --
     * true keeps img_to fixed at (0,0) for the whole gesture instead of
     * moving it with the offset, so the destination reads as already in
     * place, revealed as img_from slides away over it, rather than the two
     * panels sliding together. Only ever set true by home-swipe's own
     * begin_slide_transition_ex() call; every other caller leaves it false. */
    bool reveal;
} slide_transition_ctx_t;

/* UI-thread touch-down hint; only existing reachable cache payloads are paged. */
void gui_navigation_prefetch_targets(bool player, bool back, bool home,
                                     lv_draw_buf_t *drawer);

int gui_navigation_get_depth(void);
lv_obj_t * gui_navigation_get_screen_at(int index);
bool gui_navigation_is_top(lv_obj_t * screen);
/* True if screen is anywhere on the nav stack (covered screens included). */
bool gui_navigation_contains(lv_obj_t * screen);
void gui_navigation_remove_screen_instances(lv_obj_t ** screens, int count);
void gui_navigation_replace_home(lv_obj_t * old_screen, lv_obj_t * new_screen);
void gui_navigation_replace_static_screen(int snapshot_index, lv_obj_t * old_screen, lv_obj_t * new_screen);
/* Swaps a rebuilt non-static screen into navigation, loading it if the old one was showing. */
void gui_navigation_replace_screen(lv_obj_t * old_screen, lv_obj_t * new_screen);
/* Replace a rebuilt Player object in navigation state without resetting the
 * surrounding path. `old_screen` may already be deleted; it is compared only
 * by pointer identity. `was_active` tells navigation whether to hand the
 * visible screen back to the replacement after a temporary cover frame. */
void gui_navigation_replace_player_screen(lv_obj_t * old_screen, lv_obj_t * new_screen, bool was_active);
bool player_transition_cache_is_dirty(void);

void gui_navigation_init(void);
bool gui_navigation_capture_plugin_manager_path(gui_nav_reload_state_t * state);
bool gui_navigation_capture_settings_path(gui_nav_reload_state_t * state);
bool gui_navigation_restore_path(const gui_nav_reload_state_t * state);
/* Called by gui_reload.c's in-process UI reload before and after rebuilding screens. */
void gui_navigation_teardown(void);
bool gui_navigation_transition_in_progress(void);
void nav_push(lv_obj_t * scr);
/* Runs `open`, which prepares a screen and calls nav_push(), but returns that
 * screen instead of showing it, for a slide that follows the finger. NULL when
 * it pushed nothing. */
lv_obj_t * nav_capture_push(void (*open)(void));
/* Gives up the captured screen. Until then, or until it is pushed, it counts
 * as part of navigation. */
void nav_capture_drop(void);
/* On the captured screen after it was pushed from Home: Home is to its right. */
bool gui_navigation_on_home_side(void);
/* Stack-only counterpart to nav_push() above -- pushes onto the nav stack
 * without calling lv_screen_load()/sync_player_topbar_visibility()/
 * sync_home_indicator_visibility(). Used by callers that have their own
 * settle animation in flight and must not load the screen until the
 * animation's completion callback runs (e.g. gui_shell_gestures.c interactive
 * player-swipe commit path and slide_transition_done_cb()). */
void nav_push_stack_only(lv_obj_t * scr);
void nav_pop(void);
/* True while a click-driven back slide is animating (cleared on completion,
 * failure, cancel and teardown). */
bool gui_navigation_fixed_transition_running(void);
/* Post-release snap duration shared by the quick drawer and the swipe
 * gestures (gui_shell_gestures.c). Single definition on purpose. */
#define QUICK_DRAWER_ANIM_MS 140
#define QUICK_DRAWER_TRIGGER_ZONE BOARD_SCALE_PX(140) /* a swipe down opens it only from this close to the top edge */
/* Stack-only counterpart to nav_pop() -- decrements nav_depth (if > 1)
 * without loading any screen or touching topbar/home-indicator state. Used
 * by a caller with its own settle animation in flight (an interactive
 * back-swipe), matching nav_push_stack_only()'s own reasoning: the actual
 * lv_screen_load() must wait for slide_transition_done_cb(). */
void nav_pop_stack_only(void);
/* Pop and load the previous screen without a transition. Reserved for a
 * transient interstitial whose caller must immediately start navigation. */
void nav_pop_immediate(void);
void nav_remove_stack_slot(int index);
void nav_reset_to_home(void);
/* Stack-only counterpart to nav_reset_to_home() -- collapses nav_stack back
 * to Home without loading any screen, for the same reason nav_pop_stack_only()
 * exists (an interactive swipe-up-to-Home settle animation in flight). */
void nav_reset_to_home_stack_only(void);
void generic_back_cb(lv_event_t * e);
void enable_gesture_bubble_recursive(lv_obj_t * obj);
void finalize_screen_navigation(lv_obj_t * scr);

slide_transition_ctx_t * begin_slide_transition(lv_obj_t * to_scr, bool forward);
/* Full form -- vertical=true for a Y-axis slide (e.g. swipe-up-to-Home).
 * begin_slide_transition() is a thin wrapper calling this with
 * vertical=false, reveal=false; every existing horizontal caller is
 * unaffected. For a vertical slide, `forward` still selects which side the
 * destination starts from (true = from the bottom, matching an upward
 * swipe), matching `forward`'s existing horizontal meaning (true =
 * destination starts from the right). reveal=true keeps the destination
 * image fixed in place instead of moving it with the offset -- see
 * slide_transition_ctx_t's own `reveal` field comment. */
slide_transition_ctx_t * begin_slide_transition_ex(lv_obj_t * to_scr, bool forward, bool vertical, bool reveal);
void slide_transition_anim_x_cb(void * var, int32_t v);
void slide_transition_done_cb(lv_anim_t * a);
void slide_transition_cancel(slide_transition_ctx_t ** pctx);
void player_transition_cache_async_cb(void * unused);
void player_transition_mark_dirty(void);
void gui_navigation_invalidate_font_snapshots(void);
void gui_navigation_invalidate_theme_snapshots(void);
/* Swipe-up-to-Home toggled: frees/rebuilds only Home's permanent frame. */
void gui_navigation_refresh_home_snapshot(void);
/* True when a full-screen background capture will not land on a frame, an
 * animation, a compositor or a finger; waived in part after a long wait. */
bool gui_navigation_capture_idle(uint32_t waited_ms);
/* The back-target snapshot also waits for this to report false (library workers
 * still landing results), so it does not cut into a page that is still opening. */
void gui_navigation_set_background_busy_cb(bool (*cb)(void));
/* Frees all cached transition snapshots; see gui_release_memory_for_external_session().
 * gui_navigation_invalidate_theme_snapshots() schedules their rebuild. */
void gui_navigation_release_snapshots(void);

void full_redraw_async_cb(void * unused);

/* UI-thread notification after a covered screen receives worker results. */
void gui_navigation_invalidate_back_snapshot(lv_obj_t * screen);

/* Resume pending sliced captures on wake; pause them while the screen is off. */
void gui_navigation_poll_snapshot_rebuild(void);
