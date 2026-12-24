/* A short clip that repeats while no track plays. */
#include "audio_playback_internal.h"
#include "audio_dsp.h"

#include <stdlib.h>
#include <unistd.h>

/* Loop clip (audio_loop_start()). The playback thread copies each chunk out
 * under audio_mutex, so start/stop may free a clip at any time. */
#define LOOP_CLIP_MAX_BYTES (4u * 1024u * 1024u)
#define LOOP_CLIP_CHUNK_FRAMES 1024u
#define LOOP_CLIP_RETRY_US 100000

loop_clip_t * loop_clip = NULL;
static uint64_t loop_clip_serial = 0;

static void loop_clip_free(loop_clip_t * clip) {
    if (!clip) return;
    free(clip->pcm);
    free(clip);
}

static void loop_clip_clear_locked(void) {
    loop_clip_free(loop_clip);
    loop_clip = NULL;
    loop_clip_serial++;
    pthread_cond_broadcast(&audio_cond);
}

/* From a pause the loop yields to anything the paused wait must handle; the
 * caller's wait loop re-enters it afterwards. */
static bool loop_clip_may_run_locked(bool from_pause, unsigned tempo_seen) {
    if (!loop_clip || restart_requested || stop_requested) return false;
    if (!from_pause) return true;
    return paused && !seek_pending && !mp3_index_result &&
           tempo_seen == speed_setting_serial;
}

static bool loop_clip_write(const int16_t * buf, uint64_t frames, unsigned channels) {
#ifdef HOST_BUILD
    if (sdl_dev == 0) return false;
    SDL_QueueAudio(sdl_dev, buf, (Uint32) (frames * channels * sizeof(int16_t)));
    Uint32 max_queued_bytes = device_sample_rate * channels * sizeof(int16_t) / 4;
    while (SDL_GetQueuedAudioSize(sdl_dev) > max_queued_bytes) usleep(5000);
    return true;
#else
    uint64_t written = 0;
    return audio_output_write(buf, frames, channels, &written) && written == frames;
#endif
}

/* Playback thread only, from its idle and paused waits: plays the loop clip
 * until it is stopped or the wait has other work. Called and returns with
 * audio_mutex held. A track restart or resume ends the loop. */
void run_loop_clip_locked(bool from_pause, unsigned tempo_seen) {
    int16_t * chunk = malloc((size_t) LOOP_CLIP_CHUNK_FRAMES * 2 * sizeof(int16_t));
    if (!chunk) {
        loop_clip_clear_locked();
        return;
    }
    uint64_t serial = loop_clip_serial - 1;
    uint64_t pos = 0;
    bool device_ready = false;
    while (loop_clip_may_run_locked(from_pause, tempo_seen)) {
        if (serial != loop_clip_serial) {
            serial = loop_clip_serial;
            pos = 0;
            device_ready = false;
        }
        unsigned channels = loop_clip->channels;
        unsigned rate = loop_clip->rate;
        uint64_t frames = 0;
        while (frames < LOOP_CLIP_CHUNK_FRAMES) {
            uint64_t n = loop_clip->frames - pos;
            if (n > LOOP_CLIP_CHUNK_FRAMES - frames) n = LOOP_CLIP_CHUNK_FRAMES - frames;
            memcpy(chunk + frames * channels, loop_clip->pcm + pos * channels,
                   (size_t) n * channels * sizeof(int16_t));
            frames += n;
            pos += n;
            if (pos == loop_clip->frames) pos = 0;
        }
        pthread_mutex_unlock(&audio_mutex);

        if (!device_ready) device_ready = ensure_device(channels, rate);
        apply_gain(chunk, (size_t) frames * channels, audio_volume_sync_output());
        if (!device_ready || !loop_clip_write(chunk, frames, channels)) {
            /* Another producer owns the output, or it failed: retry later. */
            close_device();
            device_ready = false;
            usleep(LOOP_CLIP_RETRY_US);
        }
        pthread_mutex_lock(&audio_mutex);
    }
    pthread_mutex_unlock(&audio_mutex);
    close_device();
    free(chunk);
    pthread_mutex_lock(&audio_mutex);
    if (restart_requested || (from_pause && !paused && !stop_requested))
        loop_clip_clear_locked();
}

bool audio_loop_start(const char * path) {
    if (!path || !path[0] || is_stream_url(path)) return false;
    decoder_t dec;
    if (!decoder_open(&dec, path)) return false;
    loop_clip_t * clip = NULL;
    bool ok = dec.channels >= 1 && dec.channels <= 2 &&
              dec.sample_rate >= 8000 && dec.sample_rate <= 384000 &&
              dec.total_frames > 0 &&
              dec.total_frames <= LOOP_CLIP_MAX_BYTES / (dec.channels * sizeof(int16_t));
    if (ok) {
        clip = calloc(1, sizeof(*clip));
        ok = clip != NULL;
    }
    if (ok) {
        clip->pcm = malloc((size_t) dec.total_frames * dec.channels * sizeof(int16_t));
        clip->channels = dec.channels;
        clip->rate = dec.sample_rate;
        ok = clip->pcm != NULL;
    }
    while (ok && clip->frames < dec.total_frames) {
        decoder_read_result_t r = decoder_read_s16(&dec, dec.total_frames - clip->frames,
                                                   clip->pcm + clip->frames * clip->channels);
        clip->frames += r.frames;
        if (r.status != DECODER_READ_OK || r.frames == 0) break;
    }
    decoder_close(&dec);
    if (!ok || clip->frames == 0) {
        loop_clip_free(clip);
        return false;
    }
    pthread_mutex_lock(&audio_mutex);
    loop_clip_free(loop_clip);
    loop_clip = clip;
    loop_clip_serial++;
    pthread_cond_broadcast(&audio_cond);
    pthread_mutex_unlock(&audio_mutex);
    return true;
}

void audio_loop_stop(void) {
    pthread_mutex_lock(&audio_mutex);
    if (loop_clip) loop_clip_clear_locked();
    pthread_mutex_unlock(&audio_mutex);
}

bool audio_loop_is_active(void) {
    pthread_mutex_lock(&audio_mutex);
    bool active = loop_clip != NULL;
    pthread_mutex_unlock(&audio_mutex);
    return active;
}
