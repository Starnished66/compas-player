/*
 * Monkey's Audio decoder wrapper around the standalone FFmpeg-derived codec
 * core in ape_ffmpeg_core.c. The core is Copyright (c) 2007 Benjamin Zores,
 * based on libdemac by Dave Chapman; see APE_FFMPEG_CORE_LICENSE.txt.
 */
#include "ape_decoder.h"
#include "../../demux/ape/ape_demux.h"
#include "ape_ffmpeg_core.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define APE_WINDOW_BYTES (64U * 1024U)
#define APE_MAX_WHOLE_FRAME_BYTES (8U * 1024U * 1024U)
#define APE_MAX_CONSECUTIVE_ERRORS 5

static int16_t clamp_s16(int32_t v) {
    if (v > INT16_MAX) return INT16_MAX;
    if (v < INT16_MIN) return INT16_MIN;
    return (int16_t)v;
}

struct ape_decoder {
    ape_demux_t *demux;
    ape_core_t *core;
    int channels;
    int bps;
    uint64_t total_pcm_frames;

    uint32_t next_frame;
    uint32_t frame_left;       /* PCM frames of the current frame not decoded yet */
    bool broken_frame;         /* the rest of the current frame is silence */
    uint32_t consecutive_errors;
    bool fatal;

    /* Decoded audio waiting to be read, in the core's buffers or silence. */
    const int32_t *left;
    const int32_t *right;
    uint32_t chunk_frames;
    uint32_t chunk_pos;
    int32_t *silence;

    /* Compressed bytes, and what the current frame still has in the file. */
    uint8_t *window;
    uint32_t window_capacity;
    uint32_t frame_index;
    uint32_t read_pos;
    uint32_t read_left;
    bool pad_pending;
};

static bool refill_window(ape_core_t *core, void *arg) {
    ape_decoder_t *d = arg;
    const uint8_t *ptr, *end;
    ape_core_window(core, &ptr, &end);
    size_t keep = (size_t)(end - ptr);
    if (keep > d->window_capacity / 2) return false;
    memmove(d->window, ptr, keep);
    size_t room = (d->window_capacity - keep - 2U) & ~(size_t)3U;
    size_t want = d->read_left < room ? d->read_left : room;
    uint32_t got = 0;
    if (want) {
        if (!ape_demux_read_frame_at(d->demux, d->frame_index, d->read_pos,
                                     d->window + keep, (uint32_t)want, &got)) got = 0;
        got &= ~3U;
        if (got < want) d->read_left = 0;
        else d->read_left -= got;
        d->read_pos += got;
        ape_core_swap_words(d->window + keep, got);
    }
    size_t len = keep + got;
    bool more = got > 0;
    if (!d->read_left && d->pad_pending) {
        d->window[len++] = 0;
        d->window[len++] = 0;
        d->pad_pending = false;
        more = true;
    }
    ape_core_set_window(core, d->window, d->window + len);
    return more;
}

/* Versions before 3.95 can read two bytes past the end of a frame. */
static bool needs_padding(const ape_decoder_t *d) {
    return ape_demux_get_fileversion(d->demux) < 3950;
}

/* The core takes the oldest versions one whole frame at a time. */
static bool start_whole_frame(ape_decoder_t *d, uint32_t index, uint32_t size, uint32_t blocks) {
    if (size > APE_MAX_WHOLE_FRAME_BYTES - 8U) return false;
    uint32_t need = size + 8U;
    if (need > d->window_capacity) {
        free(d->window);
        d->window = malloc(need);
        d->window_capacity = d->window ? need : 0;
        if (!d->window) return false;
    }
    uint32_t len = 0;
    if (!ape_demux_read_frame(d->demux, index, d->window, d->window_capacity, &len) || len < 8) return false;
    ape_core_swap_words(d->window, len);
    if (needs_padding(d)) {
        d->window[len++] = 0;
        d->window[len++] = 0;
    }
    return ape_core_start_frame(d->core, d->window, d->window + len,
                                ape_demux_get_frame_skip(d->demux, index), blocks, NULL, NULL) >= 0;
}

static bool start_windowed_frame(ape_decoder_t *d, uint32_t index, uint32_t size, uint32_t blocks) {
    d->read_pos = 0;
    d->read_left = size;
    d->pad_pending = needs_padding(d);
    ape_core_set_window(d->core, d->window, d->window);
    return ape_core_start_frame(d->core, d->window, d->window,
                                ape_demux_get_frame_skip(d->demux, index), blocks, refill_window, d) >= 0;
}

static bool start_frame(ape_decoder_t *d, uint32_t index) {
    uint32_t size = ape_demux_get_frame_size(d->demux, index);
    uint32_t blocks = ape_demux_get_frame_blocks(d->demux, index);
    if (!size) return false;
    d->frame_index = index;
    if (!(ape_core_whole_frames(d->core) ? start_whole_frame(d, index, size, blocks)
                                         : start_windowed_frame(d, index, size, blocks))) return false;
    d->next_frame = index + 1;
    d->frame_left = blocks;
    d->broken_frame = false;
    return true;
}

/* A damaged frame plays as silence, unless there were too many in a row. */
static bool break_frame(ape_decoder_t *d) {
    if (++d->consecutive_errors >= APE_MAX_CONSECUTIVE_ERRORS) {
        d->fatal = true;
        return false;
    }
    d->broken_frame = true;
    return true;
}

/* Decodes the next stretch of audio. False at the end, or with fatal set. */
static bool next_chunk(ape_decoder_t *d) {
    if (d->fatal) return false;
    if (!d->frame_left) {
        uint32_t index = d->next_frame;
        if (index >= ape_demux_get_frame_count(d->demux)) return false;
        if (!start_frame(d, index)) {
            if (!break_frame(d)) return false;
            d->next_frame = index + 1;
            d->frame_left = ape_demux_get_frame_blocks(d->demux, index);
        }
    }

    uint32_t count = d->frame_left < APE_CORE_CHUNK ? d->frame_left : APE_CORE_CHUNK;
    if (!d->broken_frame) {
        uint32_t wanted = ape_core_whole_frames(d->core) ? d->frame_left : count;
        if (ape_core_decode(d->core, (int)wanted, &d->left, &d->right) >= 0) {
            d->consecutive_errors = 0;
            count = wanted;
        } else if (!break_frame(d)) {
            return false;
        }
    }
    if (d->broken_frame) d->left = d->right = d->silence;
    d->chunk_frames = count;
    d->chunk_pos = 0;
    d->frame_left -= count;
    return true;
}

ape_decoder_t *ape_open_file(const char *path) {
    ape_demux_t *demux = ape_demux_open(path);
    if (!demux) return NULL;
    ape_decoder_t *d = calloc(1, sizeof(*d));
    if (!d) { ape_demux_close(demux); return NULL; }
    d->demux = demux;
    d->channels = (int)ape_demux_get_channels(demux);
    d->bps = (int)ape_demux_get_bits_per_sample(demux);
    d->total_pcm_frames = ape_demux_get_total_samples(demux);
    d->window = malloc(APE_WINDOW_BYTES);
    d->window_capacity = d->window ? APE_WINDOW_BYTES : 0;
    d->silence = calloc(APE_CORE_CHUNK, sizeof(*d->silence));
    d->core = ape_core_new(ape_demux_get_fileversion(demux), ape_demux_get_compression_level(demux), 0,
                           d->bps, d->channels);
    if (!d->window || !d->silence || !d->core) {
        ape_close(d);
        return NULL;
    }
    return d;
}

unsigned int ape_get_channels(const ape_decoder_t *d) { return d ? (unsigned)d->channels : 0; }
unsigned int ape_get_sample_rate(const ape_decoder_t *d) { return d ? ape_demux_get_sample_rate(d->demux) : 0; }
unsigned int ape_get_bits_per_sample(const ape_decoder_t *d) { return d ? (unsigned)d->bps : 0; }
uint64_t ape_get_total_pcm_frame_count(const ape_decoder_t *d) { return d ? d->total_pcm_frames : 0; }

static void copy_s16(const ape_decoder_t *d, uint32_t n, int16_t *out) {
    int up = d->bps < 16 ? 16 - d->bps : 0;
    int down = d->bps > 16 ? d->bps - 16 : 0;
    for (int c = 0; c < d->channels; ++c) {
        const int32_t *in = (c ? d->right : d->left) + d->chunk_pos;
        for (uint32_t i = 0; i < n; ++i) out[(size_t)i * d->channels + c] = clamp_s16((in[i] * (1 << up)) >> down);
    }
}

static void copy_s32(const ape_decoder_t *d, uint32_t n, int32_t *out) {
    for (int c = 0; c < d->channels; ++c) {
        const int32_t *in = (c ? d->right : d->left) + d->chunk_pos;
        for (uint32_t i = 0; i < n; ++i) out[(size_t)i * d->channels + c] = in[i];
    }
}

/* Fills one of the two outputs; the other is NULL. */
static decoder_read_result_t read_pcm_frames(ape_decoder_t *d, uint64_t requested, int16_t *out16, int32_t *out32) {
    decoder_read_result_t result = {0, DECODER_READ_OK};
    size_t sample_size = out32 ? sizeof(*out32) : sizeof(*out16);
    if (!d || (!out16 && !out32 && requested) || requested > SIZE_MAX / ((size_t)d->channels * sample_size)) {
        result.status = DECODER_READ_FATAL_ERROR;
        return result;
    }
    while (result.frames < requested) {
        if (d->chunk_pos == d->chunk_frames && !next_chunk(d)) {
            if (!result.frames) result.status = d->fatal ? DECODER_READ_FATAL_ERROR : DECODER_READ_EOF;
            break;
        }
        uint32_t n = d->chunk_frames - d->chunk_pos;
        if (n > requested - result.frames) n = (uint32_t)(requested - result.frames);
        size_t at = (size_t)result.frames * d->channels;
        if (out32) copy_s32(d, n, out32 + at);
        else copy_s16(d, n, out16 + at);
        d->chunk_pos += n;
        result.frames += n;
    }
    return result;
}

decoder_read_result_t ape_read_pcm_frames_s16(ape_decoder_t *d, uint64_t requested, int16_t *out) {
    return read_pcm_frames(d, requested, out, NULL);
}

decoder_read_result_t ape_read_pcm_frames_s32(ape_decoder_t *d, uint64_t requested, int32_t *out) {
    return read_pcm_frames(d, requested, NULL, out);
}

bool ape_seek_to_pcm_frame(ape_decoder_t *d, uint64_t frame) {
    if (!d) return false;
    if (frame > d->total_pcm_frames) frame = d->total_pcm_frames;
    d->chunk_frames = d->chunk_pos = d->frame_left = 0;
    d->consecutive_errors = 0;
    d->fatal = false;
    uint32_t blocks = ape_demux_get_blocks_per_frame(d->demux);
    uint32_t index = (uint32_t)(frame / blocks);
    if (frame == d->total_pcm_frames) index = ape_demux_get_frame_count(d->demux);
    d->next_frame = index;
    if (index == ape_demux_get_frame_count(d->demux)) return true;
    if (!start_frame(d, index)) return false;
    uint32_t skip = (uint32_t)(frame % blocks);
    while (skip) {
        if (!next_chunk(d)) return false;
        uint32_t n = d->chunk_frames;
        if (n > skip) n = skip;
        d->chunk_pos = n;
        skip -= n;
    }
    return true;
}

void ape_close(ape_decoder_t *d) {
    if (!d) return;
    ape_core_free(d->core);
    ape_demux_close(d->demux);
    free(d->window);
    free(d->silence);
    free(d);
}
