/*
 * WMA v1/v2 decoder, written from scratch for this player. Microsoft never
 * published the format; FFmpeg's libavcodec/wma.c and wmadec.c are the
 * reference for it. This file handles files, packets and reading; see
 * wma_internal.h for the other parts.
 */
#include "wma_internal.h"

#include <stdlib.h>
#include <string.h>

#define CODEC_WMA_V1 0x0160
#define CODEC_WMA_V2 0x0161
#define MAX_FRAMES_PER_PACKET 16
#define MAX_CONSECUTIVE_ERRORS 5

/* ---- Packets ---- */

/* A packet that shares frames with its neighbours. */
static bool decode_reservoir_packet(wma_decoder_t * s, const uint8_t * buf, uint32_t buf_size, int * out_nb_frames) {
    br_skip_bits(&s->gb, 4); /* packet number */
    int frame_starts = (int) br_get_bits(&s->gb, 4);
    int bit_offset = (int) br_get_bits(&s->gb, s->byte_offset_bits + 3);
    if ((uint32_t) bit_offset > br_bits_left(&s->gb)) return false;
    bitreader_t packet = s->gb;

    if (s->reservoir_len > 0) {
        /* The first bit_offset bits end the frame begun in earlier packets. */
        if (s->reservoir_len + (uint32_t) ((bit_offset + 7) >> 3) > s->reservoir_capacity) return false;
        uint8_t * q = s->reservoir + s->reservoir_len;
        int len = bit_offset;
        for (; len > 7; len -= 8) *q++ = (uint8_t) br_get_bits(&packet, 8);
        if (len > 0) *q++ = (uint8_t) (br_get_bits(&packet, len) << (8 - len));
        memset(q, 0, 8); /* read-ahead for br_get_bits */

        br_init(&s->gb, s->reservoir, (uint32_t) (q - s->reservoir), s->reservoir_capacity + 16);
        s->gb.size_bits = s->reservoir_len * 8 + (uint32_t) bit_offset;
        br_skip_bits(&s->gb, s->last_bitoffset);
        if (!wma_decode_frame(s, s->pcm_buf)) return false;
        ++*out_nb_frames;
    } else {
        br_skip_bits(&packet, bit_offset);
    }

    s->reservoir_len = 0;
    s->reset_block_lengths = true;
    if (frame_starts == 0) return true;

    s->gb = packet;
    /* The last frame to start here ends in a later packet. */
    for (int i = 0; i < frame_starts - 1; i++) {
        if (!wma_decode_frame(s, s->pcm_buf + (size_t) *out_nb_frames * s->frame_len * s->channels)) return false;
        ++*out_nb_frames;
    }
    uint32_t pos = br_get_bits_count(&s->gb);
    s->last_bitoffset = (int) (pos & 7);
    pos >>= 3;
    if (pos > buf_size || buf_size - pos > s->reservoir_capacity) return false;
    memcpy(s->reservoir, buf + pos, buf_size - pos);
    s->reservoir_len = buf_size - pos;
    return true;
}

static bool decode_packet(wma_decoder_t * s, const uint8_t * buf, uint32_t buf_size, int * out_nb_frames) {
    *out_nb_frames = 0;
    br_init(&s->gb, buf, buf_size, s->frame_buf_capacity);
    if (s->use_bit_reservoir) {
        if (decode_reservoir_packet(s, buf, buf_size, out_nb_frames)) return true;
        s->reservoir_len = 0; /* the next packet must not continue a damaged frame */
        return false;
    }
    if (!wma_decode_frame(s, s->pcm_buf)) return false;
    *out_nb_frames = 1;
    return true;
}

/* ---- Opening and closing ---- */

static uint16_t read_codec_flags(const wma_decoder_t * s) {
    uint32_t size = 0;
    const uint8_t * data = asf_demux_get_codec_data(s->demux, &size);
    uint32_t at = s->version == 1 ? 2 : 4;
    return size >= at + 2 ? (uint16_t) (data[at] | (data[at + 1] << 8)) : 0;
}

static bool alloc_buffers(wma_decoder_t * s) {
    for (int ch = 0; ch < MAX_CHANNELS; ch++) {
        s->frame_out[ch] = calloc((size_t) 2 * s->frame_len, sizeof(float));
        if (!s->frame_out[ch]) return false;
    }
    s->reservoir_capacity = (uint32_t) s->block_align * 2u + 256u;
    s->reservoir = calloc(1, s->reservoir_capacity + 16);
    s->frame_buf_capacity = (uint32_t) s->block_align + 16;
    s->frame_buf = calloc(1, s->frame_buf_capacity);
    s->pcm_buf = calloc((size_t) MAX_FRAMES_PER_PACKET * s->frame_len * s->channels, sizeof(int16_t));
    return s->reservoir && s->frame_buf && s->pcm_buf;
}

wma_decoder_t * wma_open_file(const char * path) {
    wma_decoder_t * s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->demux = asf_demux_open(path);
    if (!s->demux) goto fail;

    uint16_t codec_id = asf_demux_get_codec_id(s->demux);
    if (codec_id != CODEC_WMA_V1 && codec_id != CODEC_WMA_V2) goto fail; /* Pro and Lossless are other formats */
    unsigned int channels = asf_demux_get_channels(s->demux);
    s->version = codec_id == CODEC_WMA_V1 ? 1 : 2;
    s->sample_rate = asf_demux_get_sample_rate(s->demux);
    s->block_align = asf_demux_get_block_align(s->demux);
    if (channels < 1 || channels > MAX_CHANNELS || s->sample_rate == 0 || s->sample_rate > 50000 ||
        s->block_align == 0) goto fail;
    s->channels = (int) channels;

    if (!wma_setup(s, read_codec_flags(s), (double) asf_demux_get_byte_rate(s->demux) * 8.0) || !alloc_buffers(s))
        goto fail;
    s->total_pcm_frames = asf_demux_get_duration_100ns(s->demux) * s->sample_rate / 10000000ull;
    s->skip_frames_remaining = (uint64_t) s->frame_len * 2;
    return s;

fail:
    wma_close(s);
    return NULL;
}

void wma_close(wma_decoder_t * dec) {
    if (!dec) return;
    asf_demux_close(dec->demux);
    wma_free_tables(dec);
    for (int ch = 0; ch < MAX_CHANNELS; ch++) free(dec->frame_out[ch]);
    free(dec->reservoir);
    free(dec->frame_buf);
    free(dec->pcm_buf);
    free(dec);
}

unsigned int wma_get_channels(const wma_decoder_t * dec) { return (unsigned int) dec->channels; }
unsigned int wma_get_sample_rate(const wma_decoder_t * dec) { return dec->sample_rate; }
uint64_t wma_get_total_pcm_frame_count(const wma_decoder_t * dec) { return dec->total_pcm_frames; }

/* ---- Reading and seeking ---- */

static decoder_read_status_t offer_pcm(wma_decoder_t * dec, int frames) {
    dec->pcm_buf_count = (uint32_t) frames * (uint32_t) dec->frame_len;
    dec->pcm_buf_pos = 0;
    return DECODER_READ_OK;
}

/* Decodes packets until there is audio in pcm_buf, passing over a few damaged
 * ones. At the end, the second half of the last overlap is still audio. */
static decoder_read_status_t fill_pcm(wma_decoder_t * dec) {
    uint32_t got = 0;
    while (asf_demux_read_frame(dec->demux, dec->frame_buf, dec->frame_buf_capacity - 16, &got)) {
        memset(dec->frame_buf + got, 0, 8);
        uint32_t size = got < dec->block_align ? got : dec->block_align;
        if (size == 0) continue;
        int nb_frames;
        if (!decode_packet(dec, dec->frame_buf, size, &nb_frames)) {
            if (++dec->consecutive_errors >= MAX_CONSECUTIVE_ERRORS) return DECODER_READ_FATAL_ERROR;
        } else if (nb_frames > 0) {
            dec->consecutive_errors = 0;
            return offer_pcm(dec, nb_frames);
        }
    }
    if (dec->flush_done) return DECODER_READ_EOF;
    dec->flush_done = true;
    wma_output_frame(dec, dec->pcm_buf);
    return offer_pcm(dec, 1);
}

decoder_read_result_t wma_read_pcm_frames_s16(wma_decoder_t * dec, uint64_t frames_to_read, int16_t * buffer_out) {
    decoder_read_result_t res = { .frames = 0, .status = DECODER_READ_OK };
    if (!dec || !buffer_out) {
        res.status = DECODER_READ_FATAL_ERROR;
        return res;
    }

    while (res.frames < frames_to_read) {
        if (dec->pcm_buf_pos >= dec->pcm_buf_count) {
            decoder_read_status_t status = fill_pcm(dec);
            if (status != DECODER_READ_OK) {
                if (res.frames == 0) res.status = status;
                break;
            }
        }
        if (dec->skip_frames_remaining > 0) {
            uint32_t avail_skip = dec->pcm_buf_count - dec->pcm_buf_pos;
            uint64_t skip_now = dec->skip_frames_remaining < avail_skip ? dec->skip_frames_remaining : avail_skip;
            dec->pcm_buf_pos += (uint32_t) skip_now;
            dec->skip_frames_remaining -= skip_now;
            continue;
        }
        uint32_t avail = dec->pcm_buf_count - dec->pcm_buf_pos;
        uint64_t want = frames_to_read - res.frames;
        uint32_t take = (uint32_t) (want < avail ? want : avail);
        memcpy(buffer_out + res.frames * dec->channels, dec->pcm_buf + (size_t) dec->pcm_buf_pos * dec->channels,
               (size_t) take * dec->channels * sizeof(int16_t));
        dec->pcm_buf_pos += take;
        res.frames += take;
    }
    return res;
}

bool wma_seek_to_pcm_frame(wma_decoder_t * dec, uint64_t frame_index) {
    if (!dec) return false;
    uint64_t total_packets = asf_demux_get_packet_count(dec->demux);
    if (total_packets == 0 || dec->total_pcm_frames == 0) return false;
    /* packets are spread evenly over the audio duration, starting at 0 */
    uint64_t pos_100ns = frame_index * 10000000ull / dec->sample_rate;
    uint64_t span_100ns = asf_demux_get_duration_100ns(dec->demux);
    uint64_t packet_index = span_100ns ? pos_100ns * total_packets / span_100ns : 0;
    if (packet_index >= total_packets) packet_index = total_packets - 1;
    asf_demux_seek_to_packet(dec->demux, packet_index);

    dec->reservoir_len = 0;
    dec->last_bitoffset = 0;
    dec->reset_block_lengths = true;
    dec->block_pos = 0;
    for (int ch = 0; ch < MAX_CHANNELS; ch++) {
        memset(dec->frame_out[ch], 0, (size_t) 2 * dec->frame_len * sizeof(float));
        dec->exponents_initialized[ch] = false;
    }
    dec->pcm_buf_count = 0;
    dec->pcm_buf_pos = 0;
    dec->skip_frames_remaining = (uint64_t) dec->frame_len * 2;
    dec->consecutive_errors = 0;
    dec->flush_done = false;
    return true;
}
