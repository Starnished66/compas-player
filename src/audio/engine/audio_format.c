/* Which output format a track gets (16 bit, 24 bit or DSD), and what the UI is
 * told about it. */
#include "audio_playback_internal.h"
#include "audio_dsp.h"
#include "../effects/peq.h"
#include "../../core/system/logging/db_log.h"

static uint64_t current_format_generation = 0;

#ifndef HOST_BUILD
bool can_use_wide_path(const decoder_t * dec) {
    if (!dec) return false;
    if (dec->net_stream != NULL) return false;
    /* DSD reports a 1-bit source but decimates to far more than 16 bits of
     * in-band resolution, so it always qualifies. */
    if (dec->type != DECODER_DSD && dec->source_bit_depth <= 16) return false;
    if (dec->type != DECODER_FLAC &&
        dec->type != DECODER_WAV &&
        dec->type != DECODER_ALAC &&
        dec->type != DECODER_APE &&
        dec->type != DECODER_WAVPACK &&
        dec->type != DECODER_CAF &&
        dec->type != DECODER_AIFF &&
        dec->type != DECODER_DSD) return false;
    if (!audio_output_supports_wide_path()) return false;
    if (!buf_cur_s32) return false;
    return true;
}

bool can_use_wide_crossfade(const decoder_t * cur, const decoder_t * next) {
    return can_use_wide_path(cur) && can_use_wide_path(next) &&
           buf_next_s32 != NULL && buf_out_s32 != NULL;
}
#endif

#ifndef HOST_BUILD
/* Switches a freshly opened DSD decoder (still at frame 0) to native DoP
 * when the requested route permits a bit-exact DSD attempt. */
void maybe_enable_dop(decoder_t * dec) {
    if (dec->type != DECODER_DSD || dec->net_stream ||
        dsd_is_dop(dec->as.dsd) || !buf_cur_s32) return;
    unsigned int rate = dsd_get_dop_sample_rate(dec->as.dsd);
    if (dec->channels != 2 || !audio_output_dsd_passthrough_requested(rate)) return;
    if (!decoder_set_dop(dec, true, 0, NULL)) (void) decoder_set_dop(dec, false, 0, NULL);
}

/* Continues a DoP decoder as PCM from *frame_io (DoP frames in, PCM frames
 * out), for when the DAC refuses DoP or the route leaves the local DAC.
 * With publish_path, the current track's position, rate and format are
 * republished in the same locked step that converts a pending seek, so no
 * seek can be computed against the old timeline in between. */
bool dop_fall_back_to_pcm(decoder_t * dec, uint64_t * frame_io, const char * publish_path,
                          float replaygain_linear, bool replaygain_applied) {
    /* PCM after DoP must not reuse the low-pass from the PCM that preceded it. */
    peq_note_pcm_discontinuity();
    uint64_t pcm_frame = 0;
    unsigned int dop_rate = dec->sample_rate;
    bool ok = decoder_set_dop(dec, false, *frame_io, &pcm_frame);
    *frame_io = pcm_frame;
    pthread_mutex_lock(&audio_mutex);
    if (seek_pending && !seek_pending_is_percent && dop_rate)
        seek_pending_frame = seek_pending_frame * dec->sample_rate / dop_rate;
    if (publish_path && ok) {
        frames_played = pcm_frame;
        current_total_frames = dec->total_frames;
        current_sample_rate = dec->sample_rate;
        publish_current_format_locked(dec, publish_path, replaygain_linear, replaygain_applied);
    }
    pthread_mutex_unlock(&audio_mutex);
    DBG_LOG("audio: native DSD not available, converting to PCM from frame %" PRIu64 "\n", pcm_frame);
    return ok;
}
#endif

/* audio_mutex must be held. Publishing a copied scalar snapshot here keeps
 * the UI completely independent from the playback thread's stack-local
 * decoder_t and its short-lived gapless/crossfade prefetched decoder. */
void publish_current_format_locked(const decoder_t * dec, const char * path,
                                   float replaygain_linear, bool replaygain_applied) {
    memset(&current_format_info, 0, sizeof(current_format_info));
    current_format_info.valid = true;
    if (path) snprintf(current_format_info.path, sizeof(current_format_info.path), "%s", path);
    current_format_info.codec = public_codec_for_decoder(dec);
    current_format_info.source_sample_rate = dec->source_sample_rate ? dec->source_sample_rate : dec->sample_rate;
    current_format_info.source_bit_depth = dec->source_bit_depth;
    current_format_info.output_sample_rate = dec->sample_rate;
#ifndef HOST_BUILD
    /* can_use_wide_path() alone is a prediction (source eligibility + what
     * output route is currently REQUESTED) -- audio_output_is_s24_active()
     * is the ground truth for what's actually open right now. They can
     * disagree: an S24_LE hw_params
     * negotiation failure that fell back to S16_LE (see audio_output.c's
     * open_device()), can leave can_use_wide_path() true while the device
     * is actually running at S16_LE. Requiring both here means the UI never
     * claims 24-bit output that isn't really happening (or, for piped output, that the
     * app didn't successfully request and spawn as a 24-bit stream). At a crossfade
     * promotion (cur_dec = nxt_dec) this can under-report by one chunk's
     * worth of time, since the device's format for the newly-promoted track
     * isn't renegotiated until the next chunk's own ensure_device_format()
     * call -- self-corrects immediately once that runs, not worth special-
     * casing for a display value. */
    current_format_info.output_bit_depth = (can_use_wide_path(dec) && audio_output_is_s24_active()) ? 24 : 16;
#else
    current_format_info.output_bit_depth = 16; /* host simulator SDL playback is always 16-bit */
#endif
    current_format_info.channels = dec->channels;
    current_format_info.bitrate_kbps = dec->bitrate_kbps;
    current_format_info.duration_seconds = dec->sample_rate > 0 && dec->total_frames > 0
        ? (double) dec->total_frames / (double) dec->sample_rate : 0.0;
    current_format_info.is_stream = dec->net_stream != NULL;
    current_format_info.seekable = dec->seekable && dec->total_frames > 0;
    current_format_info.is_dsd = dec->type == DECODER_DSD;
    current_format_info.dsd_native = decoder_is_dop(dec);
    current_format_info.replaygain_applied = replaygain_applied;
    current_format_info.replaygain_applied_db = replaygain_applied && replaygain_linear > 0.0f
        ? 20.0 * log10((double) replaygain_linear) : 0.0;
    current_format_info.generation = ++current_format_generation;
}

void clear_current_format_locked(void) {
    memset(&current_format_info, 0, sizeof(current_format_info));
    current_format_generation++;
    playback_progress_state = AUDIO_PLAYBACK_PROGRESS_NOT_READY;
}

#ifndef HOST_BUILD
/* The gapless handoff's single open attempt, with the same DoP fallback. */
bool ensure_device_for_decoder(decoder_t * dec, uint64_t * frame_io) {
    if (decoder_is_dop(dec)) {
        if (ensure_device_dop(dec->channels, dec->sample_rate)) return true;
        if (!dop_fall_back_to_pcm(dec, frame_io, NULL, 1.0f, false)) return false;
    }
    return ensure_device_format(dec->channels, dec->sample_rate, can_use_wide_path(dec));
}

/* Opens the output for dec. A DoP decoder the DAC refuses continues as
 * PCM from *frame_io (converted to PCM frames) and opens again. */
write_result_t ensure_output_for_decoder(decoder_t * dec, uint64_t * frame_io, const char * path,
                                         bool allow_during_stop_restart) {
    if (decoder_is_dop(dec)) {
        write_result_t result = ensure_device_with_retry(dec->channels, dec->sample_rate, true, true,
                                                         path, allow_during_stop_restart);
        if (result != WRITE_RESULT_FAILED) return result;
        if (!dop_fall_back_to_pcm(dec, frame_io, NULL, 1.0f, false)) return WRITE_RESULT_FAILED;
    }
    return ensure_device_with_retry(dec->channels, dec->sample_rate, can_use_wide_path(dec), false,
                                    path, allow_during_stop_restart);
}

/* Decode/process/write one transition fade without narrowing an eligible S24
 * track. The active output check is intentional: local S24 negotiation
 * fallback can make the request differ from the actual format.
 * The s32 writer retains its S16 fallback and exact delivered-frame count. */
uint64_t write_transition_fade(decoder_t * dec, uint64_t fade_frames,
                               int16_t * buf_s16, int32_t * buf_s32,
                               float replaygain_linear, float volume,
                               const char * path) {
    /* A DoP stream cannot be faded; it simply stops. */
    if (decoder_is_dop(dec)) return 0;
    if (can_use_wide_path(dec) && audio_output_is_s24_active()) {
        decoder_read_result_t r = decoder_read_s32(dec, fade_frames, buf_s32);
        if (r.frames == 0) return 0;
        apply_gain_s32(buf_s32, (size_t) r.frames * dec->channels, replaygain_linear);
        peq_process_s32(buf_s32, (size_t) r.frames, (int) dec->channels, dec->sample_rate);
        apply_gain_s32(buf_s32, (size_t) r.frames * dec->channels, volume);
        apply_ramp_s32(buf_s32, r.frames, dec->channels, 1.0f, 0.0f);
        uint64_t delivered = 0;
        write_device_transition_ramp_s32(buf_s32, r.frames, volume, dec->channels,
                                         dec->sample_rate, path, buf_s16, &delivered);
        return delivered;
    }

    decoder_read_result_t r = decoder_read_s16(dec, fade_frames, buf_s16);
    if (r.frames == 0) return 0;
    apply_gain(buf_s16, (size_t) r.frames * dec->channels, replaygain_linear);
    peq_process(buf_s16, (size_t) r.frames, (int) dec->channels, dec->sample_rate);
    apply_gain(buf_s16, (size_t) r.frames * dec->channels, volume);
    apply_ramp(buf_s16, r.frames, dec->channels, 1.0f, 0.0f);
    uint64_t delivered = 0;
    write_device_transition_ramp(buf_s16, r.frames, volume, dec->channels,
                                 dec->sample_rate, path, &delivered);
    return delivered;
}
#endif /* !HOST_BUILD */
