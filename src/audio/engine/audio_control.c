/* What the rest of the player calls: play, pause, seek, stop, and what is
 * playing. Every call only leaves a request for the playback thread in audio.c. */
#include "audio_playback_internal.h"
#include "audio_dsp.h"
#include "../../library/remote/remote_track.h"

#include <stdlib.h>

static uint64_t stopped_startup_generation;
static bool stopped_startup_generation_valid;

static void play_file_request(const char * path, double start_seconds,
                         bool has_replaygain, double replaygain_gain_db,
                         bool has_replaygain_peak, double replaygain_peak, bool read_tags, int gain_mode) {
    pthread_mutex_lock(&audio_mutex);
    http_stream_cancel_generation(playback_generation);
    ab_switch_clear_locked();
    free(restart_path);
    restart_path = strdup(path);
    restart_read_replaygain = read_tags;
    restart_replaygain_mode = gain_mode;
    startup_pending = true;
    startup_paused = false;
    startup_metadata_ready = false;
    stopped_startup_generation_valid = false;
    restart_start_seconds = start_seconds;
    restart_replaygain_linear = (float) replaygain_to_linear(has_replaygain, replaygain_gain_db, has_replaygain_peak, replaygain_peak);
    restart_replaygain_applied = has_replaygain;
    free(next_path);
    next_path = NULL; /* the caller re-arms this via audio_set_next_track() right after */
    next_track_generation++;
    restart_requested = true;
    stop_requested = false;
    paused = false;
    track_finished = false;
    track_advanced = false;
    last_playback_error = AUDIO_ERROR_NONE;
    last_playback_error_generation = 0;
    ab_loop_enabled = false;
    playback_generation++;
    remote_track_stream_begin_playback(path, playback_generation);
    atomic_store_explicit(&mp3_index_active_generation, (unsigned int) playback_generation, memory_order_relaxed);
    atomic_store_explicit(&mp3_index_stop_flag, false, memory_order_relaxed);
    finish_mp3_deferred_seek_locked();
    seek_pending = false;
    free(active_path);
    active_path = strdup(path);
    clear_current_format_locked();
    pthread_cond_broadcast(&audio_cond);
    pthread_mutex_unlock(&audio_mutex);
}

void audio_play_file_at(const char * path, double start_seconds,
                         bool has_replaygain, double replaygain_gain_db,
                         bool has_replaygain_peak, double replaygain_peak) {
    play_file_request(path, start_seconds, has_replaygain, replaygain_gain_db,
                      has_replaygain_peak, replaygain_peak, false, 0);
}
void audio_play_file_at_with_replaygain_mode(const char * path, double start_seconds, int mode) {
    play_file_request(path, start_seconds, false, 0.0, false, 0.0, true, mode);
}

audio_track_metadata_wait_result_t audio_wait_track_metadata(uint64_t generation,
                                                              track_metadata_t * out) {
    if (!out) return AUDIO_TRACK_METADATA_REPLACED;
    pthread_mutex_lock(&audio_mutex);
    while (playback_generation == generation && startup_pending && !stop_requested &&
           !startup_metadata_ready)
        pthread_cond_wait(&audio_cond, &audio_mutex);
    audio_track_metadata_wait_result_t result;
    if (playback_generation == generation && !stop_requested &&
        startup_metadata_ready && startup_metadata_generation == generation) {
        *out = startup_metadata;
        result = AUDIO_TRACK_METADATA_READY;
    } else {
        memset(out, 0, sizeof(*out));
        result = ((stop_requested && playback_generation == generation) || (stopped_startup_generation_valid &&
                  stopped_startup_generation == generation))
            ? AUDIO_TRACK_METADATA_STOPPED : AUDIO_TRACK_METADATA_REPLACED;
    }
    pthread_mutex_unlock(&audio_mutex);
    return result;
}

static bool set_next_track(const char * path, bool has_replaygain, double replaygain_gain_db,
                           bool has_replaygain_peak, double replaygain_peak, bool guarded, uint64_t generation) {
    pthread_mutex_lock(&audio_mutex);
    if (guarded && (playback_generation != generation || stop_requested)) {
        pthread_mutex_unlock(&audio_mutex);
        return false;
    }
    float gain = (float) replaygain_to_linear(has_replaygain, replaygain_gain_db, has_replaygain_peak, replaygain_peak);
    /* Queueing the same track again must not cut a blend with it short. */
    if (path && next_path && strcmp(path, next_path) == 0 && gain == next_replaygain_linear &&
        has_replaygain == next_replaygain_applied) {
        pthread_mutex_unlock(&audio_mutex);
        return true;
    }
    free(next_path);
    next_path = path ? strdup(path) : NULL;
    next_replaygain_linear = gain;
    next_replaygain_applied = has_replaygain;
    /* Increment generation so any in-flight snapshot the playback thread
     * already took (for a crossfade prefetch) is detected as stale and
     * discarded when the blend window arrives. */
    next_track_generation++;
    pthread_mutex_unlock(&audio_mutex);
    return true;
}

void audio_set_next_track(const char * path, bool has_replaygain, double gain,
                           bool has_peak, double peak) {
    set_next_track(path, has_replaygain, gain, has_peak, peak, false, 0);
}
bool audio_set_next_track_for_generation(const char * path, bool has_replaygain, double gain,
                           bool has_peak, double peak, uint64_t generation) {
    return set_next_track(path, has_replaygain, gain, has_peak, peak, true, generation);
}

bool audio_set_playback_speed(const char * directory, double speed, double pitch) {
    if (!isfinite(speed) || speed < 0.5 || speed > 2.0 ||
        !isfinite(pitch) || pitch < 0.5 || pitch > 2.0) return false;
    directory = speed_normalize_path(directory);
    if ((!directory && stretch_active(speed, pitch)) || (directory && (directory[0] != '/' || strlen(directory) >= sizeof(speed_directory)))) return false;
    char normalized[sizeof(speed_directory)];
    snprintf(normalized, sizeof(normalized), "%s", directory ? directory : "");
    size_t length = strlen(normalized);
    while (length > 1 && normalized[length - 1] == '/') normalized[--length] = '\0';
    if (directory && (length <= 1 || strstr(normalized, "/../") || strstr(normalized, "/./") ||
        (length >= 3 && strcmp(normalized + length - 3, "/..") == 0))) return false;
    directory = directory ? normalized : NULL;
    pthread_mutex_lock(&audio_mutex);
    /* Unsupported active formats reject a changed tempo, rather than claiming
     * to apply it. The persisted preference can still apply to the next book. */
    if (stretch_active(speed, pitch) && have_current && current_format_info.valid && directory) {
        size_t n = strlen(directory);
        const char * active = speed_normalize_path(active_path);
        if (active && strncmp(active, directory, n) == 0 && active[n] == '/' &&
            (current_format_info.is_dsd || current_format_info.is_stream || current_format_info.channels > 2 ||
             current_sample_rate < 8000 || current_sample_rate > 96000)) {
            pthread_mutex_unlock(&audio_mutex);
            return false;
        }
    }
    snprintf(speed_directory, sizeof(speed_directory), "%s", directory ? directory : "");
    ab_switch_clear_locked();
    requested_playback_speed = speed;
    requested_playback_pitch = pitch;
    speed_setting_serial++;
    if (stretch_active(speed, pitch))
        ab_loop_enabled = false;
    pthread_cond_broadcast(&audio_cond);
    pthread_mutex_unlock(&audio_mutex);
    return true;
}
double audio_get_playback_speed(void) {
    pthread_mutex_lock(&audio_mutex);
    double speed = have_current ? applied_playback_speed : 1.0;
    pthread_mutex_unlock(&audio_mutex);
    return speed;
}

double audio_get_playback_pitch(void) {
    pthread_mutex_lock(&audio_mutex);
    double pitch = have_current ? applied_playback_pitch : 1.0;
    pthread_mutex_unlock(&audio_mutex);
    return pitch;
}

void audio_set_crossfade_enabled(bool enabled) {
    pthread_mutex_lock(&audio_mutex);
    if (enabled)
        ab_switch_clear_locked();
    crossfade_enabled = enabled;
    if (enabled)
        ab_loop_enabled = false;
    pthread_mutex_unlock(&audio_mutex);
}

bool audio_set_ab_loop(double start_seconds, double end_seconds) {
    if (!isfinite(start_seconds) || !isfinite(end_seconds) ||
        start_seconds < 0.0 || end_seconds <= start_seconds)
        return false;
    pthread_mutex_lock(&audio_mutex);
    bool supported =
        have_current && current_format_info.valid &&
        !current_format_info.is_stream && !current_format_info.is_dsd &&
        current_format_info.source_bit_depth > 0 &&
        current_format_info.source_bit_depth <= 16 && current_sample_rate > 0 &&
        current_total_frames > 0 && !ab_switch_requested && playback_plain_1x_locked() &&
        (current_format_info.codec == AUDIO_CODEC_FLAC ||
         current_format_info.codec == AUDIO_CODEC_PCM);
    double duration = current_sample_rate ? (double)current_total_frames /
                                                (double)current_sample_rate
                                          : 0.0;
    uint64_t start_frame, end_frame;
    if (!supported || end_seconds > duration ||
        !audio_ab_loop_frames(start_seconds, end_seconds, current_sample_rate,
                              current_total_frames, &start_frame, &end_frame)) {
        pthread_mutex_unlock(&audio_mutex);
        return false;
    }
    ab_loop_start_seconds = start_seconds;
    ab_loop_end_seconds = end_seconds;
    ab_loop_generation = playback_generation;
    ab_loop_enabled = true;
    pthread_cond_broadcast(&audio_cond);
    pthread_mutex_unlock(&audio_mutex);
    return true;
}

void audio_clear_ab_loop(void) {
    pthread_mutex_lock(&audio_mutex);
    ab_loop_enabled = false;
    pthread_cond_broadcast(&audio_cond);
    pthread_mutex_unlock(&audio_mutex);
}

bool audio_get_ab_loop(double * start_seconds, double * end_seconds) {
    if (!start_seconds || !end_seconds)
        return false;
    pthread_mutex_lock(&audio_mutex);
    bool enabled = ab_loop_enabled && ab_loop_generation == playback_generation;
    if (enabled) {
        *start_seconds = ab_loop_start_seconds;
        *end_seconds = ab_loop_end_seconds;
    } else {
        *start_seconds = 0.0;
        *end_seconds = 0.0;
    }
    pthread_mutex_unlock(&audio_mutex);
    return enabled;
}

void audio_set_low_power_mode(bool enabled) {
    pthread_mutex_lock(&audio_mutex);
    low_power_mode = enabled;
    pthread_mutex_unlock(&audio_mutex);
}

void audio_set_bt_output(bool enabled) {
#ifndef HOST_BUILD
    /* No lock: audio_output.c's own bt_requested flag is only ever read by
     * whichever single thread currently owns the output device (this
     * app's own playback thread, or usb_dac_bridge.c's bridge thread --
     * see audio_output.h's own comment on why only one is ever active at
     * a time) -- a stale read here just means the output switch lands on
     * the next audio_output_ensure() call instead of immediately, not a
     * correctness bug. */
    audio_output_set_bt_requested(enabled);
#else
    (void) enabled; /* host build has no Bluetooth output path -- SDL only */
#endif
}

void audio_set_usb_output(bool enabled, const char * alsa_device) {
#ifndef HOST_BUILD
    /* Same no-lock reasoning as audio_set_bt_output() right above. */
    audio_output_set_usb_requested(enabled, alsa_device);
#else
    (void) enabled;
    (void) alsa_device; /* host build has no USB audio-host output path -- SDL only
                      */
#endif
}

void audio_toggle_pause(void) {
    pthread_mutex_lock(&audio_mutex);
    if ((!have_current && !startup_pending) || stop_requested) {
        pthread_mutex_unlock(&audio_mutex);
        return;
    }
    if (startup_pending) startup_paused = !startup_paused;
    else paused = !paused;
    bool now_paused = startup_pending ? startup_paused : paused;
    if (now_paused) {
        ab_switch_clear_locked();
        ab_loop_enabled = false;
    }
    pthread_cond_broadcast(&audio_cond);
    pthread_mutex_unlock(&audio_mutex);

#ifdef HOST_BUILD
    if (sdl_dev != 0) {
        SDL_PauseAudioDevice(sdl_dev, now_paused ? 1 : 0);
    }
#else
    (void) now_paused;
#endif
}

void audio_stop(void) {
    pthread_mutex_lock(&audio_mutex);
    http_stream_cancel_generation(playback_generation);
    ab_switch_clear_locked();
    ab_loop_enabled = false;
    stop_requested = true;
    if (startup_pending) {
        /* Cancel both a queued restart and a consumed request still reading
         * tags/opening its decoder. Preserve the generation of established
         * playback so its final resume checkpoint remains usable. */
        stopped_startup_generation = playback_generation;
        stopped_startup_generation_valid = true;
        ++playback_generation;
        restart_requested = false;
        free(restart_path);
        restart_path = NULL;
    }
    startup_pending = false;
    atomic_store_explicit(&mp3_index_stop_flag, true, memory_order_relaxed);
    pthread_cond_broadcast(&audio_cond);
    remote_track_stream_cancel_all();
    pthread_mutex_unlock(&audio_mutex);
}

bool audio_is_idle(void) {
    pthread_mutex_lock(&audio_mutex);
    bool idle = !have_current && !startup_pending && !stop_requested && !restart_requested &&
        !atomic_load_explicit(&local_output_active, memory_order_acquire);
    pthread_mutex_unlock(&audio_mutex);
    return idle;
}

bool audio_is_playing(void) {
    pthread_mutex_lock(&audio_mutex);
    bool result = !stop_requested && (startup_pending ? !startup_paused : have_current && !paused);
    pthread_mutex_unlock(&audio_mutex);
    return result;
}

bool audio_is_paused(void) {
    pthread_mutex_lock(&audio_mutex);
    bool result = !stop_requested && (startup_pending ? startup_paused : have_current && paused);
    pthread_mutex_unlock(&audio_mutex);
    return result;
}

/* Publish a coalesced command and wake the playback thread. Always called
 * with audio_mutex held and returns with it unlocked. */
static void finish_seek_request_and_unlock(void) {
    ab_switch_clear_locked();
    seek_pending = true;
    pthread_cond_broadcast(&audio_cond);
    pthread_mutex_unlock(&audio_mutex);
}

static void request_seek_and_unlock(uint64_t frame) {
    if (frame > current_total_frames) frame = current_total_frames;
    seek_pending_frame = frame;
    seek_pending_is_percent = false;
    seek_pending_playback_generation = playback_generation;
    finish_seek_request_and_unlock();
}

void audio_seek(double seconds) {
    if (!isfinite(seconds)) return;
    pthread_mutex_lock(&audio_mutex);
    if (!have_current || current_sample_rate == 0 || current_total_frames == 0 || !active_path ||
        (current_format_info.valid && !current_format_info.seekable)) {
        pthread_mutex_unlock(&audio_mutex);
        return;
    }
    if (seconds < 0.0) seconds = 0.0;
    double duration = (double) current_total_frames / (double) current_sample_rate;
    if (seconds > duration) seconds = duration;
    uint64_t frame = (uint64_t) (seconds * (double) current_sample_rate);
    ab_loop_enabled = false;
    request_seek_and_unlock(frame);
}

/* Seeks to a percentage of the currently playing track. Stores the percentage
 * alongside playback_generation so the audio thread converts it using the
 * correct decoder metadata for that generation. */
void audio_seek_percent(double percent) {
    if (!isfinite(percent)) return;
    pthread_mutex_lock(&audio_mutex);
    if (!active_path || (current_format_info.valid && !current_format_info.seekable)) {
        pthread_mutex_unlock(&audio_mutex);
        return;
    }
    if (percent < 0.0) percent = 0.0;
    if (percent > 100.0) percent = 100.0;
    seek_pending_percent = percent;
    seek_pending_is_percent = true;
    seek_pending_playback_generation = playback_generation;
    ab_loop_enabled = false;
    finish_seek_request_and_unlock();
}

double audio_get_position_seconds(void) {
    pthread_mutex_lock(&audio_mutex);
    double result = (current_sample_rate != 0)
        ? (double) frames_played / (double) current_sample_rate
        : 0.0;
    pthread_mutex_unlock(&audio_mutex);
    return result;
}

double audio_get_resume_position_seconds(void) {
    pthread_mutex_lock(&audio_mutex);
    double result;
    if (mp3_seek_deferred && mp3_seek_deferred_generation == playback_generation &&
        mp3_seek_deferred_sample_rate > 0) {
        result = (double) mp3_seek_deferred_frame /
                 (double) mp3_seek_deferred_sample_rate;
    } else if (counter_generation != playback_generation) {
        /* A newer request owns this generation while its decoder is still
         * opening. Do not leak the prior track's frame counter to resume
         * callers; report that request's sanitized initial checkpoint. */
        result = isfinite(restart_start_seconds) && restart_start_seconds >= 0.0
            ? restart_start_seconds : 0.0;
    } else {
        result = current_sample_rate != 0
            ? (double) frames_played / (double) current_sample_rate : 0.0;
    }
    pthread_mutex_unlock(&audio_mutex);
    return result;
}

double audio_get_duration_seconds(void) {
    pthread_mutex_lock(&audio_mutex);
    double result = (current_sample_rate != 0)
        ? (double) current_total_frames / (double) current_sample_rate
        : 0.0;
    pthread_mutex_unlock(&audio_mutex);
    return result;
}

bool audio_get_playback_progress(const char * expected_path, audio_playback_progress_t * out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!expected_path) return false;

    pthread_mutex_lock(&audio_mutex);
    bool terminal = playback_progress_state == AUDIO_PLAYBACK_PROGRESS_NATURAL_EOF ||
                    playback_progress_state == AUDIO_PLAYBACK_PROGRESS_MANUAL_STOP;
    bool valid = active_path && strcmp(active_path, expected_path) == 0 &&
                 counter_generation == playback_generation && current_sample_rate > 0 &&
                 !(mp3_seek_deferred && mp3_seek_deferred_generation == playback_generation) &&
                 ((playback_progress_state == AUDIO_PLAYBACK_PROGRESS_ACTIVE && have_current) ||
                  (terminal && !have_current));
    if (valid) {
        out->position_seconds = (double) frames_played / (double) current_sample_rate;
        out->duration_seconds = (double) current_total_frames / (double) current_sample_rate;
        out->is_playing = have_current && !stop_requested && !paused;
        out->is_paused = have_current && !stop_requested && paused;
        out->state = playback_progress_state;
        out->generation = counter_generation;
    }
    pthread_mutex_unlock(&audio_mutex);
    return valid;
}

unsigned int audio_get_sample_rate(void) {
    pthread_mutex_lock(&audio_mutex);
    unsigned int result = current_sample_rate;
    pthread_mutex_unlock(&audio_mutex);
    return result;
}

bool audio_get_current_format_info(audio_current_format_info_t * out) {
    if (!out) return false;
    pthread_mutex_lock(&audio_mutex);
    bool valid = have_current && current_format_info.valid;
    if (valid) {
        *out = current_format_info;
        out->software_volume_gain = (double) volume_gain;
        out->playback_speed = applied_playback_speed;
        out->playback_pitch = applied_playback_pitch;
        out->crossfade_enabled = crossfade_enabled;
    }
    else memset(out, 0, sizeof(*out));
    pthread_mutex_unlock(&audio_mutex);
    return valid;
}

bool audio_consume_track_finished(void) {
    pthread_mutex_lock(&audio_mutex);
    bool result = track_finished;
    track_finished = false;
    pthread_mutex_unlock(&audio_mutex);
    return result;
}

bool audio_consume_track_advanced(void) {
    pthread_mutex_lock(&audio_mutex);
    bool result = track_advanced;
    track_advanced = false;
    pthread_mutex_unlock(&audio_mutex);
    return result;
}

audio_error_t audio_consume_error_ex(uint64_t * out_generation) {
    pthread_mutex_lock(&audio_mutex);
    audio_error_t err = last_playback_error;
    if (out_generation) *out_generation = last_playback_error_generation;
    last_playback_error = AUDIO_ERROR_NONE;
    last_playback_error_generation = 0;
    pthread_mutex_unlock(&audio_mutex);
    return err;
}

uint64_t audio_get_playback_generation(void) {
    pthread_mutex_lock(&audio_mutex);
    uint64_t gen = playback_generation;
    pthread_mutex_unlock(&audio_mutex);
    return gen;
}
