/* The slide between two screens, for taps and for gestures that follow the finger. */
#include "gui_navigation_internal.h"
#include "../player/screen/gui_player.h"
#include "gui_shell.h"
#include "../settings/lock/gui_lock_screen.h"
#include "../widgets/builders/screen_builders.h"
#include "../../hardware/device/device_config.h"
#include "../effects/transition_compositor.h"
#include "../diagnostics/ui_frame_trace.h"
#include "../../core/system/logging/db_log.h"
#include <string.h>

/* Slide transitions use pre-rendered RGB565 bitmaps rather than animating
 * the live widget trees. Two static snapshots (one per screen) are blitted
 * per frame instead of re-rendering both widget trees, then the real target
 * screen is made active once the slide finishes. */

/* Forward navigation slides the current screen out to the left as the new
 * one slides in from the right (matching a left-swipe gesture); back
 * navigation is the mirror of that. */
#define NAV_ANIM_TIME_MS 120 /* Short settle; input feedback precedes movement. */
/* Back-arrow (click) pops: a longer, gentler glide than the old 120 ms
 * ease-out, which jumped ~30% of the width on its first frame. Scaled by
 * gui_anim_ms() like every other animation. */
#define NAV_BACK_ANIM_MS 240
/* Fixed navigation snapshots are prepared synchronously while LVGL's tick is
 * frozen. Start their animation from a one-shot timer so lv_anim_start() gets
 * a fresh loop-top tick instead of charging snapshot time to the animation. */
static lv_timer_t * fixed_transition_start_timer;

/* Where a finished slide ends. A screen that opened over it, such as the lock
 * screen, stays. */
static lv_obj_t * slide_final_screen(const slide_transition_ctx_t * ctx) {
    lv_obj_t * active = lv_screen_active();
    if (active != ctx->from_scr) return active;
    return ctx->commit ? ctx->to_scr : ctx->from_scr;
}

void slide_transition_anim_x_cb(void * var, int32_t v) {
    slide_transition_ctx_t * ctx = (slide_transition_ctx_t *) var;
    /* local/notes/performance/TRANSITION_PERFORMANCE_PLAN.md Phase 3 -- when begin_slide_transition()
     * below handed this transition off to the direct-framebuffer compositor,
     * img_from/img_to are never drawn at all (LVGL invalidation is disabled
     * for the whole session), so driving them with lv_obj_set_x() here would
     * be pure wasted work: skip straight to compositing this frame instead.
     * Every caller of this function (screen_transition_slide_ex()'s own
     * lv_anim_t, poll_quick_drawer_drag()'s per-tick interactive drag, and
     * its release settle animation) goes through this one shared path, so
     * all three get compositor support with no changes of their own. */
    if (transition_compositor_is_active()) {
        if (!transition_compositor_frame(v)) {
            /* Hard presentation failure. transition_compositor_frame()
             * already restored normal fbdev/LVGL ownership. Recover to a
             * deterministic logical screen: a fixed transition or a
             * released/committed gesture keeps its destination (the nav
             * stack has already been updated); an in-progress or cancelled
             * gesture returns to the source (and has made no stack change).
             * The deferred invalidation avoids a re-entrant lv_refr_now()
             * from inside an animation/timer callback. */
            lv_anim_delete(ctx, slide_transition_anim_x_cb); /* safe no-op if ctx isn't driven by a real lv_anim_t (the raw per-tick interactive-drag path isn't) */
            lv_obj_t * recovery_scr = slide_final_screen(ctx);
            lv_screen_load(recovery_scr);
            sync_player_topbar_visibility(recovery_scr);
            nav_sync_home_indicator(recovery_scr);
            lv_async_call(full_redraw_async_cb, NULL);
            if (ctx->overlay) lv_obj_delete(ctx->overlay);
            if (ctx->buf_from_owned) lv_draw_buf_destroy(ctx->buf_from);
            if (ctx->buf_to_owned) lv_draw_buf_destroy(ctx->buf_to);
            /* Resets gui_shell_gestures.c's REAL interactive-swipe state, not a
             * same-named local copy -- see gui_shell_player_swipe_recover()'s
             * own comment (gui_shell.h) for the real use-after-free this
             * fixes. Must run before the free below, while ctx is still a
             * valid pointer to compare against. */
            gui_shell_player_swipe_recover(ctx);
            gui_lock_screen_swipe_recover(ctx);
            if (fixed_back_ctx == ctx) fixed_back_ctx = NULL;
            lv_free(ctx);
            slide_transition_active = false;
        }
        return;
    }
    if (ctx->vertical) {
        lv_obj_set_y(ctx->img_from, v);
        if (!ctx->reveal) lv_obj_set_y(ctx->img_to, v + ctx->to_offset);
    } else {
        lv_obj_set_x(ctx->img_from, v);
        if (!ctx->reveal) lv_obj_set_x(ctx->img_to, v + ctx->to_offset);
    }
}

void slide_transition_done_cb(lv_anim_t * a) {
    slide_transition_ctx_t * ctx = (slide_transition_ctx_t *) lv_anim_get_user_data(a);
    lv_obj_t * final_scr = slide_final_screen(ctx);
    lv_screen_load(final_scr);
    /* The fallback owns flattened full-screen images, including both
     * persistent bands, so their live layer objects stay hidden throughout
     * the slide. Restore the status bar for the screen actually selected
     * and restore the screen-independent home-indicator setting now. */
    sync_player_topbar_visibility(final_scr);
    lv_obj_t * hb_sup = gui_shell_get_home_indicator_band();
    if (ctx->fallback_bands_suppressed && hb_sup) {
        if (ctx->home_indicator_was_hidden)
            lv_obj_add_flag(hb_sup, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_remove_flag(hb_sup, LV_OBJ_FLAG_HIDDEN);
    }
    nav_sync_home_indicator(final_scr);
    if (ctx->overlay) lv_obj_delete(ctx->overlay); /* deletes img_from/img_to too -- NULL when this transition was handed to the compositor instead (see begin_slide_transition()'s own comment on why the overlay is skipped entirely there, not just left undrawn) */
    if (ctx->buf_from_owned) lv_draw_buf_destroy(ctx->buf_from);
    if (ctx->buf_to_owned) lv_draw_buf_destroy(ctx->buf_to);
    transition_compositor_end(); /* no-op if the compositor was never activated for this transition */
    if (fixed_back_ctx == ctx) fixed_back_ctx = NULL;
    lv_free(ctx);
    slide_transition_active = false;
    /* A back-navigation just retargeted the slot at the screen now behind the
     * top. Its frame is rendered by the back-target timer, which waits for an
     * idle pass: capturing here would share the pass with the final render. */
    if (back_target_cache_dirty && back_target_cache_screen && !back_target_cache_buf)
        back_target_cache_schedule();
}

void slide_transition_cancel(slide_transition_ctx_t ** pctx) {
    if (!pctx || !*pctx) {
        if (transition_compositor_is_active()) {
            transition_compositor_end();
        }
        slide_transition_active = false;
        return;
    }
    slide_transition_ctx_t * ctx = *pctx;
    *pctx = NULL;
    if (fixed_back_ctx == ctx) fixed_back_ctx = NULL;

    if (fixed_transition_start_ctx == ctx) {
        fixed_transition_start_ctx = NULL;
        if (fixed_transition_start_timer) {
            lv_timer_delete(fixed_transition_start_timer);
            fixed_transition_start_timer = NULL;
        }
    }

    /* Delete any pending or in-flight animation for this context to prevent use-after-free */
    lv_anim_delete(ctx, slide_transition_anim_x_cb);

    /* Restore the source screen and topbar */
    lv_obj_t * recovery_scr = ctx->from_scr;
    if (recovery_scr) {
        lv_screen_load(recovery_scr);
        sync_player_topbar_visibility(recovery_scr);
        nav_sync_home_indicator(recovery_scr);
    }

    /* Restore home indicator band visibility */
    lv_obj_t * hb_sup = gui_shell_get_home_indicator_band();
    if (ctx->fallback_bands_suppressed && hb_sup) {
        if (ctx->home_indicator_was_hidden)
            lv_obj_add_flag(hb_sup, LV_OBJ_FLAG_HIDDEN);
        else
            lv_obj_remove_flag(hb_sup, LV_OBJ_FLAG_HIDDEN);
    }

    /* Delete overlay and destroy buffers */
    ui_delete(&ctx->overlay);
    if (ctx->buf_from_owned && ctx->buf_from) {
        lv_draw_buf_destroy(ctx->buf_from);
        ctx->buf_from = NULL;
        ctx->buf_from_owned = false;
    }
    if (ctx->buf_to_owned && ctx->buf_to) {
        lv_draw_buf_destroy(ctx->buf_to);
        ctx->buf_to = NULL;
        ctx->buf_to_owned = false;
    }

    transition_compositor_end();
    lv_free(ctx);
    slide_transition_active = false;
}

/* The ready-made frame for to_scr, if one is cached. *source names it in traces. */
static lv_draw_buf_t * cached_transition_base(lv_obj_t * to_scr, unsigned * source) {
    UI_TRACE_SPAN_BEGIN(perf_lookup);
    lv_draw_buf_t * base = nav_get_static_snapshot(to_scr);
    UI_TRACE_SPAN_END(UI_TRACE_SPAN_STATIC_LOOKUP, perf_lookup);
    if (base) {
        *source = 1;
    } else if (to_scr == gui_player_get_screen() && player_transition_cache_buf) {
        base = player_transition_cache_buf;
        *source = 2;
    } else if (to_scr == back_target_cache_screen && back_target_cache_buf) {
        base = back_target_cache_buf;
        *source = 4;
    }
    return base;
}

/* The complete incoming frame: screen content plus persistent bars. A cached
 * base is copied, because the cache can be rebuilt during the slide. */
static lv_draw_buf_t * capture_incoming_frame(lv_obj_t * to_scr, unsigned * cache_source) {
    lv_draw_buf_t * cached_base = cached_transition_base(to_scr, cache_source);
#ifdef UI_PERF_TRACE
    DB_LOG("MEM", "transition to-frame source=%s",
           !cached_base ? "fresh-render" : to_scr == gui_player_get_screen() ? "player-cache" :
           to_scr == back_target_cache_screen ? "back-target" : "home-cache");
#endif
    if (!cached_base) return nav_build_flattened_frame(to_scr);
    UI_TRACE_SPAN_BEGIN(perf_dup);
    lv_draw_buf_t * frame = lv_draw_buf_dup(cached_base);
    UI_TRACE_SPAN_END(UI_TRACE_SPAN_TARGET_DUP, perf_dup);
    if (frame) nav_blend_persistent_bars(frame, to_scr);
    return frame;
}

#if LV_USE_LINUX_FBDEV
/* A copy of the framebuffer page on screen now; NULL when the driver has none to offer. */
static lv_draw_buf_t * capture_scanout_page(lv_display_t * disp) {
    if (lv_display_get_rotation(disp) != LV_DISPLAY_ROTATION_0) return NULL;
    const void * page = lv_linux_fbdev_get_active_page(disp);
    uint32_t stride = lv_linux_fbdev_get_stride(disp);
    if (!page || stride == 0) return NULL;
    uint32_t height = (uint32_t) lv_display_get_vertical_resolution(disp);
    lv_draw_buf_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.header.magic = LV_IMAGE_HEADER_MAGIC;
    desc.header.cf = LV_COLOR_FORMAT_RGB565;
    desc.header.w = (uint32_t) lv_display_get_horizontal_resolution(disp);
    desc.header.h = height;
    desc.header.stride = stride;
    desc.data = (uint8_t *) page; /* only read, by the copy below */
    desc.data_size = stride * height;
    return lv_draw_buf_dup(&desc);
}
#endif

/* A copy of what is on screen now. */
static lv_draw_buf_t * capture_outgoing_frame(lv_display_t * disp, lv_obj_t * from_scr) {
#if LV_USE_LINUX_FBDEV
    lv_draw_buf_t * page = capture_scanout_page(disp);
    if (page) return page;
#endif
    lv_draw_buf_t * active_buf = lv_display_get_buf_active(disp);
    return active_buf ? lv_draw_buf_dup(active_buf) : lv_snapshot_take(from_scr, LV_COLOR_FORMAT_RGB565);
}

/* Fallback without the compositor: two LVGL images slide on the top layer. */
static void build_transition_overlay(slide_transition_ctx_t * ctx) {
    /* The frames already contain the persistent bands: hide the live ones so
     * they are not drawn twice. */
    ctx->fallback_bands_suppressed = true;
    lv_obj_t * home_band = gui_shell_get_home_indicator_band();
    lv_obj_t * status_band = gui_shell_get_status_bar_band();
    if (home_band) {
        ctx->home_indicator_was_hidden = lv_obj_has_flag(home_band, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(home_band, LV_OBJ_FLAG_HIDDEN);
    }
    if (status_band) lv_obj_add_flag(status_band, LV_OBJ_FLAG_HIDDEN);

    ctx->overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(ctx->overlay);
    lv_obj_set_size(ctx->overlay, lv_pct(100), lv_pct(100));
    lv_obj_set_pos(ctx->overlay, 0, 0);
    lv_obj_clear_flag(ctx->overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ctx->overlay, LV_OBJ_FLAG_CLICKABLE); /* swallow touches while the slide is in flight */
    lv_obj_move_to_index(ctx->overlay, 0); /* below popups such as the volume one */

    ctx->img_from = lv_image_create(ctx->overlay);
    lv_image_set_src(ctx->img_from, ctx->buf_from);
    lv_obj_set_pos(ctx->img_from, 0, 0);

    /* In a reveal the destination stays put and is uncovered, so the outgoing
     * image has to be on top. */
    ctx->img_to = lv_image_create(ctx->overlay);
    lv_image_set_src(ctx->img_to, ctx->buf_to);
    lv_obj_set_pos(ctx->img_to, ctx->reveal || ctx->vertical ? 0 : ctx->to_offset,
                                ctx->reveal || !ctx->vertical ? 0 : ctx->to_offset);
    if (ctx->reveal) lv_obj_move_foreground(ctx->img_from);
}

slide_transition_ctx_t * begin_slide_transition(lv_obj_t * to_scr, bool forward) {
    return begin_slide_transition_ex(to_scr, forward, false, false);
}

/* Captures both screens and hands them to the compositor, or to LVGL images
 * when it declines. The caller animates the result. NULL when to_scr is
 * already active, a slide is running or memory ran out: load the screen
 * directly, or drop the gesture. ctx->commit starts true; only a cancelled
 * drag clears it. Both frames are owned copies, never aliases of the
 * framebuffer or a cache, which keep changing during the slide. */
slide_transition_ctx_t * begin_slide_transition_ex(lv_obj_t * to_scr, bool forward, bool vertical, bool reveal) {
#ifdef UI_PERF_TRACE
    uint64_t perf_begin_us = ui_perf_now_us();
    uint64_t perf_drain_done_us;
    uint64_t perf_to_done_us;
    uint64_t perf_from_done_us;
#endif
    lv_obj_t * from_scr = lv_screen_active();
    if (from_scr == to_scr || slide_transition_active) return NULL;

    lv_display_t * disp = lv_display_get_default();
    /* Draw what other timers already queued. Left for later, it would land on
     * the framebuffer while the compositor is writing to it. */
#ifdef UI_PERF_TRACE
    ui_frame_trace_event(UI_FRAME_TRACE_EVENT_DRAIN_BEGIN, 0, 0);
#endif
    lv_refr_now(disp);
#ifdef UI_PERF_TRACE
    perf_drain_done_us = ui_perf_now_us();
    ui_frame_trace_event(UI_FRAME_TRACE_EVENT_DRAIN_END, 0,
                         (uint32_t) (perf_drain_done_us - perf_begin_us));
    ui_frame_trace_event(UI_FRAME_TRACE_EVENT_PREPARE_BEGIN, 0, 0);
#endif

    slide_transition_ctx_t * ctx = lv_malloc(sizeof(*ctx));
    if (!ctx) {
#ifdef UI_PERF_TRACE
        ui_frame_trace_event(UI_FRAME_TRACE_EVENT_PREPARE_END, 0, 0);
#endif
        return NULL;
    }
    /* Preparing the incoming frame restyles the shared bars; that must not
     * reach the screen before it is copied. Only for the captures: the
     * overlay fallback needs invalidation to draw at all. */
    lv_display_enable_invalidation(disp, false);
    ctx->commit = true;
    ctx->buf_from_owned = true;
    ctx->buf_to_owned = true;
    ctx->fallback_bands_suppressed = false;
    ctx->home_indicator_was_hidden = true;

    unsigned cache_source = 0;
    lv_draw_buf_t * buf_to = capture_incoming_frame(to_scr, &cache_source);
#ifdef UI_PERF_TRACE
    perf_to_done_us = ui_perf_now_us();
    ui_frame_trace_event(UI_FRAME_TRACE_EVENT_CACHE,
                         cache_source,
                         (uint32_t) (perf_to_done_us - perf_drain_done_us));
#endif
    lv_draw_buf_t * buf_from = capture_outgoing_frame(disp, from_scr);
#ifdef UI_PERF_TRACE
    perf_from_done_us = ui_perf_now_us();
    ui_frame_trace_event(UI_FRAME_TRACE_EVENT_CACHE, 3,
                         (uint32_t) (perf_from_done_us - perf_to_done_us));
#endif
    lv_display_enable_invalidation(disp, true);
    if (!buf_from || !buf_to) {
        if (buf_from) lv_draw_buf_destroy(buf_from);
        if (buf_to) lv_draw_buf_destroy(buf_to);
        lv_free(ctx);
#ifdef UI_PERF_TRACE
        ui_frame_trace_event(UI_FRAME_TRACE_EVENT_PREPARE_END, 0, 0);
#endif
        return NULL;
    }

    int32_t extent = vertical ? lv_display_get_vertical_resolution(disp)
                              : lv_display_get_horizontal_resolution(disp);
    ctx->buf_from = buf_from;
    ctx->buf_to = buf_to;
    ctx->from_scr = from_scr;
    ctx->to_scr = to_scr;
    ctx->to_offset = forward ? extent : -extent;
    ctx->vertical = vertical;
    ctx->reveal = reveal;

    slide_transition_active = true;

    /* Ask the compositor before creating any overlay object: their first draw
     * would flash under it. */
    if (transition_compositor_begin_ex(buf_from, buf_to, ctx->to_offset, vertical, reveal)) {
        ctx->overlay = NULL;
        ctx->img_from = NULL;
        ctx->img_to = NULL;
    } else {
        build_transition_overlay(ctx);
    }
#ifdef UI_PERF_TRACE
    uint64_t perf_end_us = ui_perf_now_us();
    ui_frame_trace_event(UI_FRAME_TRACE_EVENT_PREPARE_END,
                         transition_compositor_is_active() ? 2u : 1u,
                         (uint32_t) (perf_end_us - perf_drain_done_us));
#endif
    return ctx;
}

static void fixed_transition_start_animation(slide_transition_ctx_t *ctx);
static void fixed_transition_start_timer_cb(lv_timer_t * timer);

static void fixed_transition_schedule_start(slide_transition_ctx_t *ctx) {
    fixed_transition_start_ctx = ctx;
    fixed_transition_start_timer = lv_timer_create(fixed_transition_start_timer_cb, 1, ctx);
    if (fixed_transition_start_timer) {
        lv_timer_set_repeat_count(fixed_transition_start_timer, 1);
    } else {
        fixed_transition_start_ctx = NULL;
        fixed_transition_start_animation(ctx);
    }
}

static void fixed_transition_start_timer_cb(lv_timer_t * timer) {
    slide_transition_ctx_t *ctx = lv_timer_get_user_data(timer);
    /* Clear before starting: lv_anim_start() applies frame zero immediately,
     * and its callback can complete/finalize the transition on failure. */
    if (fixed_transition_start_timer == timer) fixed_transition_start_timer = NULL;
    if (fixed_transition_start_ctx == ctx) fixed_transition_start_ctx = NULL;
    fixed_transition_start_animation(ctx);
}

static void fixed_transition_start_animation(slide_transition_ctx_t *ctx) {
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, ctx);
    lv_anim_set_user_data(&a, ctx);
    lv_anim_set_values(&a, 0, -ctx->to_offset);
    /* Reveal-style horizontal back pop (not the Player's two-panel dismiss):
     * soft decelerating curve over NAV_BACK_ANIM_MS, with frame 0 NOT applied inside lv_anim_start().
     * Frame 0 is the unmoved screen, and presenting it there cost a full
     * compositor frame while the animation clock was already running, so the
     * first visible step skipped ahead (stall-then-jump). Leaving it to the
     * animation timer's next pass mirrors the swipe-back's
     * back_swipe_just_confirmed deferral. */
    bool back_pop = !ctx->vertical && ctx->to_offset < 0 && ctx->reveal;
    if (back_pop) {
        lv_anim_set_duration(&a, gui_anim_ms(NAV_BACK_ANIM_MS));
        lv_anim_set_early_apply(&a, false);
        /* cubic-bezier(0.2, 0, 0, 1): decelerating, but with a gentle start. */
        lv_anim_set_path_cb(&a, lv_anim_path_custom_bezier3);
        lv_anim_set_bezier3_param(&a, 205, 0, 0, 1024);
    } else {
        lv_anim_set_duration(&a, gui_anim_ms(NAV_ANIM_TIME_MS));
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    }
    lv_anim_set_exec_cb(&a, slide_transition_anim_x_cb);
    lv_anim_set_completed_cb(&a, slide_transition_done_cb);
    if (!lv_anim_start(&a)) {
        /* No animation callback ran, so reuse the normal completed cleanup
         * after ending compositor ownership. Fixed navigation is committed. */
        transition_compositor_end();
        lv_anim_t failed_anim;
        lv_anim_init(&failed_anim);
        lv_anim_set_user_data(&failed_anim, ctx);
        slide_transition_done_cb(&failed_anim);
        lv_async_call(full_redraw_async_cb, NULL);
    }
}

void screen_transition_slide_ex(lv_obj_t * to_scr, bool forward, bool vertical, bool reveal) {
    /* Animation Speed Off: cut straight to the screen, no snapshots. */
    slide_transition_ctx_t * ctx = gui_anims_off() ? NULL : begin_slide_transition_ex(to_scr, forward, vertical, reveal);
    if (!ctx) {
        lv_screen_load(to_scr);
        sync_player_topbar_visibility(to_scr);
        nav_sync_home_indicator(to_scr);
        return;
    }

    fixed_back_ctx = ctx;
    fixed_transition_schedule_start(ctx);
}
