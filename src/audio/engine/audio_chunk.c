/* Plays one chunk of a track: plain, or blended with the next track. */
#include "audio_playback_internal.h"
#include "audio_dsp.h"
#include "../effects/peq.h"
#include "../../library/remote/remote_track.h"
#include "../../core/system/logging/db_log.h"

#include <stdlib.h>
#include <unistd.h>

#define CROSSFADE_SECONDS 3.0

/* Lets go of the decoder opened for the next track. */
void close_next(playback_session_t * s) {
    close_decoder_if_open(&s->nxt_dec, &s->nxt_open);
    s->nxt_format_matches = false;
}

static bool open_next(playback_session_t * s, const chunk_cmd_t * c) {
    if (!decoder_open_next(&s->nxt_dec, chunk_staged_path(c), s->cur_generation)) return false;
    s->nxt_open = true;
    s->nxt_generation = c->staged_next.generation;
    s->nxt_frames_consumed = 0;
    s->nxt_replaygain_linear_local = c->staged_next.replaygain_linear;
    s->nxt_replaygain_applied_local = c->staged_next.replaygain_applied;
    return true;
}

/* Makes the next track the current one. The caller has closed or kept aside
 * the old decoder and path. audio_mutex must be held. */
static void promote_next_locked(playback_session_t * s, bool device_ok) {
    s->cur_dec = s->nxt_dec;
    s->nxt_open = false;
    s->cur_frames_played_local = s->nxt_frames_consumed;
    s->cur_replaygain_linear = s->nxt_replaygain_linear_local;
    s->cur_replaygain_applied = s->nxt_replaygain_applied_local;
    s->cur_path_local = next_path;
    next_path = NULL;
    diag_track_begin();
    free(active_path);
    active_path = s->cur_path_local ? strdup(s->cur_path_local) : NULL;
    playback_generation++;
    atomic_store_explicit(&mp3_index_active_generation, (unsigned int) playback_generation, memory_order_relaxed);
    atomic_store_explicit(&mp3_index_stop_flag, false, memory_order_relaxed);
    /* A deferred seek belongs to the track that just ended: left set, it would
     * block the new track's own index request and misdirect the retry. */
    finish_mp3_deferred_seek_locked();
    seek_pending = false;
    s->cur_generation = playback_generation;
    remote_track_stream_begin_playback(s->cur_path_local, s->cur_generation);
    current_total_frames = s->cur_dec.total_frames;
    current_sample_rate = s->cur_dec.sample_rate;
    frames_played = s->cur_frames_played_local;
    counter_generation = s->cur_generation;
    track_advanced = true;
    if (!device_ok) {
        abort_playback_locked(AUDIO_ERROR_OUTPUT_FAILED, s->cur_generation);
        return;
    }
    playback_progress_state = current_sample_rate > 0
        ? AUDIO_PLAYBACK_PROGRESS_ACTIVE : AUDIO_PLAYBACK_PROGRESS_NOT_READY;
    publish_current_format_locked(&s->cur_dec, s->cur_path_local,
                                  s->cur_replaygain_linear, s->cur_replaygain_applied);
    if (mp3_needs_seek_index(&s->cur_dec))
        request_mp3_seek_index_locked(&s->cur_dec, s->cur_path_local, s->cur_generation);
}

/* The last steps for samples about to be written: equalizer, volume, and the
 * fade after a start or seek. */
static void finish_chunk_s16(playback_session_t * s, const chunk_cmd_t * c, int16_t * buf, uint64_t frames) {
    unsigned int channels = s->cur_dec.channels;
    peq_process(buf, (size_t) frames, (int) channels, s->cur_dec.sample_rate);
    apply_gain(buf, (size_t) frames * channels, c->vol);
    if (!s->need_fade_in || frames == 0) return;
    fade_in_s16(buf, frames, channels, s->cur_dec.sample_rate);
    s->need_fade_in = false;
}

#ifndef HOST_BUILD
static void finish_chunk_s32(playback_session_t * s, const chunk_cmd_t * c, int32_t * buf, uint64_t frames) {
    unsigned int channels = s->cur_dec.channels;
    peq_process_s32(buf, (size_t) frames, (int) channels, s->cur_dec.sample_rate);
    apply_gain_s32(buf, (size_t) frames * channels, c->vol);
    if (!s->need_fade_in || frames == 0) return;
    fade_in_s32(buf, frames, channels, s->cur_dec.sample_rate);
    s->need_fade_in = false;
}
#endif

/* Bounded reopen+seek recovery after a premature EOF on the current decoder.
 * log_prefix is "" for plain playback or "crossfade " inside the blend window;
 * wide reads S32 into buf, otherwise S16. Returns true when a read produced
 * frames (*r holds it); the caller owns the exhaustion handling. */
static bool reread_after_premature_eof(playback_session_t * s, const char * log_prefix,
                                       bool wide, uint64_t request_frames, void * buf,
                                       decoder_read_result_t * r) {
    for (int dr = 0; dr < 3; dr++) {
        pthread_mutex_lock(&audio_mutex);
        bool abort = stop_requested || restart_requested;
        pthread_mutex_unlock(&audio_mutex);
        if (abort) break;

        DBG_LOG("audio: %spremature EOF at frame %" PRIu64 "/%" PRIu64
                ", reopen attempt %d (%s)\n",
                log_prefix, s->cur_frames_played_local, s->cur_dec.total_frames, dr + 1,
                safe_path_tail(s->cur_path_local));
        usleep(50000); /* 50 ms backoff */

        if (!reopen_decoder_at(&s->cur_dec, s->cur_path_local, s->cur_frames_played_local)) {
            DBG_LOG("audio: %sdecoder reopen failed on attempt %d\n", log_prefix, dr + 1);
            s->cur_open = false; /* dec is now closed */
            continue;
        }
        s->cur_open = true;
#ifndef HOST_BUILD
        *r = wide ? decoder_read_s32(&s->cur_dec, request_frames, (int32_t *) buf)
                  : decoder_read_s16(&s->cur_dec, request_frames, (int16_t *) buf);
#else
        (void) wide;
        *r = decoder_read_s16(&s->cur_dec, request_frames, (int16_t *) buf);
#endif
        if (r->frames > 0) return true;
    }
    return false;
}

/* Failure check for the next decoder's read inside the blend window. */
static bool crossfade_next_read_failed(playback_session_t * s, const chunk_cmd_t * c,
                                       const decoder_read_result_t * r_next) {
    bool nxt_failed = false;

    if (r_next->status == DECODER_READ_FATAL_ERROR || (r_next->status == DECODER_READ_EOF && r_next->frames == 0)) {
        nxt_failed = true;
    } else if (r_next->status == DECODER_READ_RECOVERABLE_ERROR) {
        s->consecutive_nxt_decoder_errors++;
        DBG_LOG("audio: next track recoverable decode error (%u/10) (%s)\n",
                s->consecutive_nxt_decoder_errors, safe_path_tail(chunk_staged_path(c)));
        if (s->consecutive_nxt_decoder_errors >= 10) {
            DBG_LOG("audio: next track consecutive recoverable errors "
                    "exceeded limit, cancelling blend (%s)\n",
                    safe_path_tail(chunk_staged_path(c)));
            nxt_failed = true;
        }
    } else if (r_next->status == DECODER_READ_OK) {
        s->consecutive_nxt_decoder_errors = 0;
    }
    return nxt_failed;
}

/* Status handling for the current decoder's read inside the blend window.
 * PB_END_TRACK: playback was aborted (leave the inner loop); PB_NEXT_CHUNK:
 * retry on the next iteration; PB_PROCEED: *r_cur holds frames to blend. */
static pb_step_t crossfade_cur_status(playback_session_t * s, bool wide, uint64_t want,
                                      uint64_t frames_remaining, void * buf,
                                      decoder_read_result_t * r_cur) {
    if (r_cur->status == DECODER_READ_FATAL_ERROR) {
        DBG_LOG("audio: crossfade fatal decode error (%s)\n", safe_path_tail(s->cur_path_local));
        close_next(s);
        abort_playback(AUDIO_ERROR_DECODER_FAILED, s->cur_generation);
        return PB_END_TRACK;
    }

    /* Handle recoverable decode errors using consecutive error counts,
     * matching the plain-playback retry path rather than prematurely
     * ending the crossfade window. */
    if (r_cur->status == DECODER_READ_RECOVERABLE_ERROR) {
        s->consecutive_decoder_errors++;
        DBG_LOG("audio: crossfade recoverable decode error #%u (%s)\n",
                s->consecutive_decoder_errors, safe_path_tail(s->cur_path_local));
        if (s->consecutive_decoder_errors >= 10) {
            DBG_LOG("audio: crossfade consecutive recoverable errors "
                    "exceeded limit (%s)\n",
                    safe_path_tail(s->cur_path_local));
            close_next(s);
            abort_playback(AUDIO_ERROR_DECODER_FAILED, s->cur_generation);
            return PB_END_TRACK;
        }
        return PB_NEXT_CHUNK;
    } else if (r_cur->status == DECODER_READ_OK) {
        s->consecutive_decoder_errors = 0;
    }

    if (r_cur->frames == 0 && frames_remaining > 0 && r_cur->status == DECODER_READ_EOF) {
        bool is_nonfinite_stream = s->cur_dec.net_stream != NULL && !s->cur_dec.seekable;
        if (is_premature_eof(s->cur_frames_played_local, s->cur_dec.total_frames,
                             is_nonfinite_stream)) {
            if (!reread_after_premature_eof(s, "crossfade ", wide, want, buf, r_cur)) {
                DBG_LOG("audio: crossfade decoder recovery exhausted (%s)\n",
                        safe_path_tail(s->cur_path_local));
                close_next(s);
                abort_playback(AUDIO_ERROR_DECODER_FAILED, s->cur_generation);
                return PB_END_TRACK;
            }
        }
    }
    return PB_PROCEED;
}

/* A zero-frame EOF on the current decoder (premature-EOF recovery already
 * done): hand off to the queued next track, or end the track. PB_NEXT_CHUNK
 * continues the inner loop (handoff done or stale prefetch discarded),
 * PB_END_TRACK leaves it (output failure or nothing queued). Enters and
 * returns unlocked. The decoder can become DoP during the handoff
 * (maybe_enable_dop), so it is not assumed non-DoP on return. */
static pb_step_t track_end_or_handoff(playback_session_t * s, const chunk_cmd_t * c) {
    /* True EOF (or live stream end). If a next track is queued, hand
     * off to it -- seamlessly if the format matches (device stays open),
     * or with a brief reopen if it doesn't. */
    if (!s->nxt_open && chunk_staged_path(c) != NULL && !open_next(s, c))
        DBG_LOG("audio: failed to open next track (%s)\n", safe_path_tail(chunk_staged_path(c)));

    if (!s->nxt_open) {
        s->ended_with_no_next = true;
        s->natural_eof = chunk_staged_path(c) == NULL &&
                         (!s->cur_dec.net_stream ||
                          (s->cur_dec.seekable && s->cur_dec.total_frames > 0));
        return PB_END_TRACK;
    }

    pthread_mutex_lock(&audio_mutex);
    bool snap_still_valid = staged_next_valid_locked(c->staged_next.generation, chunk_staged_path(c), s->cur_generation);
    pthread_mutex_unlock(&audio_mutex);
    if (!snap_still_valid) {
        /* The queue or playback request changed while the next decoder
         * opened: let the loop handle the current request. */
        close_next(s);
        DBG_LOG("audio: stale gapless prefetch discarded (%s)\n", safe_path_tail(chunk_staged_path(c)));
        return PB_NEXT_CHUNK;
    }
#ifndef HOST_BUILD
    /* Gapless handoff to a different decoder -- see the
     * initial-open call site's identical comment on why
     * this must run before ensure_device_format(). */
    audio_output_reset_s24_probe();
    if (s->nxt_frames_consumed == 0) maybe_enable_dop(&s->nxt_dec);
    /* DoP to DoP at one rate keeps the stream open. */
    if (decoder_is_dop(&s->cur_dec) && decoder_is_dop(&s->nxt_dec))
        dsd_continue_dop_markers(s->nxt_dec.as.dsd, s->cur_dec.as.dsd);
    bool device_ok = ensure_device_for_decoder(&s->nxt_dec, &s->nxt_frames_consumed);
#else
    bool device_ok = ensure_device(s->nxt_dec.channels, s->nxt_dec.sample_rate);
#endif
    pthread_mutex_lock(&audio_mutex);
    snap_still_valid = staged_next_valid_locked(c->staged_next.generation, chunk_staged_path(c), s->cur_generation);
    if (!snap_still_valid) {
        pthread_mutex_unlock(&audio_mutex);
        close_next(s);
        DBG_LOG("audio: gapless handoff invalidated during device setup (%s)\n",
                safe_path_tail(chunk_staged_path(c)));
        return PB_NEXT_CHUNK;
    }

    diag_track_end(s);
    decoder_t previous_dec = s->cur_dec;
    char * previous_path = s->cur_path_local;
    promote_next_locked(s, device_ok);
    memset(&s->nxt_dec, 0, sizeof(s->nxt_dec));
    s->cur_open = true;
    pthread_mutex_unlock(&audio_mutex);

    decoder_close(&previous_dec);
    free(previous_path);
    return device_ok ? PB_NEXT_CHUNK : PB_END_TRACK;
}

/* Where the current track is inside the crossfade window, and prefetch of
 * the queued next track the first time the window is entered. */
void blend_prepare(playback_session_t * s, const chunk_cmd_t * c, blend_window_t * b) {
    b->frames_remaining = (s->cur_dec.total_frames > s->cur_frames_played_local)
        ? s->cur_dec.total_frames - s->cur_frames_played_local : 0;
    b->crossfade_frames = (uint64_t) (CROSSFADE_SECONDS * (double) s->cur_dec.sample_rate);
    b->in_blend_window = c->xfade_on && chunk_staged_path(c) != NULL && !decoder_is_dop(&s->cur_dec) &&
                           b->frames_remaining > 0 && b->frames_remaining <= b->crossfade_frames;

    if (b->in_blend_window && !s->nxt_open &&
        s->nxt_refused_generation != c->staged_next.generation) {
        if (open_next(s, c)) {
            s->nxt_format_matches = (s->nxt_dec.channels == s->cur_dec.channels && s->nxt_dec.sample_rate == s->cur_dec.sample_rate);
        } else {
            if (s->nxt_dec.open_error == AUDIO_ERROR_TOO_DEMANDING)
                s->nxt_refused_generation = c->staged_next.generation;
            DBG_LOG("audio: failed to prefetch next track (%s)\n",
                    safe_path_tail(chunk_staged_path(c)));
        }
    }
}

/* Gives up the blend because the next track could not be decoded. */
static void crossfade_cancel(playback_session_t * s, const chunk_cmd_t * c, const decoder_read_result_t * r_next) {
    DBG_LOG("audio: next track crossfade decode failed (status=%d), cancelling crossfade (%s)\n",
            (int) r_next->status, safe_path_tail(chunk_staged_path(c)));
    close_next(s);
    s->consecutive_nxt_decoder_errors = 0;
}

/* Counts what the output took of a blend chunk. */
static void crossfade_advance(playback_session_t * s, blend_window_t * b, uint64_t delivered) {
    s->cur_frames_played_local += delivered;
    b->frames_remaining -= (delivered < b->frames_remaining) ? delivered : b->frames_remaining;
    publish_frames_played(s->cur_frames_played_local);
}

#ifndef HOST_BUILD
static pb_step_t crossfade_written(playback_session_t * s, blend_window_t * b, write_result_t result,
                                   uint64_t delivered, const char * failure) {
    crossfade_advance(s, b, delivered);
    if (result == WRITE_RESULT_ABORTED) return PB_NEXT_CHUNK;
    if (result != WRITE_RESULT_FAILED) return PB_PROCEED;
    DBG_LOG("audio: %s (%s)\n", failure, safe_path_tail(s->cur_path_local));
    close_next(s);
    abort_playback(AUDIO_ERROR_OUTPUT_FAILED, s->cur_generation);
    return PB_END_TRACK;
}

/* scratch is an idle S16 buffer, for a device that turns out not to be S24. */
static pb_step_t crossfade_write_s32(playback_session_t * s, const chunk_cmd_t * c, blend_window_t * b,
                                     int32_t * buf, uint64_t frames, int16_t * scratch, const char * failure) {
    uint64_t delivered = 0;
    write_result_t result = write_device_with_retry_s32(buf, frames, c->vol, s->cur_dec.channels,
                                                        s->cur_dec.sample_rate, s->cur_path_local,
                                                        scratch, &delivered);
    return crossfade_written(s, b, result, delivered, failure);
}

/* One blend-window chunk in the wide (int32_t) domain. PB_PROCEED: the window
 * is finished, promote the next track. PB_NEXT_CHUNK: continue the inner loop.
 * PB_END_TRACK: playback was aborted. Enters and returns unlocked. */
pb_step_t crossfade_chunk_wide(playback_session_t * s, const chunk_cmd_t * c, blend_window_t * b) {
    unsigned int channels = s->cur_dec.channels;
    uint64_t want = (b->frames_remaining < c->chunk_frames) ? b->frames_remaining : c->chunk_frames;

    decoder_read_result_t r_cur = decoder_read_s32(&s->cur_dec, want, buf_cur_s32);
    pb_step_t step = crossfade_cur_status(s, true, want, b->frames_remaining, buf_cur_s32, &r_cur);
    uint64_t n_cur = r_cur.frames;
    if (step != PB_PROCEED || n_cur == 0) return step;

    decoder_read_result_t r_next = decoder_read_s32(&s->nxt_dec, n_cur, buf_next_s32);
    apply_gain_s32(buf_cur_s32, (size_t) n_cur * channels, s->cur_replaygain_linear);
    if (crossfade_next_read_failed(s, c, &r_next)) {
        /* The frames already read from the current track still play, unblended,
         * or the track would skip. */
        crossfade_cancel(s, c, &r_next);
        finish_chunk_s32(s, c, buf_cur_s32, n_cur);
        step = crossfade_write_s32(s, c, b, buf_cur_s32, n_cur, s->buf_cur, "crossfade fallback output failure");
        return step == PB_PROCEED ? PB_NEXT_CHUNK : step;
    }

    uint64_t n_next = r_next.frames;
    s->nxt_frames_consumed += n_next;
    if (n_next < n_cur)
        memset(buf_next_s32 + (size_t) n_next * channels, 0, (size_t) (n_cur - n_next) * channels * sizeof(int32_t));
    apply_gain_s32(buf_next_s32, (size_t) n_cur * channels, s->nxt_replaygain_linear_local);

    uint64_t fade_start_frame = b->crossfade_frames - b->frames_remaining;
    mix_crossfade_s32(buf_cur_s32, buf_next_s32, buf_out_s32, n_cur, channels, fade_start_frame, b->crossfade_frames);
    finish_chunk_s32(s, c, buf_out_s32, n_cur);
    step = crossfade_write_s32(s, c, b, buf_out_s32, n_cur, s->buf_out, "crossfade output failure, abandoning blend");
    if (step != PB_PROCEED) return step;
    return b->frames_remaining > 0 ? PB_NEXT_CHUNK : PB_PROCEED;
}
#endif

static pb_step_t crossfade_write_s16(playback_session_t * s, const chunk_cmd_t * c, blend_window_t * b,
                                     int16_t * buf, uint64_t frames, const char * failure) {
#ifndef HOST_BUILD
    uint64_t delivered = 0;
    write_result_t result = write_device_with_retry(buf, frames, c->vol, s->cur_dec.channels,
                                                    s->cur_dec.sample_rate, s->cur_path_local, &delivered);
    return crossfade_written(s, b, result, delivered, failure);
#else
    (void) c;
    (void) failure;
    write_device(buf, frames, s->cur_dec.channels);
    crossfade_advance(s, b, frames);
    return PB_PROCEED;
#endif
}

/* The same for the narrow (int16_t) domain. */
pb_step_t crossfade_chunk_s16(playback_session_t * s, const chunk_cmd_t * c, blend_window_t * b) {
    unsigned int channels = s->cur_dec.channels;
    uint64_t want = (b->frames_remaining < c->chunk_frames) ? b->frames_remaining : c->chunk_frames;

    decoder_read_result_t r_cur = decoder_read_s16(&s->cur_dec, want, s->buf_cur);
    pb_step_t step = crossfade_cur_status(s, false, want, b->frames_remaining, s->buf_cur, &r_cur);
    uint64_t n_cur = r_cur.frames;
    if (step != PB_PROCEED || n_cur == 0) return step;

    decoder_read_result_t r_next = decoder_read_s16(&s->nxt_dec, n_cur, s->buf_next);
    apply_gain(s->buf_cur, (size_t) n_cur * channels, s->cur_replaygain_linear);
    if (crossfade_next_read_failed(s, c, &r_next)) {
        /* The frames already read from the current track still play, unblended,
         * or the track would skip. */
        crossfade_cancel(s, c, &r_next);
        finish_chunk_s16(s, c, s->buf_cur, n_cur);
        step = crossfade_write_s16(s, c, b, s->buf_cur, n_cur, "crossfade fallback output failure");
        return step == PB_PROCEED ? PB_NEXT_CHUNK : step;
    }

    uint64_t n_next = r_next.frames;
    s->nxt_frames_consumed += n_next;
    if (n_next < n_cur)
        memset(s->buf_next + (size_t) n_next * channels, 0, (size_t) (n_cur - n_next) * channels * sizeof(int16_t));
    apply_gain(s->buf_next, (size_t) n_cur * channels, s->nxt_replaygain_linear_local);

    uint64_t fade_start_frame = b->crossfade_frames - b->frames_remaining;
    mix_crossfade(s->buf_cur, s->buf_next, s->buf_out, n_cur, channels, fade_start_frame, b->crossfade_frames);
    finish_chunk_s16(s, c, s->buf_out, n_cur);
    step = crossfade_write_s16(s, c, b, s->buf_out, n_cur, "crossfade output failure, abandoning blend");
    if (step != PB_PROCEED) return step;
    return b->frames_remaining > 0 ? PB_NEXT_CHUNK : PB_PROCEED;
}

/* Blend window finished (cur fully consumed): promote next to current, or
 * discard a stale prefetch. Enters and returns unlocked. */
void crossfade_promote_next(playback_session_t * s, const chunk_cmd_t * c) {
    /* Another audio_set_next_track() may have replaced the queued track while
     * the blend ran. */
    pthread_mutex_lock(&audio_mutex);
    if (staged_next_valid_locked(c->staged_next.generation, chunk_staged_path(c), s->cur_generation)) {
        diag_track_end(s);
        decoder_close(&s->cur_dec);
        free(s->cur_path_local);
#ifndef HOST_BUILD
        /* The new track negotiates S24_LE output again. */
        audio_output_reset_s24_probe();
#endif
        s->nxt_format_matches = false;
        promote_next_locked(s, true);
        pthread_mutex_unlock(&audio_mutex);
        return;
    }
    pthread_mutex_unlock(&audio_mutex);
    /* The current track continues to its own end. */
    close_next(s);
    DBG_LOG("audio: stale crossfade prefetch discarded (%s)\n", safe_path_tail(chunk_staged_path(c)));
}

/* What to do after a plain read: PB_PROCEED plays *r_cur, which can come from
 * the recovery of a premature end. Enters and returns unlocked. */
static pb_step_t plain_read_status(playback_session_t * s, const chunk_cmd_t * c, bool wide,
                                   uint64_t request_frames, void * buf, decoder_read_result_t * r_cur) {
    if (r_cur->status == DECODER_READ_RECOVERABLE_ERROR) {
        s->consecutive_decoder_errors++;
        DBG_LOG("audio: recoverable decoder error #%u at frame %" PRIu64 " (%s)\n",
                s->consecutive_decoder_errors, s->cur_frames_played_local, safe_path_tail(s->cur_path_local));
        if (s->consecutive_decoder_errors >= 10) {
            DBG_LOG("audio: consecutive recoverable errors exceeded limit (%s)\n",
                    safe_path_tail(s->cur_path_local));
            r_cur->status = DECODER_READ_FATAL_ERROR;
        }
    } else if (r_cur->status == DECODER_READ_OK) {
        s->consecutive_decoder_errors = 0;
    }

    if (r_cur->status == DECODER_READ_FATAL_ERROR) {
        DBG_LOG("audio: fatal decoder error at frame %" PRIu64 "/%" PRIu64 " (%s)\n",
                s->cur_frames_played_local, s->cur_dec.total_frames, safe_path_tail(s->cur_path_local));
        abort_playback(AUDIO_ERROR_DECODER_FAILED, s->cur_generation);
        return PB_END_TRACK;
    }

    if (r_cur->frames == 0 && r_cur->status == DECODER_READ_EOF) {
        /* Zero-frame read: check whether this is a premature EOF for a
         * finite local file, or a genuine (or live-stream) end. */
        bool is_nonfinite_stream = s->cur_dec.net_stream != NULL && !s->cur_dec.seekable;
        if (is_premature_eof(s->cur_frames_played_local, s->cur_dec.total_frames,
                             is_nonfinite_stream)) {
            /* Attempt bounded reopen+seek recovery */
            bool recovered = reread_after_premature_eof(s, "", wide, request_frames, buf, r_cur);
            if (!recovered) {
                DBG_LOG("audio: decoder recovery exhausted at %" PRIu64 "/%" PRIu64
                        " (%s)\n",
                        s->cur_frames_played_local, s->cur_dec.total_frames,
                        safe_path_tail(s->cur_path_local));
                abort_playback(AUDIO_ERROR_DECODER_FAILED, s->cur_generation);
                return PB_END_TRACK;
            }
        }

        if (r_cur->frames == 0) return track_end_or_handoff(s, c);
    }
    return PB_PROCEED;
}

#ifndef HOST_BUILD
/* One plain chunk through the wide (int32_t / DoP) path. PB_END_TRACK: playback
 * was aborted or the track ended; PB_NEXT_CHUNK: continue the inner loop;
 * PB_PROCEED: the chunk was written. Enters and returns unlocked. */
pb_step_t plain_chunk_wide(playback_session_t * s, const chunk_cmd_t * c, bool dop_chunk) {
    decoder_read_result_t r_cur = decoder_read_s32(&s->cur_dec, c->chunk_frames, buf_cur_s32);
    pb_step_t step = plain_read_status(s, c, true, c->chunk_frames, buf_cur_s32, &r_cur);
    if (step != PB_PROCEED) return step;
    uint64_t n_cur = r_cur.frames;

    if (dop_chunk) {
        /* DoP skips the PCM stage. The next PCM buffer, including
         * one at the same rate and format, must not reuse the
         * low-pass from the PCM that preceded this chunk. */
        peq_note_pcm_discontinuity();
        s->need_fade_in = false; /* DSD bits: nothing may scale them */
    } else {
        apply_gain_s32(buf_cur_s32, (size_t) n_cur * s->cur_dec.channels, s->cur_replaygain_linear);
        finish_chunk_s32(s, c, buf_cur_s32, n_cur);
    }

    uint64_t delivered = 0;
    /* buf_cur is idle here -- this chunk decoded into buf_cur_s32
     * instead -- so it doubles as the S16 fallback scratch buffer
     * if the device turns out not to actually be S24_LE by
     * write time (see write_device_with_retry_s32_ex()'s own
     * comment). */
    write_result_t wr = dop_chunk
        ? write_device_with_retry_dop(buf_cur_s32, n_cur, s->cur_dec.channels, s->cur_dec.sample_rate,
                                      s->cur_path_local, &delivered)
        : write_device_with_retry_s32(buf_cur_s32, n_cur, c->vol, s->cur_dec.channels,
                                      s->cur_dec.sample_rate, s->cur_path_local,
                                      s->buf_cur, &delivered);
    s->cur_frames_played_local += delivered;
    publish_frames_played(s->cur_frames_played_local);

    if (wr == WRITE_RESULT_FAILED && dop_chunk &&
        dop_fall_back_to_pcm(&s->cur_dec, &s->cur_frames_played_local, s->cur_path_local,
                             s->cur_replaygain_linear, s->cur_replaygain_applied)) {
        /* The DoP stream failed: continue converted from the last
         * delivered frame instead of stopping the track. */
        s->need_fade_in = true;
        return PB_NEXT_CHUNK;
    }
    if (wr == WRITE_RESULT_ABORTED) {
        return PB_NEXT_CHUNK;
    } else if (wr == WRITE_RESULT_FAILED) {
        DBG_LOG("audio: output failure, stopping (%s)\n",
                safe_path_tail(s->cur_path_local));
        abort_playback(AUDIO_ERROR_OUTPUT_FAILED, s->cur_generation);
        return PB_END_TRACK;
    }
    return PB_PROCEED;
}
#endif

/* A/B loop state of one plain s16 chunk. loop_requested outlives the prepare
 * step: the write span disables the loop on a short or failed write. */
typedef struct {
    uint64_t read_frames;
    bool loop_requested;
} ab_loop_chunk_t;

/* Adopts a finished A/B switch job, wraps at the loop end and limits the read
 * to the loop end. Enters and returns unlocked. */
static ab_loop_chunk_t ab_loop_prepare(playback_session_t * s, const chunk_cmd_t * c) {
    uint64_t read_frames = c->chunk_frames;
    uint64_t loop_start_frame = 0;
    uint64_t loop_end_frame = 0;
    ab_switch_adopt(&s->ab_active, &s->cur_dec, s->cur_frames_played_local,
                    s->cur_generation);
    pthread_mutex_lock(&audio_mutex);
    bool loop_requested = ab_loop_enabled && !ab_switch_requested &&
                          ab_loop_generation == s->cur_generation &&
                          !crossfade_enabled && !stretch_active(s->tempo_rate, s->tempo_pitch) &&
                          decoder_supports_sample_accurate_loop(&s->cur_dec);
    double loop_start_seconds = ab_loop_start_seconds;
    double loop_end_seconds = ab_loop_end_seconds;
    pthread_mutex_unlock(&audio_mutex);
    if (loop_requested &&
        !audio_ab_loop_frames(loop_start_seconds, loop_end_seconds,
                              s->cur_dec.sample_rate, s->cur_dec.total_frames,
                              &loop_start_frame, &loop_end_frame))
        loop_requested = false;
    if (loop_requested && s->cur_frames_played_local >= loop_end_frame) {
        if (decoder_seek(&s->cur_dec, loop_start_frame)) {
            peq_note_pcm_discontinuity();
            s->cur_frames_played_local = loop_start_frame;
            pthread_mutex_lock(&audio_mutex);
            if (playback_generation == s->cur_generation)
                frames_played = s->cur_frames_played_local;
            pthread_mutex_unlock(&audio_mutex);
        } else {
            loop_requested = false;
            pthread_mutex_lock(&audio_mutex);
            if (ab_loop_generation == s->cur_generation)
                ab_loop_enabled = false;
            pthread_mutex_unlock(&audio_mutex);
        }
    }
    if (loop_requested)
        read_frames = audio_ab_loop_read_frames(s->cur_frames_played_local,
                                                loop_end_frame, read_frames);
    return (ab_loop_chunk_t) { .read_frames = read_frames, .loop_requested = loop_requested };
}

/* One plain chunk through the s16 path; same result contract as
 * plain_chunk_wide(). */
pb_step_t plain_chunk_s16(playback_session_t * s, const chunk_cmd_t * c) {
    ab_loop_chunk_t ab = ab_loop_prepare(s, c);
    uint64_t read_frames = ab.read_frames;
    decoder_read_result_t r_cur = s->tempo_finished
        ? (decoder_read_result_t) { .frames = 0, .status = DECODER_READ_EOF }
        : decoder_read_s16(&s->cur_dec, read_frames, s->buf_cur);
    if (r_cur.status != DECODER_READ_OK) {
        audio_clear_ab_switch();
        ab_switch_free_job(s->ab_active);
        s->ab_active = NULL;
    }

    pb_step_t step = plain_read_status(s, c, false, read_frames, s->buf_cur, &r_cur);
    if (step != PB_PROCEED) return step;
    uint64_t n_cur = r_cur.frames;

    ab_switch_mix_source(&s->ab_active, s->buf_cur, s->buf_out, n_cur,
                         s->cur_dec.channels);

    apply_gain(s->buf_cur, (size_t) n_cur * s->cur_dec.channels, s->cur_replaygain_linear);
    finish_chunk_s16(s, c, s->buf_cur, n_cur);

#ifndef HOST_BUILD
    uint64_t delivered = 0;
    write_result_t wr = write_device_with_retry(s->buf_cur, n_cur, c->vol, s->cur_dec.channels,
                                                 s->cur_dec.sample_rate, s->cur_path_local,
                                                 &delivered);
    s->cur_frames_played_local += delivered;
    pthread_mutex_lock(&audio_mutex);
    if (ab.loop_requested && (delivered != n_cur || wr != WRITE_RESULT_OK))
        ab_loop_enabled = false;
    frames_played = s->cur_frames_played_local;
    pthread_mutex_unlock(&audio_mutex);

    if (wr != WRITE_RESULT_OK || delivered != n_cur) {
        audio_clear_ab_switch();
        ab_switch_free_job(s->ab_active);
        s->ab_active = NULL;
    }

    if (wr == WRITE_RESULT_ABORTED) {
        return PB_NEXT_CHUNK;
    } else if (wr == WRITE_RESULT_FAILED) {
        DBG_LOG("audio: output failure, stopping (%s)\n",
                safe_path_tail(s->cur_path_local));
        abort_playback(AUDIO_ERROR_OUTPUT_FAILED, s->cur_generation);
        return PB_END_TRACK;
    }
#else
    write_device(s->buf_cur, n_cur, s->cur_dec.channels);
    s->cur_frames_played_local += n_cur;
    publish_frames_played(s->cur_frames_played_local);
#endif
    return PB_PROCEED;
}
