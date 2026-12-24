#pragma once

/* Shared by the files that run playback: audio.c (the playback thread and its
 * state), audio_chunk.c, audio_format.c, audio_ab_switch.c, audio_loop_clip.c
 * and audio_control.c. audio_mutex guards all of this state. */

#include "audio_internal.h"
#include "../timing/audio_tempo.h"
#include "../../library/metadata/parsing/metadata.h"

/* A requested start, until the playback thread takes it. */
extern bool startup_pending;
extern bool startup_paused;
extern char * restart_path;
extern double restart_start_seconds;
extern float restart_replaygain_linear;
extern bool restart_replaygain_applied;
extern bool restart_read_replaygain;
extern int restart_replaygain_mode;
extern track_metadata_t startup_metadata;
extern uint64_t startup_metadata_generation;
extern bool startup_metadata_ready;

/* The current track. */
extern bool have_current;
extern uint64_t frames_played;
extern uint64_t current_total_frames;
extern unsigned int current_sample_rate;
extern uint64_t counter_generation;
extern audio_playback_progress_state_t playback_progress_state;
extern audio_current_format_info_t current_format_info;
extern bool track_finished;
extern bool track_advanced;
extern audio_error_t last_playback_error;
extern uint64_t last_playback_error_generation;

/* The next track, and how to get to it. */
extern char * next_path;
extern float next_replaygain_linear;
extern bool next_replaygain_applied;
extern uint64_t next_track_generation;
extern bool crossfade_enabled;

/* A requested seek. */
extern uint64_t seek_pending_frame;
extern uint64_t seek_pending_playback_generation;
extern bool seek_pending_is_percent;
extern double seek_pending_percent;

/* Speed, and repeating a part of the track. */
extern char speed_directory[1024];
extern double requested_playback_speed;
extern double requested_playback_pitch;
extern double applied_playback_speed;
extern double applied_playback_pitch;
extern unsigned speed_setting_serial;
extern bool ab_loop_enabled;
extern double ab_loop_start_seconds;
extern double ab_loop_end_seconds;
extern uint64_t ab_loop_generation;

extern bool low_power_mode;

/* 24-bit buffers of the playback thread, NULL when they could not be allocated. */
extern int32_t * buf_cur_s32;
extern int32_t * buf_next_s32;
extern int32_t * buf_out_s32;

/* A comparison keeps the primary track identity and DSP/gain. Preparation
 * owns a second decoder off-thread; only the playback thread adopts/reads it.
 * Selection changes the raw buffer, never the output device or decoder cursor.
 */
typedef struct {
    decoder_t decoder;
    char * path;
    uint64_t epoch, generation;
    unsigned cancel_token;
    unsigned rate, channels;
    uint64_t frames;
    bool opened;
} ab_switch_job_t;

extern bool ab_switch_requested;
extern uint64_t ab_switch_epoch;
extern uint64_t ab_switch_generation;
extern ab_switch_job_t * ab_switch_result;
extern bool ab_pcm_alternate;

typedef struct {
    int16_t * pcm;
    uint64_t frames;
    unsigned channels;
    unsigned rate;
} loop_clip_t;

extern loop_clip_t * loop_clip;

/* State of the audio thread that outlives a single chunk. The first group
 * lives for the whole thread; the second group is reset at the start of each
 * track (see the "per-track" initialisation after the output is open). */
typedef struct {
    /* Thread lifetime. */
    audio_tempo_t * tempo;
    double tempo_rate;
    double tempo_pitch;
    uint64_t tempo_generation;
    size_t tempo_pending_frames;
    unsigned tempo_eof_retries;
    bool tempo_recovery_pending;
    audio_error_t tempo_error;
    unsigned tempo_setting_seen;
    bool tempo_finished;
    ab_switch_job_t * ab_active;
    decoder_t cur_dec;
    bool cur_open;
    char * cur_path_local;
    uint64_t cur_frames_played_local;
    float cur_replaygain_linear;
    bool cur_replaygain_applied;
    decoder_t nxt_dec;
    bool nxt_open;
    uint64_t nxt_generation; /* staged-next generation nxt_dec was opened for */
    /* Staged-next generation whose prefetch was refused as too demanding;
     * not retried. 0 means none (staged generations start at 1). */
    uint64_t nxt_refused_generation;
    bool nxt_format_matches;
    float nxt_replaygain_linear_local;
    bool nxt_replaygain_applied_local;
    uint64_t nxt_frames_consumed;
    int16_t * buf_cur;
    int16_t * buf_next;
    int16_t * buf_out;
    /* Per start (assigned where the request is taken or the output opened). */
    uint64_t cur_generation;
#ifndef HOST_BUILD
    bool startup_pause_no_fade;
#endif
    /* Per track (reset after the start is published). */
    bool should_restart;
    bool was_stopped;
    bool ended_with_no_next;
    bool natural_eof;
    bool need_fade_in;
    bool mp3_seek_output_held;
    unsigned int consecutive_decoder_errors;
    unsigned int consecutive_nxt_decoder_errors;
} playback_session_t;

/* One chunk's commands, snapshotted under audio_mutex at the top of the
 * playback loop. Never copied: the staged path is inline (4 KiB) and only the
 * scalars are initialised, see chunk_staged_path(). */
typedef struct {
    bool do_stop;
    bool do_restart;
    bool do_seek;
    uint64_t seek_frame;
    double wanted_speed;
    double wanted_pitch;
    mp3_index_job_t * completed_index;
    bool hold_for_mp3_seek;
    bool xfade_on;
    float vol;
    bool remain_paused;
    uint64_t chunk_frames;
    next_track_snapshot_t staged_next;
} chunk_cmd_t;

/* The queued next track's path, or NULL when none was staged. */
static inline const char * chunk_staged_path(const chunk_cmd_t * c) {
    return c->staged_next.valid ? c->staged_next.path : NULL;
}

/* Where the current track is inside the crossfade window. */
typedef struct {
    uint64_t frames_remaining;
    uint64_t crossfade_frames;
    bool in_blend_window;
} blend_window_t;

/* Steps out of an extracted piece of the playback loop body: carry on with
 * the rest of the chunk, restart the loop for the next chunk, or leave the
 * loop and end the track. */
typedef enum { PB_PROCEED, PB_NEXT_CHUNK, PB_END_TRACK } pb_step_t;

/* --- audio.c --- */
bool stretch_active(double speed, double pitch);
bool path_stretched_locked(const char * path);
void close_decoder_if_open(decoder_t * dec, bool * is_open);
void abort_playback_locked(audio_error_t err, uint64_t generation);
void abort_playback(audio_error_t err, uint64_t generation);
bool staged_next_valid_locked(uint64_t staged_generation, const char * staged_path, uint64_t generation);
void fade_in_s16(int16_t * buf, uint64_t frames, unsigned int channels, unsigned int sample_rate);
void fade_in_s32(int32_t * buf, uint64_t frames, unsigned int channels, unsigned int sample_rate);
void publish_frames_played(uint64_t frames);
void diag_track_begin(void);
void diag_track_end(const playback_session_t * s);
const char * speed_normalize_path(const char * path);

/* --- audio_chunk.c --- */
void close_next(playback_session_t * s);
void blend_prepare(playback_session_t * s, const chunk_cmd_t * c, blend_window_t * b);
pb_step_t crossfade_chunk_wide(playback_session_t * s, const chunk_cmd_t * c, blend_window_t * b);
pb_step_t crossfade_chunk_s16(playback_session_t * s, const chunk_cmd_t * c, blend_window_t * b);
void crossfade_promote_next(playback_session_t * s, const chunk_cmd_t * c);
pb_step_t plain_chunk_wide(playback_session_t * s, const chunk_cmd_t * c, bool dop_chunk);
pb_step_t plain_chunk_s16(playback_session_t * s, const chunk_cmd_t * c);

/* --- audio_format.c --- */
bool can_use_wide_path(const decoder_t * dec);
bool can_use_wide_crossfade(const decoder_t * cur, const decoder_t * next);
void maybe_enable_dop(decoder_t * dec);
bool dop_fall_back_to_pcm(decoder_t * dec, uint64_t * frame_io, const char * publish_path,
                          float replaygain_linear, bool replaygain_applied);
void publish_current_format_locked(const decoder_t * dec, const char * path, float replaygain_linear,
                                   bool replaygain_applied);
void clear_current_format_locked(void);
bool ensure_device_for_decoder(decoder_t * dec, uint64_t * frame_io);
write_result_t ensure_output_for_decoder(decoder_t * dec, uint64_t * frame_io, const char * path,
                                         bool allow_during_stop_restart);
uint64_t write_transition_fade(decoder_t * dec, uint64_t fade_frames, int16_t * buf_s16, int32_t * buf_s32,
                               float replaygain_linear, float volume, const char * path);

/* --- audio_ab_switch.c --- */
void ab_switch_clear_locked(void);
void ab_switch_free_job(ab_switch_job_t * job);
bool playback_plain_1x_locked(void);
void ab_switch_adopt(ab_switch_job_t ** active, decoder_t * primary, uint64_t frame, uint64_t generation);
void ab_pcm_use_primary(void);
void ab_switch_mix_source(ab_switch_job_t ** active, int16_t * primary, int16_t * alternate, uint64_t frames,
                          unsigned channels);

/* --- audio_loop_clip.c --- */
void run_loop_clip_locked(bool from_pause, unsigned tempo_seen);
