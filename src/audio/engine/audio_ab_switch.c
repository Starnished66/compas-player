/* Comparing two versions of a track while it plays: the second one is
 * decoded alongside, and the listener switches between them. */
#include "audio_playback_internal.h"
#include "../effects/peq.h"
#include "../../core/process/worker_thread.h"

#include <stdlib.h>

/* A/B MP3 seek-table scans also stop when their comparison epoch is cleared;
 * this independent token must not affect the primary playback index worker. */
static atomic_uint ab_switch_cancel_token = 0;
uint64_t ab_switch_epoch;
uint64_t ab_switch_generation;
ab_switch_job_t * ab_switch_result;
static bool ab_switch_worker_active;
static bool ab_switch_ready;
static bool ab_switch_select_b;

void ab_switch_clear_locked(void) {
    ab_switch_epoch++;
    atomic_fetch_add_explicit(&ab_switch_cancel_token, 1u, memory_order_relaxed);
    ab_switch_requested = false;
    ab_switch_ready = false;
    ab_switch_select_b = false;
}

static bool ab_switch_decoder_supported(const decoder_t * d) {
    bool supported_pcm = d && d->source_bit_depth == 16 &&
           (d->type == DECODER_FLAC || d->type == DECODER_WAV ||
            d->type == DECODER_AIFF || d->type == DECODER_CAF || d->type == DECODER_ALAC);
    /* MP3 has no meaningful encoded sample bit depth. Keep it eligible by
     * codec and its actual finite local PCM frame count instead of assigning
     * a fictitious 16-bit source depth. */
    bool supported_mp3 = d && d->type == DECODER_MP3 && d->source_bit_depth == 0;
    return d && !d->net_stream && d->total_frames && d->sample_rate &&
           d->channels > 0 && d->channels <= MAX_CHANNELS &&
           (supported_pcm || supported_mp3);
}

void ab_switch_free_job(ab_switch_job_t * job) {
    if (!job)
        return;
    if (job->opened)
        decoder_close(&job->decoder);
    free(job->path);
    free(job);
}

static void * ab_switch_prepare_worker(void * opaque) {
    ab_switch_job_t * job = opaque;
    set_worker_thread_name("audio-ab-prepare");
    install_thread_crash_altstack();
    job->opened = decoder_open_for_generation(&job->decoder, job->path, job->generation);
    bool index_ready = true;
    /* A long MP3 needs its reservoir-aware seek table before adoption so
     * the playback thread never has to build an index or brute-force seek. */
    if (job->opened && job->decoder.type == DECODER_MP3 &&
        mp3_needs_seek_index(&job->decoder)) {
        uint64_t interval = (uint64_t) job->decoder.sample_rate * MP3_SEEK_INDEX_INTERVAL_SECONDS;
        uint64_t desired = job->decoder.total_frames / interval;
        if (desired > MP3_SEEK_INDEX_MAX_POINTS) desired = MP3_SEEK_INDEX_MAX_POINTS;
        drmp3_seek_point * points = desired ? calloc((size_t) desired, sizeof(*points)) : NULL;
        drmp3 * scan = malloc(sizeof(*scan));
        bool indexed = false;
        if (points && scan && drmp3_init_file(scan, job->path, NULL)) {
            bool cancelled = false;
            uint64_t index_generation = atomic_load_explicit(&mp3_index_active_generation, memory_order_relaxed);
            mp3_index_cancel_t cancel = { .generation = index_generation,
                                          .token = &ab_switch_cancel_token,
                                          .expected_token = job->cancel_token };
            drmp3_uint32 count = mp3_build_seek_points_cancellable(scan, job->decoder.total_frames,
                                        (drmp3_uint32) desired, points, &cancelled,
                                        mp3_index_cancelled, &cancel);
            if (count && !cancelled && drmp3_bind_seek_table(job->decoder.as.mp3, count, points)) {
                job->decoder.mp3_seek_points = points;
                job->decoder.mp3_seek_point_count = count;
                job->decoder.mp3_seek_index_attempted = true;
                points = NULL;
                indexed = true;
            }
            drmp3_uninit(scan);
        }
        free(scan);
        free(points);
        if (!indexed) index_ready = false;
    }
    bool valid = job->opened && index_ready && ab_switch_decoder_supported(&job->decoder) &&
                 job->decoder.sample_rate == job->rate &&
                 job->decoder.channels == job->channels &&
                 job->decoder.total_frames == job->frames;
    pthread_mutex_lock(&audio_mutex);
    bool current = ab_switch_requested && ab_switch_epoch == job->epoch &&
                   playback_generation == job->generation && !stop_requested &&
                   !restart_requested;
    if (current && valid) {
        ab_switch_result = job;
        job = NULL;
    } else if (current) {
        ab_switch_clear_locked();
    }
    ab_switch_worker_active = false;
    pthread_cond_broadcast(&audio_cond);
    pthread_mutex_unlock(&audio_mutex);
    ab_switch_free_job(job);
    return NULL;
}

bool audio_prepare_ab_switch(const char * path) {
    if (!path || path[0] != '/' || strlen(path) >= 2048)
        return false;
    pthread_mutex_lock(&audio_mutex);
    bool allowed =
        have_current && current_format_info.valid &&
        !current_format_info.is_stream && !current_format_info.is_dsd &&
        ((current_format_info.source_bit_depth == 16 &&
          (current_format_info.codec == AUDIO_CODEC_PCM ||
           current_format_info.codec == AUDIO_CODEC_FLAC)) ||
         (current_format_info.codec == AUDIO_CODEC_MP3 &&
          current_format_info.source_bit_depth == 0)) &&
        current_total_frames && current_sample_rate && !crossfade_enabled &&
        !ab_loop_enabled && !paused && !stretch_active(applied_playback_speed, applied_playback_pitch) &&
        !path_stretched_locked(active_path) && !ab_switch_worker_active &&
        !ab_switch_result;
    if (!allowed) {
        pthread_mutex_unlock(&audio_mutex);
        return false;
    }
    ab_switch_job_t * job = calloc(1, sizeof(*job));
    if (!job) {
        pthread_mutex_unlock(&audio_mutex);
        return false;
    }
    job->path = strdup(path);
    if (!job->path) {
        free(job);
        pthread_mutex_unlock(&audio_mutex);
        return false;
    }
    ab_switch_clear_locked();
    job->epoch = ab_switch_epoch;
    job->cancel_token = atomic_load_explicit(&ab_switch_cancel_token, memory_order_relaxed);
    job->generation = playback_generation;
    job->rate = current_sample_rate;
    job->channels = current_format_info.channels;
    job->frames = current_total_frames;
    ab_switch_generation = playback_generation;
    ab_switch_requested = true;
    ab_switch_worker_active = true;
    pthread_t worker;
    int rc = worker_thread_create(&worker, 256u * 1024u, ab_switch_prepare_worker, job);
    if (rc != 0) {
        ab_switch_worker_active = false;
        ab_switch_clear_locked();
        pthread_mutex_unlock(&audio_mutex);
        ab_switch_free_job(job);
        return false;
    }
    pthread_detach(worker);
    pthread_mutex_unlock(&audio_mutex);
    return true;
}

/* audio_mutex must be held. Active, unpaused, no seek or stop in flight, and
 * neither crossfade nor tempo changes the output. */
bool playback_plain_1x_locked(void) {
    return !stop_requested && !restart_requested && !seek_pending && !paused &&
           !crossfade_enabled && !stretch_active(applied_playback_speed, applied_playback_pitch) &&
           !path_stretched_locked(active_path);
}

bool audio_select_ab_source(bool source_b) {
    pthread_mutex_lock(&audio_mutex);
    bool ready = ab_switch_requested && ab_switch_ready &&
                 ab_switch_generation == playback_generation && playback_plain_1x_locked();
    if (ready)
        ab_switch_select_b = source_b;
    pthread_mutex_unlock(&audio_mutex);
    return ready;
}

void audio_clear_ab_switch(void) {
    pthread_mutex_lock(&audio_mutex);
    ab_switch_clear_locked();
    ab_switch_job_t * pending = ab_switch_result;
    ab_switch_result = NULL;
    pthread_mutex_unlock(&audio_mutex);
    ab_switch_free_job(pending);
}

void audio_get_ab_switch(bool * preparing, bool * ready, bool * source_b) {
    pthread_mutex_lock(&audio_mutex);
    bool current = ab_switch_requested && ab_switch_generation == playback_generation &&
                   playback_plain_1x_locked();
    if (preparing)
        *preparing = current && !ab_switch_ready;
    if (ready)
        *ready = current && ab_switch_ready;
    if (source_b)
        *source_b = current && ab_switch_ready && ab_switch_select_b;
    pthread_mutex_unlock(&audio_mutex);
}

/* Called only before decoding a plain S16 chunk. The alignment seek happens
 * once during adoption, not during selection. A failed/stale candidate has
 * no effect on the primary decoder or its output. */
void ab_switch_adopt(ab_switch_job_t ** active, decoder_t * primary,
                     uint64_t frame, uint64_t generation) {
    pthread_mutex_lock(&audio_mutex);
    ab_switch_job_t * candidate = ab_switch_result;
    ab_switch_result = NULL;
    bool eligible = ab_switch_requested && ab_switch_generation == generation &&
                    !paused && !stop_requested && !restart_requested &&
                    !seek_pending && !crossfade_enabled && !ab_loop_enabled &&
                    !stretch_active(applied_playback_speed, applied_playback_pitch) &&
                    ab_switch_decoder_supported(primary);
    uint64_t epoch = ab_switch_epoch;
    pthread_mutex_unlock(&audio_mutex);
    if (*active && (!eligible || (*active)->epoch != epoch)) {
        ab_switch_free_job(*active);
        *active = NULL;
    }
    if (!candidate)
        return;
    bool aligned = eligible && candidate->epoch == epoch &&
                   candidate->generation == generation &&
                   decoder_seek(&candidate->decoder, frame);
    pthread_mutex_lock(&audio_mutex);
    aligned = aligned && ab_switch_requested && ab_switch_epoch == epoch &&
              playback_generation == generation && !seek_pending && !paused &&
              !stop_requested && !restart_requested && !crossfade_enabled;
    if (aligned)
        ab_switch_ready = true;
    else if (ab_switch_epoch == candidate->epoch)
        ab_switch_clear_locked();
    pthread_mutex_unlock(&audio_mutex);
    if (aligned) {
        ab_switch_free_job(*active);
        *active = candidate;
    } else
        ab_switch_free_job(candidate);
}

/* Edge of an A-B source change. Continuous blocks of the same source keep
 * crossfeed memory; only the switch (or dropping back to the primary) notes
 * a break. The playback thread is the only writer. */
bool ab_pcm_alternate = false;

void ab_pcm_use_primary(void) {
    if (!ab_pcm_alternate) return;
    ab_pcm_alternate = false;
    peq_note_pcm_discontinuity();
}

static void ab_pcm_use_alternate(void) {
    if (ab_pcm_alternate) return;
    ab_pcm_alternate = true;
    peq_note_pcm_discontinuity();
}

void ab_switch_mix_source(ab_switch_job_t ** active, int16_t * primary,
                          int16_t * alternate, uint64_t frames,
                          unsigned channels) {
    if (!*active) {
        ab_pcm_use_primary();
        return;
    }
    if (!frames)
        return;
    decoder_read_result_t r =
        decoder_read_s16(&(*active)->decoder, frames, alternate);
    pthread_mutex_lock(&audio_mutex);
    bool current = ab_switch_requested && ab_switch_ready &&
                   ab_switch_epoch == (*active)->epoch &&
                   playback_generation == (*active)->generation;
    bool valid = current && r.frames == frames && r.status == DECODER_READ_OK;
    bool select_b = valid && ab_switch_select_b;
    if (!valid && current)
        ab_switch_clear_locked();
    pthread_mutex_unlock(&audio_mutex);
    if (!valid) {
        ab_switch_free_job(*active);
        *active = NULL;
        ab_pcm_use_primary();
        return;
    }
    if (select_b) {
        ab_pcm_use_alternate();
        memcpy(primary, alternate, (size_t)frames * channels * sizeof(*primary));
    } else {
        ab_pcm_use_primary();
    }
}
