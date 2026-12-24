#include "audio.h"
#include "audio_playback_internal.h"
#include "audio_dsp.h"
#include "../effects/peq.h"
#include "../../core/system/logging/db_log.h"

#include <stdlib.h>
#include <unistd.h>

/* --- Playback state ---
 *
 * A single playback thread lives for the app's whole lifetime (created once
 * by audio_init(), never joined) rather than one thread per track, so that
 * gapless and crossfade transitions between tracks never have to tear down
 * and reopen the output device or spin up a fresh thread. gui.c still owns
 * the playlist and its current index; this layer just plays "current" and,
 * optionally, knows about "next" (audio_set_next_track()) so it can prefetch
 * and, near current's natural end, either hand off seamlessly (gapless) or
 * blend the two (crossfade) entirely on its own -- no GUI round-trip.
 * Explicit user actions (tapping a different track, prev/next buttons, the
 * initial pick) always go through audio_play_file_at(), which interrupts
 * everything and restarts immediately with no fade, the same distinction
 * most real DAPs make between a manual skip and automatic progression. */

static pthread_t audio_thread;
pthread_mutex_t audio_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t audio_cond = PTHREAD_COND_INITIALIZER;

static bool thread_started = false;

bool have_current = false;   /* something loaded (playing or paused) */
bool stop_requested = false;
bool paused = false;
bool track_finished = false; /* true EOF with no next track queued (or it failed to open) */
bool track_advanced = false; /* thread moved on to the queued next track on its own */
audio_error_t last_playback_error = AUDIO_ERROR_NONE;
uint64_t last_playback_error_generation = 0;

bool restart_requested = false;
bool startup_pending = false;
bool startup_paused = false;
atomic_bool local_output_active;
bool restart_read_replaygain = false;
int restart_replaygain_mode;
track_metadata_t startup_metadata;
uint64_t startup_metadata_generation;
bool startup_metadata_ready;
uint64_t next_track_generation = 0;
char * restart_path = NULL;  /* owned; consumed by the thread on restart */
double restart_start_seconds = 0.0;
float restart_replaygain_linear = 1.0f;
bool restart_replaygain_applied = false;

char * next_path = NULL;     /* owned; staged by audio_set_next_track(), NULL = none queued */
float next_replaygain_linear = 1.0f;
bool next_replaygain_applied = false;

bool crossfade_enabled = false;
/* A-B loop request is expressed in seconds at the public boundary, then
 * converted to exact decoder PCM frames by the playback worker. */
bool ab_loop_enabled = false;
bool ab_switch_requested = false;
double ab_loop_start_seconds = 0.0;
double ab_loop_end_seconds = 0.0;
uint64_t ab_loop_generation = 0;
char speed_directory[1024] = "";
double requested_playback_speed = 1.0;
double requested_playback_pitch = 1.0;
double applied_playback_speed = 1.0;
double applied_playback_pitch = 1.0;
unsigned speed_setting_serial = 0;

const char * speed_normalize_path(const char * path) {
    if (path && strncmp(path, "/usr/data/mnt/sd_0/", sizeof("/usr/data/mnt/sd_0/") - 1) == 0) return path + 4;
    if (path && strcmp(path, "/usr/data/mnt/sd_0") == 0) return path + 4;
    return path;
}

/* The one "sonic is in the path" test; speed-only checks stay speed-only. */
bool stretch_active(double speed, double pitch) {
    return speed != 1.0 || pitch != 1.0;
}

/* Caller owns audio_mutex. Match a directory boundary, never a raw prefix. */
static bool path_in_speed_scope_locked(const char * path) {
    path = speed_normalize_path(path);
    size_t n = strlen(speed_directory);
    return path && n && strncmp(path, speed_directory, n) == 0 && path[n] == '/';
}

static double speed_for_path_locked(const char * path) {
    return path_in_speed_scope_locked(path) ? requested_playback_speed : 1.0;
}

static double pitch_for_path_locked(const char * path) {
    return path_in_speed_scope_locked(path) ? requested_playback_pitch : 1.0;
}

bool path_stretched_locked(const char * path) {
    return stretch_active(speed_for_path_locked(path), pitch_for_path_locked(path));
}

static bool decoder_can_stretch(const decoder_t * dec) {
    return dec->type != DECODER_DSD && !dec->net_stream && dec->channels <= 2 &&
           dec->sample_rate >= 8000 && dec->sample_rate <= 96000;
}

static void stretch_for_decoder_locked(const char * path, const decoder_t * dec,
                                       double * speed, double * pitch) {
    bool ok = decoder_can_stretch(dec);
    *speed = ok ? speed_for_path_locked(path) : 1.0;
    *pitch = ok ? pitch_for_path_locked(path) : 1.0;
}

bool low_power_mode = false;

/* Every explicit track start advances this generation. Pending seeks are
 * accepted only if they still belong to this exact track. */
uint64_t playback_generation = 0;
char * active_path = NULL; /* protected by audio_mutex */

/* Seeks are coalesced commands on the playback-owned decoder, so rapid taps
 * cannot stack decoder instances. */
bool seek_pending = false;
uint64_t seek_pending_frame = 0;
uint64_t seek_pending_playback_generation = 0;
bool seek_pending_is_percent = false;
double seek_pending_percent = 0.0;

uint64_t frames_played = 0;
uint64_t current_total_frames = 0;
unsigned int current_sample_rate = 0;
/* The scalar counters above are legacy UI state. This generation and state
 * make them a trusted tuple for one playback request, including after a
 * natural EOF or explicit stop closes the live decoder. audio_mutex protects
 * all five fields together. */
uint64_t counter_generation = 0;
audio_playback_progress_state_t playback_progress_state = AUDIO_PLAYBACK_PROGRESS_NOT_READY;
audio_current_format_info_t current_format_info;

#ifndef HOST_BUILD
/* Wide-path scratch buffers, allocated once in audio_thread_func(). The
 * primary buffer is sufficient for ordinary S24 playback; the other two are
 * optional and needed only when two wide tracks are crossfaded. Keeping those
 * availability checks separate prevents a failed optional allocation from
 * disabling otherwise-valid 24-bit playback. */
int32_t * buf_cur_s32 = NULL;
int32_t * buf_next_s32 = NULL;
int32_t * buf_out_s32 = NULL;
#endif

void close_decoder_if_open(decoder_t * dec, bool * is_open) {
    if (*is_open) { decoder_close(dec); *is_open = false; }
}

/* Only the audio worker acknowledges a stop, after releasing its output.
 * A newer queued play keeps the device for reuse and owns its own state. */
static void finish_startup_without_restart(void) {
    pthread_mutex_lock(&audio_mutex);
    uint64_t observed_generation = playback_generation;
    bool restarting = restart_requested;
    pthread_mutex_unlock(&audio_mutex);
    if (restarting) return;
    close_device();
    pthread_mutex_lock(&audio_mutex);
    if (!restart_requested && playback_generation == observed_generation) {
        startup_pending = false;
        have_current = false;
        paused = false;
        stop_requested = false;
        clear_current_format_locked();
        pthread_cond_broadcast(&audio_cond);
    }
    pthread_mutex_unlock(&audio_mutex);
}

/* Ends playback of the current track with `err`, as the failure paths of
 * the playback loop do. The caller then leaves the loop. */
void abort_playback_locked(audio_error_t err, uint64_t generation) {
    last_playback_error = err;
    last_playback_error_generation = generation;
    have_current = false;
    clear_current_format_locked();
    paused = false;
}

void abort_playback(audio_error_t err, uint64_t generation) {
    pthread_mutex_lock(&audio_mutex);
    abort_playback_locked(err, generation);
    pthread_mutex_unlock(&audio_mutex);
}

/* Records `err` for a startup that failed, unless the request was already
 * superseded or cancelled, and ends the startup. */
static void fail_startup(uint64_t generation, audio_error_t err) {
    pthread_mutex_lock(&audio_mutex);
    if (playback_generation == generation && !restart_requested && !stop_requested) {
        startup_pending = false;
        have_current = false;
        clear_current_format_locked();
        last_playback_error = err;
        last_playback_error_generation = generation;
    }
    pthread_mutex_unlock(&audio_mutex);
    finish_startup_without_restart();
}

/* True while the next track the playback loop snapshotted is still the one
 * queued, and the current request is still active. */
bool staged_next_valid_locked(uint64_t staged_generation, const char * staged_path,
                              uint64_t generation) {
    return staged_generation == next_track_generation &&
           playback_generation == generation &&
           !stop_requested && !restart_requested &&
           staged_path != NULL && next_path != NULL &&
           strcmp(next_path, staged_path) == 0;
}

/* Plays the controlled ramp-down before a manual stop, restart or seek. */
static void fade_out_for_transition(decoder_t * dec, int16_t * buf, float replaygain_linear,
                                    float vol, const char * path) {
    uint64_t rf = calculate_ramp_frames(dec->sample_rate);
#ifndef HOST_BUILD
    (void) write_transition_fade(dec, rf, buf, buf_cur_s32, replaygain_linear, vol, path);
#else
    (void) path;
    decoder_read_result_t r_fade = decoder_read_s16(dec, rf, buf);
    if (r_fade.frames > 0) {
        apply_gain(buf, (size_t) r_fade.frames * dec->channels, replaygain_linear);
        peq_process(buf, (size_t) r_fade.frames, (int) dec->channels, dec->sample_rate);
        apply_gain(buf, (size_t) r_fade.frames * dec->channels, vol);
        apply_ramp(buf, r_fade.frames, dec->channels, 1.0f, 0.0f);
        write_device(buf, r_fade.frames, dec->channels);
    }
#endif
}

/* Fades in the first frames of a buffer after a start, seek or resume. */
void fade_in_s16(int16_t * buf, uint64_t frames, unsigned int channels, unsigned int sample_rate) {
    uint64_t rf = calculate_ramp_frames(sample_rate);
    apply_ramp(buf, frames < rf ? frames : rf, channels, 0.0f, 1.0f);
}

#ifndef HOST_BUILD
void fade_in_s32(int32_t * buf, uint64_t frames, unsigned int channels, unsigned int sample_rate) {
    uint64_t rf = calculate_ramp_frames(sample_rate);
    apply_ramp_s32(buf, frames < rf ? frames : rf, channels, 0.0f, 1.0f);
}
#endif

/* Discards the time-stretcher and its buffered input. */
static void tempo_drop(audio_tempo_t ** tempo, size_t * pending_frames) {
    audio_tempo_destroy(*tempo);
    *tempo = NULL;
    *pending_frames = 0;
}

/* Publishes the audible position. Enters and returns unlocked. */
void publish_frames_played(uint64_t frames) {
    pthread_mutex_lock(&audio_mutex);
    frames_played = frames;
    pthread_mutex_unlock(&audio_mutex);
}

/* Reads the current track's ReplayGain tags and hands the metadata to a
 * waiting startup request when it is still current. Enters and returns
 * unlocked. */
static void session_read_replaygain_tags(playback_session_t * s, int replaygain_mode) {
    track_metadata_t tags;
    metadata_read_without_artwork(s->cur_path_local, &tags);
    bool album = replaygain_mode == 2 && tags.has_replaygain_album;
    bool has_gain = replaygain_mode != 0 && (album || tags.has_replaygain);
    double gain = album ? tags.replaygain_album_gain_db : tags.replaygain_gain_db;
    bool album_peak = album && tags.has_replaygain_album_peak;
    bool has_peak = replaygain_mode != 0 && (album_peak || tags.has_replaygain_peak);
    double peak = album_peak ? tags.replaygain_album_peak : tags.replaygain_peak;
    s->cur_replaygain_linear = (float) replaygain_to_linear(has_gain, gain, has_peak, peak);
    s->cur_replaygain_applied = has_gain;
    free(tags.picture_data);
    free(tags.lyrics);
    tags.picture_data = NULL;
    tags.picture_size = 0;
    tags.lyrics = NULL;
    pthread_mutex_lock(&audio_mutex);
    if (playback_generation == s->cur_generation && !stop_requested && !restart_requested) {
        startup_metadata = tags;
        startup_metadata_generation = s->cur_generation;
        startup_metadata_ready = true;
    }
    pthread_cond_broadcast(&audio_cond);
    pthread_mutex_unlock(&audio_mutex);
}

/* Restarts the time-stretcher state when the track generation moved.
 * Enters and returns unlocked. */
static void tempo_sync_generation(playback_session_t * s) {
    if (s->tempo_generation != s->cur_generation) {
        tempo_drop(&s->tempo, &s->tempo_pending_frames);
        s->tempo_finished = false;
        s->tempo_generation = s->cur_generation;
        s->tempo_eof_retries = 0;
        s->tempo_recovery_pending = false;
        s->tempo_error = AUDIO_ERROR_DECODER_FAILED;
        pthread_mutex_lock(&audio_mutex);
        stretch_for_decoder_locked(s->cur_path_local, &s->cur_dec, &s->tempo_rate, &s->tempo_pitch);
        s->tempo_setting_seen = speed_setting_serial;
        applied_playback_speed = 1.0;
        applied_playback_pitch = 1.0;
        pthread_mutex_unlock(&audio_mutex);
    }
}

/* Drops a stale or finished A/B switch job; the frees happen between two
 * short locked spans. Enters and returns unlocked. */
static void ab_switch_housekeeping(playback_session_t * s) {
    pthread_mutex_lock(&audio_mutex);
    if (ab_switch_requested &&
        (ab_switch_generation != s->cur_generation || paused || stop_requested ||
         restart_requested || seek_pending || crossfade_enabled ||
         path_stretched_locked(s->cur_path_local)))
        ab_switch_clear_locked();
    bool ab_keep = ab_switch_requested && s->ab_active &&
                   s->ab_active->epoch == ab_switch_epoch;
    ab_switch_job_t * ab_discard =
        !ab_switch_requested ? ab_switch_result : NULL;
    if (ab_discard)
        ab_switch_result = NULL;
    pthread_mutex_unlock(&audio_mutex);
    if (s->ab_active && !ab_keep) {
        ab_switch_free_job(s->ab_active);
        s->ab_active = NULL;
        ab_pcm_use_primary();
    }
    ab_switch_free_job(ab_discard);
}

/* The request that started the current track. */
typedef struct {
    double start_seconds;
    bool read_replaygain;
    int replaygain_mode;
} startup_request_t;

/* A new track starts counting its own underruns and slowest decode gap. */
void diag_track_begin(void) {
#ifndef HOST_BUILD
    audio_output_diag_new_track();
#endif
}

/* Writes the queued track numbers to the debug log. Only with the device
 * closed and audio_mutex dropped (it may block on the log). */
static void diag_log_pending(void) {
#ifndef HOST_BUILD
    audio_output_diag_log_pending();
#endif
}

/* Queues the track's numbers for the log, just before they are reset or the
 * track ends. Stores only; the log write happens at pause or stop. */
void diag_track_end(const playback_session_t * s) {
#ifndef HOST_BUILD
    if (s->cur_path_local)
        audio_output_diag_push_track(safe_path_tail(s->cur_path_local),
                                     s->cur_open ? s->cur_dec.sample_rate : 0,
                                     s->cur_open ? s->cur_dec.source_bit_depth : 0);
#else
    (void) s;
#endif
}

/* Idles until a track is requested (serving stop and loop-clip commands on
 * the way), then takes the request. Enters and returns unlocked. */
static void session_wait_for_request(playback_session_t * s, startup_request_t * req) {
    /* Idle until there's a track to (re)start. */
    pthread_mutex_lock(&audio_mutex);
    while (!restart_requested) {
        if (stop_requested) {
            pthread_mutex_unlock(&audio_mutex);
            finish_startup_without_restart();
            pthread_mutex_lock(&audio_mutex);
        } else if (loop_clip) {
            run_loop_clip_locked(false, 0);
        } else pthread_cond_wait(&audio_cond, &audio_mutex);
    }
    restart_requested = false;
    /* New playback is not a continuation of the low-pass left by stop. */
    ab_pcm_alternate = false;
    peq_note_pcm_discontinuity();
    free(s->cur_path_local);
    s->cur_path_local = restart_path; restart_path = NULL; /* ownership transferred */
    diag_track_begin();
    req->start_seconds = restart_start_seconds;
    s->cur_replaygain_linear = restart_replaygain_linear;
    s->cur_replaygain_applied = restart_replaygain_applied;
    s->cur_generation = playback_generation;
    req->read_replaygain = restart_read_replaygain;
    req->replaygain_mode = restart_replaygain_mode;
    pthread_mutex_unlock(&audio_mutex);
}

/* Closes what the previous track left open, reads the tags and opens the
 * decoder. False means the start was abandoned (already reported); the caller
 * takes the next request. Enters and returns unlocked. */
static bool session_open_current(playback_session_t * s, const startup_request_t * req) {
    close_decoder_if_open(&s->nxt_dec, &s->nxt_open);
    s->nxt_format_matches = false;
    if (s->cur_open) { decoder_close(&s->cur_dec); s->cur_open = false; }

    if (req->read_replaygain && s->cur_path_local) session_read_replaygain_tags(s, req->replaygain_mode);
    /* Reading a cold file may take seconds. Never open/output a request
     * that Stop or another track has superseded during that read. */
    pthread_mutex_lock(&audio_mutex);
    bool startup_cancelled = playback_generation != s->cur_generation || stop_requested || restart_requested;
    pthread_mutex_unlock(&audio_mutex);
    if (startup_cancelled) { finish_startup_without_restart(); return false; }

    if (!s->cur_path_local || !decoder_open_for_generation(&s->cur_dec, s->cur_path_local, s->cur_generation)) {
        if (s->cur_path_local)
            fprintf(stderr, "audio: playback open rejected (%s): %s\n",
                    safe_path_tail(s->cur_path_local), audio_error_description(s->cur_dec.open_error));
        fail_startup(s->cur_generation, s->cur_path_local ? s->cur_dec.open_error : AUDIO_ERROR_DECODER_FAILED);
        return false;
    }
    s->cur_open = true;
    s->cur_frames_played_local = 0;
#ifndef HOST_BUILD
    maybe_enable_dop(&s->cur_dec);
#endif

    /* Proactively request an index for every eligible MP3 right at open,
     * not just when resuming at a non-zero position -- a cache hit (see
     * mp3_seek_cache_load()) resolves instantly, and even a fresh scan is
     * usually done well before the user taps the progress bar, since it
     * runs on its own thread and never blocks playback starting at frame
     * 0 here. No defer/hold for this fire-and-forget request -- only an
     * actual seek target (below, or a later interactive seek) holds
     * output waiting for it. */
    if (mp3_needs_seek_index(&s->cur_dec)) {
        pthread_mutex_lock(&audio_mutex);
        request_mp3_seek_index_locked(&s->cur_dec, s->cur_path_local, s->cur_generation);
        pthread_mutex_unlock(&audio_mutex);
    }

    return true;
}

/* Applies the resume position, or defers it for an MP3 still being indexed.
 * False means the start was abandoned. Enters and returns unlocked. */
static bool session_apply_initial_seek(playback_session_t * s, const startup_request_t * req,
                                       bool * initial_mp3_seek_deferred) {
    if (s->cur_dec.seekable && isfinite(req->start_seconds) && req->start_seconds > 0.0) {
        double bounded_seconds = req->start_seconds;
        double duration_seconds = (double) s->cur_dec.total_frames / (double) s->cur_dec.sample_rate;
        if (bounded_seconds > duration_seconds) bounded_seconds = duration_seconds;
        uint64_t start_frame = (uint64_t) (bounded_seconds * (double) s->cur_dec.sample_rate);
        if (mp3_needs_seek_index(&s->cur_dec) && !s->cur_dec.mp3_seek_points && !s->cur_dec.mp3_seek_index_attempted) {
            pthread_mutex_lock(&audio_mutex);
            defer_mp3_seek_locked(&s->cur_dec, s->cur_generation, start_frame);
            pthread_mutex_unlock(&audio_mutex);
            *initial_mp3_seek_deferred = true;
        }
        if (*initial_mp3_seek_deferred) {
            DBG_LOG("audio: initial MP3 seek deferred until index is ready (%s)\n",
                    safe_path_tail(s->cur_path_local));
        } else if (decoder_seek(&s->cur_dec, start_frame)) {
            /* Once an index attempt has resolved either way,
             * decoder_seek() proceeds via the table if one was bound, or
             * brute force as a last resort if indexing permanently
             * failed -- never silently skipped (see its own comment). */
            s->cur_frames_played_local = start_frame;
        } else {
            DBG_LOG("audio: initial seek to frame %" PRIu64 " failed (%s), playing from start\n",
                    start_frame, safe_path_tail(s->cur_path_local));
            /* Seeking can mutate a decoder before reporting failure
             * (notably AAC and Opus). A clean reopen makes the promised
             * start-from-zero fallback real and prevents a bad persisted
             * resume position from crashing again on every boot. */
            if (!reopen_decoder_at(&s->cur_dec, s->cur_path_local, 0)) {
                s->cur_open = false;
                fail_startup(s->cur_generation, AUDIO_ERROR_DECODER_FAILED);
                return false;
            }
            s->cur_frames_played_local = 0;
        }
    }

    return true;
}

/* Opens the output for the new track unless it starts paused. False means
 * the start was abandoned. Enters and returns unlocked. */
static bool session_open_initial_output(playback_session_t * s, bool initial_mp3_seek_deferred) {
    pthread_mutex_lock(&audio_mutex);
    bool pause_before_output = startup_paused;
    pthread_mutex_unlock(&audio_mutex);
#ifndef HOST_BUILD
    /* Reset S24 probe cache before ensuring format so each new track
     * can negotiate S24_LE output. */
    audio_output_reset_s24_probe();
    /* A new DoP decoder starts its markers at 0x05; a DoP stream left
     * open by the previous track may expect 0xFA next. */
    if (decoder_is_dop(&s->cur_dec) && audio_output_is_dop_active()) close_device();
    write_result_t initial_output = pause_before_output ? WRITE_RESULT_OK :
        ensure_output_for_decoder(&s->cur_dec, &s->cur_frames_played_local, s->cur_path_local, false);
#else
    (void) pause_before_output;
    (void) initial_mp3_seek_deferred;
    bool initial_output_ok = ensure_device(s->cur_dec.channels, s->cur_dec.sample_rate);
#endif
#ifndef HOST_BUILD
    if (initial_output != WRITE_RESULT_OK) {
        bool stale_or_cancelled = initial_output == WRITE_RESULT_ABORTED;
        decoder_close(&s->cur_dec);
        s->cur_open = false;
        pthread_mutex_lock(&audio_mutex);
        bool stale_generation = playback_generation != s->cur_generation;
        bool cancelled = stop_requested || restart_requested;
        if (!stale_or_cancelled && !stale_generation && !cancelled) {
            fprintf(stderr, "audio: output open failed (%s): %u channels, %u Hz\n",
                    safe_path_tail(s->cur_path_local), s->cur_dec.channels, s->cur_dec.sample_rate);
            startup_pending = false;
            have_current = false;
            clear_current_format_locked();
            last_playback_error = AUDIO_ERROR_OUTPUT_FAILED;
            last_playback_error_generation = s->cur_generation;
        }
        pthread_mutex_unlock(&audio_mutex);
        finish_startup_without_restart();
        return false;
    }
#else
    if (!initial_output_ok) {
        decoder_close(&s->cur_dec);
        s->cur_open = false;
        fail_startup(s->cur_generation, AUDIO_ERROR_OUTPUT_FAILED);
        return false;
    }
#endif
#ifndef HOST_BUILD
    if (initial_mp3_seek_deferred) close_device();
#endif

    return true;
}

/* Publishes the new track as current and resets the per-track state. False
 * means a stop or newer request superseded it. Enters and returns unlocked. */
static bool session_publish_start(playback_session_t * s, bool initial_mp3_seek_deferred) {
    pthread_mutex_lock(&audio_mutex);
    bool initial_request_stale = playback_generation != s->cur_generation ||
                                 stop_requested || restart_requested;
    if (initial_request_stale) {
        pthread_mutex_unlock(&audio_mutex);
        decoder_close(&s->cur_dec);
        s->cur_open = false;
        finish_startup_without_restart();
        return false;
    }
    if (startup_pending) paused = startup_paused;
#ifndef HOST_BUILD
    s->startup_pause_no_fade = paused;
#endif
    startup_pending = false;
    have_current = true;
    frames_played = s->cur_frames_played_local;
    current_total_frames = s->cur_dec.total_frames;
    current_sample_rate = s->cur_dec.sample_rate;
    counter_generation = s->cur_generation;
    playback_progress_state = current_sample_rate > 0
        ? AUDIO_PLAYBACK_PROGRESS_ACTIVE : AUDIO_PLAYBACK_PROGRESS_NOT_READY;
    publish_current_format_locked(&s->cur_dec, s->cur_path_local,
                                  s->cur_replaygain_linear, s->cur_replaygain_applied);
    pthread_mutex_unlock(&audio_mutex);

    s->should_restart = false;
    s->was_stopped = false;
    s->ended_with_no_next = false;
    s->natural_eof = false;
    s->need_fade_in = true;
    s->mp3_seek_output_held = initial_mp3_seek_deferred;
    s->consecutive_decoder_errors = 0;
    s->consecutive_nxt_decoder_errors = 0;
    return true;
}

/* Brings the requested track from the request to playing. False means the
 * start was abandoned (already reported). */
static bool session_start_track(playback_session_t * s, const startup_request_t * req) {
    if (!session_open_current(s, req)) return false;
    bool initial_mp3_seek_deferred = false;
    if (!session_apply_initial_seek(s, req, &initial_mp3_seek_deferred)) return false;
    if (!session_open_initial_output(s, initial_mp3_seek_deferred)) return false;
    return session_publish_start(s, initial_mp3_seek_deferred);
}

/* Releases the per-track playback helpers once the playback loop is left. */
static void session_after_track_loop(playback_session_t * s) {
    if (s->should_restart) {
        diag_track_end(s);
        audio_output_clear_pending();
    }
    audio_clear_ab_switch();
    ab_switch_free_job(s->ab_active);
    s->ab_active = NULL;
    tempo_drop(&s->tempo, &s->tempo_pending_frames);
    s->tempo_finished = false;
    pthread_mutex_lock(&audio_mutex);
    applied_playback_speed = 1.0;
    applied_playback_pitch = 1.0;
    pthread_mutex_unlock(&audio_mutex);
}

/* Closes the finished track and publishes the terminal state. Enters and
 * returns unlocked. */
static void session_end_track(playback_session_t * s) {
    diag_track_end(s);
    close_decoder_if_open(&s->nxt_dec, &s->nxt_open);
    if (s->cur_open) { decoder_close(&s->cur_dec); s->cur_open = false; }
    if (s->natural_eof) audio_output_drain_pending();
    else audio_output_clear_pending();
    close_device();
    diag_log_pending();
    free(s->cur_path_local);
    s->cur_path_local = NULL;

    pthread_mutex_lock(&audio_mutex);
    /* have_current was already cleared in the error gotos above; for
     * normal break paths (stop, natural EOF) it still needs clearing. */
    audio_playback_progress_state_t terminal_progress = AUDIO_PLAYBACK_PROGRESS_NOT_READY;
    if (s->was_stopped) terminal_progress = AUDIO_PLAYBACK_PROGRESS_MANUAL_STOP;
    else if (s->natural_eof) terminal_progress = AUDIO_PLAYBACK_PROGRESS_NATURAL_EOF;
    bool preserve_terminal_progress = terminal_progress != AUDIO_PLAYBACK_PROGRESS_NOT_READY &&
        playback_generation == s->cur_generation && counter_generation == s->cur_generation &&
        playback_progress_state == AUDIO_PLAYBACK_PROGRESS_ACTIVE &&
        !(mp3_seek_deferred && mp3_seek_deferred_generation == s->cur_generation) &&
        last_playback_error_generation != s->cur_generation;
    have_current = false;
    clear_current_format_locked();
    paused = false;
    if (preserve_terminal_progress) playback_progress_state = terminal_progress;
    if (s->ended_with_no_next) track_finished = true;
    if (s->was_stopped) stop_requested = false;
    pthread_mutex_unlock(&audio_mutex);
}

/* While paused, fades out, closes the output device and waits for a command.
 * Enters and returns locked, but drops audio_mutex around the fade and the
 * device close, and the condition wait and run_loop_clip_locked release it while
 * waiting. */
static void chunk_pause_fade_and_wait_locked(playback_session_t * s) {
#ifndef HOST_BUILD
    /* Close the audio output device while paused so the analog amplifier
     * is de-energized, preventing audible pops on jack insertion/removal.
     * Output is automatically reopened via ensure_device() upon resume. */
    if (paused && !stop_requested && !restart_requested) {
        float vol = volume_gain;
        pthread_mutex_unlock(&audio_mutex);
        if (!s->startup_pause_no_fade && !stretch_active(s->tempo_rate, s->tempo_pitch) && !s->mp3_seek_output_held && s->cur_open && s->cur_dec.sample_rate > 0) {
            uint64_t rf = calculate_ramp_frames(s->cur_dec.sample_rate);
            s->cur_frames_played_local += write_transition_fade(&s->cur_dec, rf, s->buf_cur,
                                                              buf_cur_s32, s->cur_replaygain_linear,
                                                              vol, s->cur_path_local);
        }
        close_device();
        diag_track_end(s);
        diag_log_pending();
        s->need_fade_in = true;
        s->startup_pause_no_fade = false;
        pthread_mutex_lock(&audio_mutex);
    }
#endif
    while (paused && !stop_requested && !restart_requested && !seek_pending &&
           !mp3_index_result && s->tempo_setting_seen == speed_setting_serial) {
        if (loop_clip) run_loop_clip_locked(true, s->tempo_setting_seen);
        else pthread_cond_wait(&audio_cond, &audio_mutex);
    }
}

/* Takes a finished MP3 seek-index job: adopts its table, or books the retry
 * or give-up, and arms the deferred seek where one was waiting on it. Enters
 * and returns locked; the job stays in c->completed_index for the caller to
 * free after unlocking. */
static void chunk_adopt_mp3_index_locked(playback_session_t * s, chunk_cmd_t * c) {
    c->completed_index = mp3_index_result;
    mp3_index_result = NULL;
    if (c->completed_index && c->completed_index->generation == s->cur_generation &&
        s->cur_dec.type == DECODER_MP3) {
        bool adopted = c->completed_index->outcome == MP3_INDEX_READY &&
            drmp3_bind_seek_table(s->cur_dec.as.mp3, c->completed_index->count,
                                  c->completed_index->points);
        if (adopted) {
            s->cur_dec.mp3_seek_points = c->completed_index->points;
            s->cur_dec.mp3_seek_point_count = c->completed_index->count;
            c->completed_index->points = NULL;
            s->cur_dec.mp3_seek_index_attempted = true;
            if (mp3_seek_deferred &&
                mp3_seek_deferred_generation == s->cur_generation) {
                c->do_seek = true;
                c->seek_frame = mp3_seek_deferred_frame;
            }
        } else {
            /* Retry/exhaustion bookkeeping applies to every worker
             * failure, not only ones with a seek waiting on them --
             * an eager (non-deferred) scan that fails the same way
             * must still count toward MP3_SEEK_RETRY_MAX, or nothing
             * ever sets mp3_seek_index_attempted and the eager-retry
             * branch below re-spawns a fresh worker every chunk. */
            bool exhausted = !(c->completed_index->outcome == MP3_INDEX_TRANSIENT_FAILURE &&
                               ++mp3_seek_retry_count < MP3_SEEK_RETRY_MAX);
            if (!exhausted) {
                mp3_seek_retry_after_ms = monotonic_ms() + MP3_SEEK_RETRY_DELAY_MS;
            } else {
                s->cur_dec.mp3_seek_index_attempted = true;
                /* Giving up on indexing must not also give up on
                 * the seek itself -- decoder_seek() now permits a
                 * brute-force fallback once attempted is true
                 * (see its own comment), so apply the deferred
                 * target through the normal do_seek path below
                 * instead of silently abandoning it. */
                if (mp3_seek_deferred && mp3_seek_deferred_generation == s->cur_generation) {
                    c->do_seek = true;
                    c->seek_frame = mp3_seek_deferred_frame;
                }
                finish_mp3_deferred_seek_locked();
            }
        }
    }
}

/* Decides this chunk's seek (speed change, pending or deferred seek) and
 * requests an MP3 seek index where one is still needed. Enters and returns
 * locked. */
static void chunk_take_seek_request_locked(playback_session_t *s, chunk_cmd_t *c) {
    /* A speed change uses the normal seek machinery. Explicit or
     * deferred user seeks retain priority over this rewind-to-audible
     * position, including MP3 seeks waiting for the index. */
    if ((c->wanted_speed != s->tempo_rate || c->wanted_pitch != s->tempo_pitch) && !seek_pending && !mp3_seek_deferred && !c->do_seek) {
        c->do_seek = true;
        c->seek_frame = s->cur_frames_played_local;
    }
    if (seek_pending && seek_pending_playback_generation == s->cur_generation) {
        c->do_seek = true;
        c->seek_frame = seek_pending_is_percent
            ? (uint64_t) ((double) s->cur_dec.total_frames * (seek_pending_percent / 100.0))
            : seek_pending_frame;
    }
    if (seek_pending) seek_pending = false;
    if (c->do_seek) audio_output_clear_pending();

}

static void chunk_resolve_seek_locked(playback_session_t * s, chunk_cmd_t * c) {
    chunk_take_seek_request_locked(s, c);

    if (c->do_seek && c->seek_frame > 0 && mp3_needs_seek_index(&s->cur_dec) &&
        !s->cur_dec.mp3_seek_points && !s->cur_dec.mp3_seek_index_attempted) {
        /* Index attempt still outstanding -- hold this seek until it
         * resolves instead of racing it with a brute-force seek.
         * Once mp3_seek_index_attempted is true (below, or a prior
         * permanent failure), decoder_seek() itself now falls back to
         * brute force rather than this ever silently dropping a tap
         * (see decoder_seek()'s own comment). */
        defer_mp3_seek_locked(&s->cur_dec, s->cur_generation, c->seek_frame);
        request_mp3_seek_index_locked(&s->cur_dec, s->cur_path_local, s->cur_generation);
        /* A hard setup failure (allocation or thread-create) inside
         * the call above can immediately exhaust the retry budget
         * and flip mp3_seek_index_attempted true right here -- when
         * that happens, apply this seek via brute force now instead
         * of dropping it (do_seek/seek_frame already hold the right
         * target); otherwise hold as usual while the worker runs. */
        c->do_seek = s->cur_dec.mp3_seek_index_attempted;
    } else if (!c->do_seek && mp3_seek_deferred &&
               mp3_seek_deferred_generation == s->cur_generation &&
               !mp3_index_worker_active && !s->cur_dec.mp3_seek_index_attempted &&
               mp3_needs_seek_index(&s->cur_dec)) {
        uint64_t retry_deferred_frame = mp3_seek_deferred_frame;
        request_mp3_seek_index_locked(&s->cur_dec, s->cur_path_local, s->cur_generation);
        if (s->cur_dec.mp3_seek_index_attempted) {
            /* Same give-up-must-not-drop-the-seek fix as above, for
             * the ongoing-retry path rather than the just-deferred
             * one. */
            c->do_seek = true;
            c->seek_frame = retry_deferred_frame;
        }
    } else if (!c->do_seek && !mp3_seek_deferred && !s->cur_dec.mp3_seek_index_attempted &&
               !s->cur_dec.mp3_seek_points && mp3_needs_seek_index(&s->cur_dec)) {
        /* Eager (non-blocking) retry for the proactive request made
         * at track-open/promotion time: that single attempt no-ops
         * rather than queuing a second job if the previous track's
         * worker or unconsumed result was still occupying the one
         * scan slot (request_mp3_seek_index_locked()'s own busy
         * guard). Retrying here every chunk until it actually
         * queues a job, or attempted/points become set, costs only
         * a few field checks under a mutex already held. */
        request_mp3_seek_index_locked(&s->cur_dec, s->cur_path_local, s->cur_generation);
    }
}

/* Snapshots the rest of the chunk's inputs and the queued next track. Enters
 * and returns locked. */
static void chunk_snapshot_next_locked(playback_session_t * s, chunk_cmd_t * c) {
    c->hold_for_mp3_seek = mp3_seek_deferred &&
                             mp3_seek_deferred_generation == s->cur_generation &&
                             !c->do_seek;
    c->xfade_on = crossfade_enabled && !stretch_active(s->tempo_rate, s->tempo_pitch) &&
                    !stretch_active(c->wanted_speed, c->wanted_pitch) && !path_stretched_locked(next_path);
    c->vol = volume_gain;
    c->remain_paused = paused;
    c->chunk_frames = low_power_mode ? LOW_POWER_CHUNK_FRAMES : NORMAL_CHUNK_FRAMES;

    /* Phase 3: Stack-buffered owned snapshot of next track metadata.
     * Completely eliminates steady-state heap allocations during playback. */
    /* Only the scalars are initialised: zero-filling the path buffer
     * would cost a PATH_MAX memset per chunk, and path is read only
     * when valid is set. */
    c->staged_next.valid = false;
    c->staged_next.replaygain_linear = 0.0f;
    c->staged_next.replaygain_applied = false;
    c->staged_next.generation = 0;
    if (next_path != NULL) {
        size_t len = strlen(next_path);
        if (len < sizeof(c->staged_next.path)) {
            memcpy(c->staged_next.path, next_path, len + 1);
            c->staged_next.valid = true;
            c->staged_next.replaygain_linear = next_replaygain_linear;
            c->staged_next.replaygain_applied = next_replaygain_applied;
            c->staged_next.generation = next_track_generation;
        }
    }
}

/* Reads this chunk's commands in one locked span, then frees the finished
 * index job after the unlock. Enters and returns unlocked. */
static void chunk_read_commands(playback_session_t * s, chunk_cmd_t * c) {
    pthread_mutex_lock(&audio_mutex);
    chunk_pause_fade_and_wait_locked(s);
    c->do_stop = stop_requested;
    c->do_restart = restart_requested;
    c->do_seek = false;
    c->seek_frame = 0;
    stretch_for_decoder_locked(s->cur_path_local, &s->cur_dec, &c->wanted_speed, &c->wanted_pitch);
    s->tempo_setting_seen = speed_setting_serial;
    chunk_adopt_mp3_index_locked(s, c);
    chunk_resolve_seek_locked(s, c);
    chunk_snapshot_next_locked(s, c);
    pthread_mutex_unlock(&audio_mutex);
    free_mp3_index_job(c->completed_index);
}

#ifndef HOST_BUILD
/* Checks the device format and output target every chunk so mid-track route
 * changes (such as Bluetooth connection/disconnection) take effect
 * immediately, and falls DoP back to PCM when the route refuses it. Enters
 * and returns unlocked. PB_END_TRACK when the fallback fails. */
static pb_step_t chunk_check_output_route(playback_session_t * s, chunk_cmd_t * c) {
    if (!c->hold_for_mp3_seek) {
        bool is_blending = (c->xfade_on && chunk_staged_path(c) != NULL && s->nxt_open && s->nxt_format_matches);
        /* Request S24_LE if both sides of a crossfade are S24_LE-eligible,
         * avoiding unnecessary close+reopen cycles. */
        bool blend_can_be_wide = is_blending && can_use_wide_crossfade(&s->cur_dec, &s->nxt_dec);
        bool use_wide = !stretch_active(s->tempo_rate, s->tempo_pitch) && (blend_can_be_wide || (!is_blending && can_use_wide_path(&s->cur_dec)));
        if (decoder_is_dop(&s->cur_dec) && !ensure_device_dop(s->cur_dec.channels, s->cur_dec.sample_rate)) {
            /* The route left the local DAC, or it refused DoP: carry on
             * converted, from the last frame actually delivered. */
            close_decoder_if_open(&s->nxt_dec, &s->nxt_open);
            s->nxt_format_matches = false;
            unsigned int dop_rate = s->cur_dec.sample_rate;
            if (!dop_fall_back_to_pcm(&s->cur_dec, &s->cur_frames_played_local, s->cur_path_local,
                                      s->cur_replaygain_linear, s->cur_replaygain_applied)) {
                abort_playback(AUDIO_ERROR_DECODER_FAILED, s->cur_generation);
                return PB_END_TRACK;
            }
            if (c->do_seek && dop_rate) c->seek_frame = c->seek_frame * s->cur_dec.sample_rate / dop_rate;
            use_wide = can_use_wide_path(&s->cur_dec);
            s->need_fade_in = true;
        }
        if (!decoder_is_dop(&s->cur_dec)) ensure_device_format(s->cur_dec.channels, s->cur_dec.sample_rate, use_wide);
        /* use_wide is only the REQUEST; audio_output_is_s24_active() (checked
         * right after ensure_device_format() actually ran) is the ground truth
         * -- local hw_params negotiation can fall back to S16_LE.
         * The decode/process/write branch decision below re-derives this same combined check independently
         * rather than trusting this one, since output can be reopened between
         * here and there; this copy only drives the display
         * value. */
        pthread_mutex_lock(&audio_mutex);
        if (current_format_info.valid) {
            current_format_info.output_bit_depth = (use_wide && audio_output_is_s24_active()) ? 24 : 16;
            current_format_info.dsd_native = decoder_is_dop(&s->cur_dec) && audio_output_is_dop_active();
        }
        pthread_mutex_unlock(&audio_mutex);
        /* The snapshot predates a possible reopen (e.g. after a pause): use the gain of the output now open. */
        c->vol = audio_volume_sync_output();
    }
    return PB_PROCEED;
}
#endif

/* Parks the output while an MP3 seek waits for its index. Enters and returns
 * unlocked. */
static void chunk_hold_for_mp3_index(playback_session_t * s) {
    if (!s->mp3_seek_output_held) {
        close_decoder_if_open(&s->nxt_dec, &s->nxt_open);
        s->nxt_format_matches = false;
#ifndef HOST_BUILD
        close_device();
#endif
        s->mp3_seek_output_held = true;
        s->need_fade_in = true;
    }
    /* Worker completion and transport commands signal audio_cond.
     * The timeout only services a delayed transient retry. */
    struct timespec wake;
    clock_gettime(CLOCK_REALTIME, &wake);
    wake.tv_nsec += 100000000L;
    if (wake.tv_nsec >= 1000000000L) {
        wake.tv_sec++;
        wake.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&audio_mutex);
    if (mp3_seek_deferred &&
        mp3_seek_deferred_generation == s->cur_generation &&
        !stop_requested && !restart_requested && !seek_pending &&
        !mp3_index_result)
        pthread_cond_timedwait(&audio_cond, &audio_mutex, &wake);
    pthread_mutex_unlock(&audio_mutex);
}

/* Applies the chunk's seek, or recovers the decoder when it fails. Enters and
 * returns unlocked, with a separate locked span per outcome. PB_END_TRACK when
 * the recovery fails; otherwise PB_NEXT_CHUNK. */
static pb_step_t chunk_apply_seek(playback_session_t * s, chunk_cmd_t * c) {
    /* Check actual decoder seekability at the owner as well as
     * the public API: commands can arrive before the new source
     * has published its format snapshot. */
    if (!s->cur_dec.seekable) {
        DBG_LOG("audio: ignoring seek on nonseekable source (%s)\n",
                safe_path_tail(s->cur_path_local));
        return PB_NEXT_CHUNK;
    }

    /* Smooth seek on the playback-owned decoder. Indexed MP3s
     * reach this point only after their bounded table is ready. */
    if (!c->remain_paused && !stretch_active(s->tempo_rate, s->tempo_pitch) && !s->mp3_seek_output_held && s->cur_open && s->cur_dec.sample_rate > 0) {
        fade_out_for_transition(&s->cur_dec, s->buf_cur, s->cur_replaygain_linear, c->vol, s->cur_path_local);
    }

    close_decoder_if_open(&s->nxt_dec, &s->nxt_open);
    s->nxt_format_matches = false;
    if (c->seek_frame > s->cur_dec.total_frames) c->seek_frame = s->cur_dec.total_frames;
#ifndef HOST_BUILD
    /* After the fade-out: the seek's own silence is not an underrun. */
    audio_output_diag_discontinuity();
#endif
    if (decoder_seek(&s->cur_dec, c->seek_frame)) {
        s->cur_frames_played_local = c->seek_frame;
        ab_pcm_alternate = false;
        peq_note_pcm_discontinuity();
        tempo_drop(&s->tempo, &s->tempo_pending_frames);
        s->tempo_finished = false;
        s->tempo_rate = c->wanted_speed;
        s->tempo_pitch = c->wanted_pitch;
        s->tempo_eof_retries = 0;
        s->tempo_recovery_pending = false;
        pthread_mutex_lock(&audio_mutex);
        frames_played = s->cur_frames_played_local;
        applied_playback_speed = s->tempo_rate;
        applied_playback_pitch = s->tempo_pitch;
        publish_current_format_locked(&s->cur_dec, s->cur_path_local,
            s->cur_replaygain_linear, s->cur_replaygain_applied);
        if (stretch_active(s->tempo_rate, s->tempo_pitch)) current_format_info.output_bit_depth = 16;
        if (mp3_seek_deferred_generation == s->cur_generation)
            finish_mp3_deferred_seek_locked();
        pthread_mutex_unlock(&audio_mutex);
        s->mp3_seek_output_held = c->remain_paused;
        s->need_fade_in = true;
        s->consecutive_decoder_errors = 0;
    } else {
        DBG_LOG("audio: seek to frame %" PRIu64 " failed (%s)\n",
                c->seek_frame, safe_path_tail(s->cur_path_local));
        pthread_mutex_lock(&audio_mutex);
        if (mp3_seek_deferred_generation == s->cur_generation)
            finish_mp3_deferred_seek_locked();
        pthread_mutex_unlock(&audio_mutex);
        /* Some codecs reset internal state before they can know
         * the seek will fail (AAC closes/recreates its handle,
         * Opus moves the demux cursor before discarding). Restore
         * the last confirmed position sequentially so playback
         * never continues through a half-mutated decoder. */
        if (!reopen_decoder_at(&s->cur_dec, s->cur_path_local,
                               s->cur_frames_played_local)) {
            s->cur_open = false;
            abort_playback(AUDIO_ERROR_DECODER_FAILED, s->cur_generation);
            return PB_END_TRACK;
        }
        s->cur_open = true;
        tempo_drop(&s->tempo, &s->tempo_pending_frames);
        s->tempo_finished = false;
        /* The decoder was rebuilt, so the next PCM is not the
         * sample that followed the pre-seek low-pass. */
        ab_pcm_alternate = false;
        peq_note_pcm_discontinuity();
        /* The reopen restored the last delivered source position,
         * so it can commit this tempo without retrying a failed
         * seek or overwriting a newer scoped preference. */
        s->tempo_rate = c->wanted_speed;
        s->tempo_pitch = c->wanted_pitch;
        s->tempo_eof_retries = 0;
        s->tempo_recovery_pending = false;
        pthread_mutex_lock(&audio_mutex);
        applied_playback_speed = s->tempo_rate;
        applied_playback_pitch = s->tempo_pitch;
        publish_current_format_locked(&s->cur_dec, s->cur_path_local,
            s->cur_replaygain_linear, s->cur_replaygain_applied);
        if (stretch_active(s->tempo_rate, s->tempo_pitch)) current_format_info.output_bit_depth = 16;
        pthread_mutex_unlock(&audio_mutex);
        s->mp3_seek_output_held = c->remain_paused;
        s->need_fade_in = true;
        s->consecutive_decoder_errors = 0;
    }
    return PB_NEXT_CHUNK; /* re-check pause/restart state before decoding */
}

/* Gives up on a tempo-stretched chunk: reports the recorded error and ends
 * the track. Enters and returns unlocked. */
static pb_step_t tempo_fail(playback_session_t * s) {
    abort_playback(s->tempo_error, s->cur_generation);
    return PB_END_TRACK;
}

/* Produces and writes one chunk through the tempo stretcher when a playback
 * speed other than 1x is active. Enters and returns unlocked. PB_PROCEED when
 * the track is not stretched or the stretcher is drained (the EOF is then
 * handled by the normal path), PB_NEXT_CHUNK after a chunk or a retry, and
 * PB_END_TRACK on failure. */
static pb_step_t chunk_tempo(playback_session_t * s, chunk_cmd_t * c) {
    if (!stretch_active(s->tempo_rate, s->tempo_pitch) || s->tempo_finished) return PB_PROCEED;
    if (!s->tempo) {
        s->tempo = audio_tempo_create(s->cur_dec.sample_rate, s->cur_dec.channels,
                                   s->tempo_rate, s->tempo_pitch, s->cur_frames_played_local);
        if (!s->tempo) return tempo_fail(s);
        pthread_mutex_lock(&audio_mutex);
        applied_playback_speed = (float) s->tempo_rate;
        applied_playback_pitch = s->tempo_pitch;
        current_format_info.output_bit_depth = 16;
        pthread_mutex_unlock(&audio_mutex);
    }
    bool prepared = s->tempo_pending_frames != 0;
    size_t output_frames = prepared ? s->tempo_pending_frames :
        audio_tempo_read(s->tempo, s->buf_cur, (size_t) c->chunk_frames);
    if (!output_frames && !audio_tempo_drained(s->tempo)) {
        decoder_read_result_t input = decoder_read_s16(&s->cur_dec, c->chunk_frames, s->buf_next);
        if (input.status == DECODER_READ_FATAL_ERROR) return tempo_fail(s);
        if (input.frames) {
            if (!audio_tempo_feed(s->tempo, s->buf_next, (size_t) input.frames)) return tempo_fail(s);
            s->consecutive_decoder_errors = 0;
        } else if (input.status != DECODER_READ_EOF) {
            if (++s->consecutive_decoder_errors >= 12) return tempo_fail(s);
            usleep(1000);
            return PB_NEXT_CHUNK;
        }
        if (input.status == DECODER_READ_EOF && !audio_tempo_flush(s->tempo)) return tempo_fail(s);
        output_frames = audio_tempo_read(s->tempo, s->buf_cur, (size_t) c->chunk_frames);
    }
    if (!output_frames && audio_tempo_drained(s->tempo)) {
        uint64_t fed = audio_tempo_source_fed(s->tempo);
        if (is_premature_eof(fed, s->cur_dec.total_frames, false)) {
            /* Recover from the delivered source position. Never
             * emit recovered decoder frames through the 1x path. */
            if (++s->tempo_eof_retries >= 3) return tempo_fail(s);
            tempo_drop(&s->tempo, &s->tempo_pending_frames);
            if (!reopen_decoder_at(&s->cur_dec, s->cur_path_local, s->cur_frames_played_local)) {
                s->cur_open = false;
                return tempo_fail(s);
            }
            s->tempo_recovery_pending = true;
            return PB_NEXT_CHUNK;
        }
        s->cur_frames_played_local = fed;
        tempo_drop(&s->tempo, &s->tempo_pending_frames);
        s->tempo_finished = true;
        publish_frames_played(s->cur_frames_played_local);
        /* Inject EOF below; decoder EOF must not be read again or
         * trigger a second un-stretched recovery path. */
    } else if (output_frames) {
        if (!prepared) {
            apply_gain(s->buf_cur, output_frames * s->cur_dec.channels, s->cur_replaygain_linear);
            peq_process(s->buf_cur, output_frames, (int) s->cur_dec.channels, s->cur_dec.sample_rate);
            apply_gain(s->buf_cur, output_frames * s->cur_dec.channels, c->vol);
            if (s->need_fade_in) {
                fade_in_s16(s->buf_cur, output_frames, s->cur_dec.channels, s->cur_dec.sample_rate);
                s->need_fade_in = false;
            }
        }
        uint64_t delivered = output_frames;
#ifndef HOST_BUILD
        write_result_t result = write_device_with_retry(s->buf_cur, output_frames, c->vol,
            s->cur_dec.channels, s->cur_dec.sample_rate, s->cur_path_local, &delivered);
#else
        write_device(s->buf_cur, output_frames, s->cur_dec.channels);
#endif
        s->cur_frames_played_local = audio_tempo_advance(s->tempo, (size_t) delivered,
                                                     delivered == output_frames);
        publish_frames_played(s->cur_frames_played_local);
#ifndef HOST_BUILD
        if (result == WRITE_RESULT_FAILED) {
            s->tempo_error = AUDIO_ERROR_OUTPUT_FAILED;
            return tempo_fail(s);
        }
#endif
        /* Bound retries for one stalled EOF, but let a long track
         * recover from later independent read hiccups. Only real
         * output after a recovery advances the retry budget. */
        if (s->tempo_recovery_pending && delivered > 0) {
            s->tempo_eof_retries = 0;
            s->tempo_recovery_pending = false;
        }
        s->tempo_pending_frames = output_frames - (size_t) delivered;
        if (s->tempo_pending_frames)
            memmove(s->buf_cur, s->buf_cur + delivered * s->cur_dec.channels,
                s->tempo_pending_frames * s->cur_dec.channels * sizeof(*s->buf_cur));
        return PB_NEXT_CHUNK;
    } else return PB_NEXT_CHUNK;
    return PB_PROCEED;
}

/* The playback loop of one started track: one iteration per chunk. */
static void session_play_track(playback_session_t * s) {
    for (;;) {
        decoder_claim_readahead(&s->cur_dec); /* a flag test once claimed */
        tempo_sync_generation(s);
        ab_switch_housekeeping(s);
        chunk_cmd_t c;
        chunk_read_commands(s, &c);
        /* The next track was replaced after this one was opened for the blend. */
        if (s->nxt_open && s->nxt_generation != c.staged_next.generation) close_next(s);

#ifndef HOST_BUILD
        if (chunk_check_output_route(s, &c) == PB_END_TRACK) break;
#endif

        if (c.do_restart || c.do_stop) {
            /* Phase 4: Controlled transition ramp-down on manual stop/restart */
            if (!stretch_active(s->tempo_rate, s->tempo_pitch) && !s->mp3_seek_output_held && s->cur_open && s->cur_dec.sample_rate > 0) {
                fade_out_for_transition(&s->cur_dec, s->buf_cur, s->cur_replaygain_linear, c.vol, s->cur_path_local);
            }
            if (c.do_restart) s->should_restart = true;
            if (c.do_stop) s->was_stopped = true;
            break;
        }

        if (c.hold_for_mp3_seek) {
            chunk_hold_for_mp3_index(s);
            continue;
        }

        /* A permanent failure or exhausted transient retry resumes from
         * the confirmed decoder cursor, with the same fade-in used after
         * a successful seek. */
        if (c.remain_paused && !c.do_seek)
            continue;
        if (s->mp3_seek_output_held && !c.do_seek)
            s->mp3_seek_output_held = false;

        if (c.do_seek) {
            if (chunk_apply_seek(s, &c) == PB_END_TRACK) break;
            continue;
        }

        {
            pb_step_t step = chunk_tempo(s, &c);
            if (step == PB_END_TRACK) break;
            if (step == PB_NEXT_CHUNK) continue;
        }

        blend_window_t b;
        blend_prepare(s, &c, &b);

        if (b.in_blend_window && s->nxt_open && s->nxt_format_matches) {
            pb_step_t step;
#ifndef HOST_BUILD
            if (can_use_wide_crossfade(&s->cur_dec, &s->nxt_dec) && audio_output_is_s24_active())
                step = crossfade_chunk_wide(s, &c, &b);
            else
#endif
                step = crossfade_chunk_s16(s, &c, &b);
            if (step == PB_END_TRACK) break;
            if (step == PB_PROCEED) crossfade_promote_next(s, &c);
            continue;
        }

        /* Not blending (crossfade off, not yet near the end, or the next
         * track's format doesn't match) -- plain single-source playback. */
#ifndef HOST_BUILD
        /* can_use_wide_path() alone is source-side eligibility only --
         * whether the device is ACTUALLY open as S24_LE right now
         * can differ when hw_params negotiation failed. Checking audio_output_is_s24_active() as well
         * here, at the single point that decides whether this whole
         * chunk decodes/processes/writes through the s32 path, means a
         * stale or failed wide-path prediction falls through to the
         * ordinary s16 path below instead of reaching
         * audio_output_write_s24(), which would otherwise correctly
         * refuse the write (audio_output_is_s24_active() false) and
         * exhaust this chunk's retry budget into a hard playback failure. */
        bool dop_chunk = decoder_is_dop(&s->cur_dec);
        /* DoP frames never take the s16 path; the next chunk's output
         * check falls back to PCM if the DoP stream is gone. */
        if (dop_chunk && !audio_output_is_dop_active()) continue;
        if (!s->tempo_finished && (dop_chunk || (can_use_wide_path(&s->cur_dec) && audio_output_is_s24_active()))) {
            if (plain_chunk_wide(s, &c, dop_chunk) == PB_END_TRACK) break;
        } else
#endif
        {
            if (plain_chunk_s16(s, &c) == PB_END_TRACK) break;
        }
    }
}

#ifndef SCHED_RESET_ON_FORK
#define SCHED_RESET_ON_FORK 0x40000000 /* glibc hides it without _GNU_SOURCE */
#endif

/* SCHED_FIFO 45, below the kernel's IRQ threads (50). Under memory pressure
 * the kernel woke a nice -15 thread too late for the ALSA buffer: on the R1
 * the 32/384 WAV stall test went from 11-18 underruns to 0. A busy loop here
 * cannot starve normal threads completely: the kernel keeps 5% of each second
 * for them (sched_rt_runtime_us). Locks it shares with the UI are no worse
 * than at nice -15, since waiting for a lock was never helped by priority.
 * Threads and processes it starts begin at normal priority (RESET_ON_FORK);
 * HTTP connects drop real-time themselves (http_stream.c open_response).
 * When real-time is refused (unprivileged host build) nice -15 stays, if
 * allowed. */
static void raise_audio_thread_priority(void) {
    (void) nice(-15);
    struct sched_param param = { .sched_priority = 45 };
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO | SCHED_RESET_ON_FORK, &param);
    if (rc != 0) DB_LOG("audio", "real-time priority refused (%s), staying at nice -15", strerror(rc));
}

static void * audio_thread_func(void * arg) {
    (void) arg;
    set_worker_thread_name("audio");
    install_thread_crash_altstack(); /* see its own comment (main.c) */
    raise_audio_thread_priority();

    playback_session_t session = {
        .tempo_rate = 1.0,
        .tempo_pitch = 1.0,
        .tempo_error = AUDIO_ERROR_DECODER_FAILED,
        .cur_replaygain_linear = 1.0f,
        .nxt_replaygain_linear_local = 1.0f,
    };
    playback_session_t * s = &session;

#ifndef HOST_BUILD
    /* File-scope statics so the eligibility gates can verify allocation.
     * A missing primary buffer disables all wide playback; missing optional
     * blend buffers disable only wide crossfade. */
    buf_cur_s32 = malloc((size_t) MAX_CHUNK_FRAMES * MAX_CHANNELS * sizeof(int32_t));
    /* Only used for a wide (both-sides-S24_LE) crossfade blend -- see
     * mix_crossfade_s32()'s own caller below. Idle the rest of the time,
     * same as buf_cur_s32 is idle outside the plain wide-playback path. */
    buf_next_s32 = malloc((size_t) MAX_CHUNK_FRAMES * MAX_CHANNELS * sizeof(int32_t));
    buf_out_s32 = malloc((size_t) MAX_CHUNK_FRAMES * MAX_CHANNELS * sizeof(int32_t));
#endif

#ifndef HOST_BUILD
    /* Prime the ALSA audio device open-and-close once on startup so the codec
     * driver enters a safe low-power bias state, preventing jack insertion/removal pops
     * before the first track plays. */
    if (ensure_device(2, 44100)) close_device();
#endif

    for (;;) {
        tempo_drop(&s->tempo, &s->tempo_pending_frames);
        s->tempo_finished = false;
        startup_request_t req;
        session_wait_for_request(s, &req);
        /* Allocate for a request so failure reaches the UI through fail_startup,
         * and a later request can retry without losing the worker. */
        if (!s->buf_cur) {
            s->buf_cur = malloc((size_t) MAX_CHUNK_FRAMES * MAX_CHANNELS * sizeof(int16_t));
            s->buf_next = malloc((size_t) MAX_CHUNK_FRAMES * MAX_CHANNELS * sizeof(int16_t));
            s->buf_out = malloc((size_t) MAX_CHUNK_FRAMES * MAX_CHANNELS * sizeof(int16_t));
            if (!s->buf_cur || !s->buf_next || !s->buf_out) {
                fprintf(stderr, "audio: playback buffer allocation failed\n");
                free(s->buf_cur);
                free(s->buf_next);
                free(s->buf_out);
                s->buf_cur = s->buf_next = s->buf_out = NULL;
                fail_startup(s->cur_generation, AUDIO_ERROR_OUTPUT_FAILED);
                continue;
            }
        }
        if (!session_start_track(s, &req)) continue;

        session_play_track(s);
        session_after_track_loop(s);

        if (s->should_restart) continue; /* reopen at the top of the outer loop */

        session_end_track(s);
    }
    return NULL;
}

void audio_init(void) {
#ifdef HOST_BUILD
    SDL_InitSubSystem(SDL_INIT_AUDIO);
#endif
    peq_init();

    if (!thread_started) {
        thread_started = true;
        ra_start();
        /* HE-AAC v2 playback is ~85 KiB, and a crossfade keeps two decoders. */
        enum { AUDIO_THREAD_STACK_SIZE = 512 * 1024 };
        pthread_attr_t attr;
        pthread_attr_t * attr_ptr = NULL;
        bool attr_initialized = pthread_attr_init(&attr) == 0;
        if (attr_initialized &&
            pthread_attr_setstacksize(&attr, AUDIO_THREAD_STACK_SIZE) == 0)
            attr_ptr = &attr;
        pthread_create(&audio_thread, attr_ptr, audio_thread_func, NULL);
        if (attr_initialized) pthread_attr_destroy(&attr);
    }
}
