#pragma once

/* Shared by player_inline_lyrics.c and player_lyrics_perf.c. */

#include "player_inline_lyrics.h"
#include <lvgl/lvgl.h>
#include <stdbool.h>
#include <stdint.h>

#define PLAYER_LYRICS_PERF_FRAME_CAPACITY 64

typedef struct {
    unsigned sequence;
    uint64_t refresh_start_us;
    uint64_t render_start_us;
    uint64_t render_ready_us;
    uint64_t last_flush_start_us;
    uint64_t last_flush_finish_us;
    uint64_t present_finish_us;
    uint64_t last_flush_us;
    uint64_t flush_total_us;
    uint64_t present_gap_us;
    uint64_t refresh_ready_us;
    int32_t cover_width;
    int32_t cover_height;
    unsigned flush_count;
    bool flush_is_last;
} player_lyrics_perf_frame_t;

typedef struct {
    uint64_t refresh_start_us;
    uint64_t render_start_us;
    uint64_t last_refresh_start_us;
    uint64_t last_present_finish_us;
    uint64_t trace_start_us;
    uint64_t prep_elapsed_us;
    uint64_t runner_start_us;
    uint32_t runner_start_tick;
    uint64_t render_total_us;
    uint64_t render_max_us;
    uint64_t refresh_total_us;
    uint64_t refresh_max_us;
    uint64_t max_gap_us;
    player_lyrics_perf_frame_t frames[PLAYER_LYRICS_PERF_FRAME_CAPACITY];
    unsigned frame_record_head;
    unsigned frame_record_count;
    unsigned dropped_frame_records;
    unsigned total_frame_records;
    unsigned active_frame_index;
    unsigned render_count;
    unsigned refresh_count;
    unsigned presentation_count;
    unsigned finish_refreshes_without_present;
    bool trace_open;
    bool trace_is_timeline;
    bool refresh_started;
    bool render_started;
    bool active_frame;
    bool refresh_had_presentation;
    bool finish_pending;
} player_lyrics_perf_stats_t;

extern player_inline_lyrics_view_t player_inline_view;
extern player_lyrics_perf_stats_t player_lyrics_perf_stats;
extern bool player_lyrics_perf_trace_active;

/* In player_lyrics_perf.c. */
void player_lyrics_perf_reset(bool open, bool timeline);
void player_lyrics_perf_finish_pending(void);
void player_lyrics_perf_abort(const char * reason);
void player_lyrics_perf_log_summary(bool final_presented, const char * reason);
