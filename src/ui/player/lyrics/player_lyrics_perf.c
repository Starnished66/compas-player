/* Frame times of the lyrics opening and closing, for builds with UI_PERF_TRACE. */
#include "player_lyrics_perf.h"
#include <string.h>
#include "../../../core/system/runtime/board_config.h"
#include "../layout/player_layout_internal.h"
#include "../../diagnostics/ui_frame_trace.h"

#ifdef UI_PERF_TRACE

static lv_display_t * player_lyrics_perf_registered_display;

static void perf_refresh_started(uint64_t now_us) {
    if (player_lyrics_perf_stats.last_refresh_start_us) {
        uint64_t gap_us = now_us - player_lyrics_perf_stats.last_refresh_start_us;
        if (gap_us > player_lyrics_perf_stats.max_gap_us)
            player_lyrics_perf_stats.max_gap_us = gap_us;
    }
    player_lyrics_perf_stats.last_refresh_start_us = now_us;
    player_lyrics_perf_stats.refresh_start_us = now_us;
    player_lyrics_perf_stats.refresh_started = true;
    player_lyrics_perf_stats.refresh_had_presentation = false;
    player_lyrics_perf_stats.active_frame = false;
}

static void perf_render_started(uint64_t now_us) {
    player_lyrics_perf_stats.render_start_us = now_us;
    player_lyrics_perf_stats.render_started = true;
    if (player_lyrics_perf_stats.frame_record_count < PLAYER_LYRICS_PERF_FRAME_CAPACITY) {
        player_lyrics_perf_stats.active_frame_index =
            (player_lyrics_perf_stats.frame_record_head + player_lyrics_perf_stats.frame_record_count) %
            PLAYER_LYRICS_PERF_FRAME_CAPACITY;
        player_lyrics_perf_stats.frame_record_count++;
    } else {
        player_lyrics_perf_stats.active_frame_index = player_lyrics_perf_stats.frame_record_head;
        player_lyrics_perf_stats.frame_record_head =
            (player_lyrics_perf_stats.frame_record_head + 1U) % PLAYER_LYRICS_PERF_FRAME_CAPACITY;
        player_lyrics_perf_stats.dropped_frame_records++;
    }
    player_lyrics_perf_stats.total_frame_records++;
    player_lyrics_perf_stats.active_frame = true;
    player_lyrics_perf_frame_t * frame =
        &player_lyrics_perf_stats.frames[player_lyrics_perf_stats.active_frame_index];
    memset(frame, 0, sizeof(*frame));
    frame->sequence = player_lyrics_perf_stats.total_frame_records;
    frame->refresh_start_us = player_lyrics_perf_stats.refresh_start_us;
    frame->render_start_us = now_us;
    if (player_inline_view.cover_card_obj) {
        frame->cover_width = lv_obj_get_width(player_inline_view.cover_card_obj);
        frame->cover_height = lv_obj_get_height(player_inline_view.cover_card_obj);
    }
}

static void perf_render_done(uint64_t now_us) {
    if (player_lyrics_perf_stats.render_started) {
        uint64_t render_us = now_us - player_lyrics_perf_stats.render_start_us;
        player_lyrics_perf_stats.render_total_us += render_us;
        if (render_us > player_lyrics_perf_stats.render_max_us)
            player_lyrics_perf_stats.render_max_us = render_us;
        player_lyrics_perf_stats.render_count++;
        player_lyrics_perf_stats.render_started = false;
    }
    if (player_lyrics_perf_stats.active_frame) {
        player_lyrics_perf_stats.frames[player_lyrics_perf_stats.active_frame_index].render_ready_us = now_us;
    }
}

static void perf_flush_done(uint64_t now_us) {
    if (player_lyrics_perf_stats.active_frame) {
        player_lyrics_perf_frame_t * frame =
            &player_lyrics_perf_stats.frames[player_lyrics_perf_stats.active_frame_index];
        frame->last_flush_finish_us = now_us;
        frame->last_flush_us = frame->last_flush_start_us && now_us >= frame->last_flush_start_us
            ? now_us - frame->last_flush_start_us : 0;
        frame->flush_total_us += frame->last_flush_us;
        frame->flush_count++;
        if (frame->flush_is_last) frame->present_finish_us = now_us;
        if (frame->flush_is_last) player_lyrics_perf_stats.refresh_had_presentation = true;
    }
}

static void perf_refresh_done(uint64_t now_us) {
    if (player_lyrics_perf_stats.refresh_started) {
        uint64_t refresh_us = now_us - player_lyrics_perf_stats.refresh_start_us;
        player_lyrics_perf_stats.refresh_total_us += refresh_us;
        if (refresh_us > player_lyrics_perf_stats.refresh_max_us)
            player_lyrics_perf_stats.refresh_max_us = refresh_us;
        player_lyrics_perf_stats.refresh_count++;
        player_lyrics_perf_stats.refresh_started = false;
    }
    if (player_lyrics_perf_stats.active_frame) {
        player_lyrics_perf_frame_t * frame =
            &player_lyrics_perf_stats.frames[player_lyrics_perf_stats.active_frame_index];
        frame->refresh_ready_us = now_us;
        if (frame->present_finish_us) {
            player_lyrics_perf_stats.presentation_count++;
            if (player_lyrics_perf_stats.last_present_finish_us &&
                frame->present_finish_us >= player_lyrics_perf_stats.last_present_finish_us) {
                frame->present_gap_us = frame->present_finish_us -
                                        player_lyrics_perf_stats.last_present_finish_us;
            }
            player_lyrics_perf_stats.last_present_finish_us = frame->present_finish_us;
        }
        player_lyrics_perf_stats.active_frame = false;
    }
    if (player_lyrics_perf_stats.finish_pending) {
        if (player_lyrics_perf_stats.refresh_had_presentation) {
            player_lyrics_perf_log_summary(true, "settled_frame");
        } else if (++player_lyrics_perf_stats.finish_refreshes_without_present >= 2U) {
            player_lyrics_perf_log_summary(false, "no_final_flush");
        }
    }
}

static void player_lyrics_perf_display_event_cb(lv_event_t * e) {
    if (!player_lyrics_perf_trace_active) return;

    uint64_t now_us = ui_perf_now_us();
    switch (lv_event_get_code(e)) {
        case LV_EVENT_REFR_START:
            perf_refresh_started(now_us);
            break;
        case LV_EVENT_RENDER_START:
            perf_render_started(now_us);
            break;
        case LV_EVENT_RENDER_READY:
            perf_render_done(now_us);
            break;
        case LV_EVENT_FLUSH_START:
            if (player_lyrics_perf_stats.active_frame) {
                player_lyrics_perf_frame_t * frame =
                    &player_lyrics_perf_stats.frames[player_lyrics_perf_stats.active_frame_index];
                frame->last_flush_start_us = now_us;
                frame->flush_is_last = lv_display_flush_is_last((lv_display_t *) lv_event_get_target(e));
            }
            break;
        case LV_EVENT_FLUSH_FINISH:
            perf_flush_done(now_us);
            break;
        case LV_EVENT_REFR_READY:
            perf_refresh_done(now_us);
            break;
        default:
            break;
    }
}

void player_inline_lyrics_register_perf_display_events(void) {
    lv_display_t * disp = lv_display_get_default();
    if (!disp || disp == player_lyrics_perf_registered_display) return;
    lv_display_add_event_cb(disp, player_lyrics_perf_display_event_cb, LV_EVENT_REFR_START, NULL);
    lv_display_add_event_cb(disp, player_lyrics_perf_display_event_cb, LV_EVENT_REFR_READY, NULL);
    lv_display_add_event_cb(disp, player_lyrics_perf_display_event_cb, LV_EVENT_RENDER_START, NULL);
    lv_display_add_event_cb(disp, player_lyrics_perf_display_event_cb, LV_EVENT_RENDER_READY, NULL);
    lv_display_add_event_cb(disp, player_lyrics_perf_display_event_cb, LV_EVENT_FLUSH_START, NULL);
    lv_display_add_event_cb(disp, player_lyrics_perf_display_event_cb, LV_EVENT_FLUSH_FINISH, NULL);
    player_lyrics_perf_registered_display = disp;
}

void player_lyrics_perf_reset(bool open, bool timeline) {
    if (player_lyrics_perf_trace_active) {
        player_lyrics_perf_log_summary(false,
            player_lyrics_perf_stats.finish_pending ? "interrupted_before_final_flush" : "interrupted");
    }
    memset(&player_lyrics_perf_stats, 0, sizeof(player_lyrics_perf_stats));
    player_lyrics_perf_stats.trace_start_us = ui_perf_now_us();
    player_lyrics_perf_stats.trace_open = open;
    player_lyrics_perf_stats.trace_is_timeline = timeline;
    player_lyrics_perf_trace_active = true;
}

void player_lyrics_perf_finish_pending(void) {
    if (!player_lyrics_perf_trace_active) return;
    player_lyrics_perf_stats.finish_pending = true;
    player_lyrics_perf_stats.finish_refreshes_without_present = 0;
}

void player_lyrics_perf_abort(const char * reason) {
    if (!player_lyrics_perf_trace_active) return;
    player_lyrics_perf_log_summary(false, reason);
}

void player_lyrics_perf_log_summary(bool final_presented, const char * reason) {
    const player_lyrics_perf_stats_t * s = &player_lyrics_perf_stats;
    uint64_t present_gaps[PLAYER_LYRICS_PERF_FRAME_CAPACITY];
    unsigned present_gap_count = 0;
    for (unsigned i = 0; i < s->frame_record_count; ++i) {
        unsigned index = (s->frame_record_head + i) % PLAYER_LYRICS_PERF_FRAME_CAPACITY;
        uint64_t gap = s->frames[index].present_gap_us;
        if (!gap) continue;
        unsigned insert = present_gap_count;
        while (insert > 0 && present_gaps[insert - 1] > gap) {
            present_gaps[insert] = present_gaps[insert - 1];
            insert--;
        }
        present_gaps[insert] = gap;
        present_gap_count++;
    }
    uint64_t present_gap_p95_us = present_gap_count
        ? present_gaps[((present_gap_count * 95U + 99U) / 100U) - 1U] : 0;
    uint64_t present_gap_p99_us = present_gap_count
        ? present_gaps[((present_gap_count * 99U + 99U) / 100U) - 1U] : 0;
    printf("PERF player_lyrics_%s direction=%s end=%s final_presented=%d presentations=%u count=%u prep_us=%llu render_avg_us=%llu render_max_us=%llu refresh_count=%u refresh_avg_us=%llu refresh_max_us=%llu maxgap_us=%llu present_gap_p95_us=%llu present_gap_p99_us=%llu frame_records=%u frame_records_total=%u frame_records_discarded=%u\n",
           s->trace_is_timeline ? "timeline" : "morph",
           s->trace_open ? "open" : "close", reason, final_presented, s->presentation_count, s->render_count,
           (unsigned long long) s->prep_elapsed_us,
           (unsigned long long) (s->render_count ? s->render_total_us / s->render_count : 0),
           (unsigned long long) s->render_max_us, s->refresh_count,
           (unsigned long long) (s->refresh_count ? s->refresh_total_us / s->refresh_count : 0),
           (unsigned long long) s->refresh_max_us,
           (unsigned long long) s->max_gap_us,
           (unsigned long long) present_gap_p95_us,
           (unsigned long long) present_gap_p99_us,
           s->frame_record_count, s->total_frame_records, s->dropped_frame_records);
    printf("PERF player_lyrics_start runner_us=%llu runner_tick=%u\n",
           (unsigned long long) s->runner_start_us, s->runner_start_tick);
    for (unsigned i = 0; i < s->frame_record_count; ++i) {
        unsigned index = (s->frame_record_head + i) % PLAYER_LYRICS_PERF_FRAME_CAPACITY;
        const player_lyrics_perf_frame_t * frame = &s->frames[index];
        uint64_t render_us = frame->render_start_us && frame->render_ready_us >= frame->render_start_us
            ? frame->render_ready_us - frame->render_start_us : 0;
        uint64_t raster_us = render_us > frame->flush_total_us
            ? render_us - frame->flush_total_us : 0;
        uint64_t refresh_us = frame->refresh_ready_us >= frame->refresh_start_us
            ? frame->refresh_ready_us - frame->refresh_start_us : 0;
        printf("PERF player_lyrics_frame seq=%u refresh_start_us=%llu cover_w=%d cover_h=%d raster_us=%llu flush_count=%u flush_total_us=%llu flush_last_us=%llu present_finish_us=%llu present_gap_us=%llu total_us=%llu\n",
               frame->sequence,
               (unsigned long long) (frame->refresh_start_us >= s->trace_start_us
                   ? frame->refresh_start_us - s->trace_start_us : 0),
               frame->cover_width, frame->cover_height,
               (unsigned long long) raster_us, frame->flush_count,
               (unsigned long long) frame->flush_total_us,
               (unsigned long long) frame->last_flush_us,
               (unsigned long long) (frame->present_finish_us >= s->trace_start_us
                   ? frame->present_finish_us - s->trace_start_us : 0),
               (unsigned long long) frame->present_gap_us,
               (unsigned long long) refresh_us);
    }
    player_lyrics_perf_trace_active = false;
    player_lyrics_perf_stats.finish_pending = false;
}

#endif /* UI_PERF_TRACE */
