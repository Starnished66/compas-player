#include "aac_decoder.h"
#include "../../demux/mp4/mp4_demux.h"
#include "neaacdec.h"

#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define ADTS_MAX_FRAME_BYTES 8192 /* frame_length is a 13-bit field, max 8191 */
#define AAC_MAX_CHANNELS 8
#define AAC_MAX_FRAME_SAMPLES (2048 * AAC_MAX_CHANNELS) /* generous: HE-AAC frameSize up to 2048/ch */
#define AAC_MAX_CONSECUTIVE_ERRORS 5
#define AAC_STREAM_MAX_SCAN_BYTES 16384

typedef enum {
    AAC_SOURCE_ADTS,
    AAC_SOURCE_MP4,
    AAC_SOURCE_STREAM
} aac_source_type_t;

struct aac_decoder {
    aac_source_type_t source_type;

    /* AAC_SOURCE_ADTS */
    FILE * f;
    uint64_t * frame_offsets;
    uint64_t frame_count;

    /* AAC_SOURCE_STREAM: incremental ADTS input, owned by the caller. */
    aac_stream_read_cb_t stream_read_cb;
    void * stream_user_data;

    /* AAC_SOURCE_MP4 */
    mp4_demux_t * demux;

    uint64_t current_frame_index;
    unsigned int consecutive_errors;

    NeAACDecHandle handle;
    unsigned int channels;
    unsigned int sample_rate;
    unsigned int frame_size; /* PCM frames per access unit */
    uint64_t total_pcm_frames;
    uint64_t pcm_position;
    uint64_t startup_pcm_frames;
    uint64_t mp4_priming_frames;

    int16_t carry_buffer[AAC_MAX_FRAME_SAMPLES];
    uint64_t carry_frames;
    uint64_t carry_read_pos;
};

static bool parse_adts_header(const uint8_t * h, unsigned int * out_frame_length) {
    if (h[0] != 0xFF || (h[1] & 0xF0) != 0xF0) return false; /* 12-bit syncword 0xFFF */
    unsigned int frame_length = ((unsigned int) (h[3] & 0x03) << 11) | ((unsigned int) h[4] << 3) | ((h[5] >> 5) & 0x07);
    if (frame_length < 7) return false;
    *out_frame_length = frame_length;
    return true;
}

/* Raw AAC files may carry one ID3v2 tag before the first ADTS frame. The
 * declared size is synchsafe and excludes the ten-byte header and, for v2.4
 * tags with a footer, excludes the footer too. Seek over the body without
 * allocating based on tag metadata, and require the complete tag to exist. */
static bool skip_leading_id3v2(FILE * f) {
    uint8_t header[10];
    if (fseek(f, 0, SEEK_SET) != 0) return false;
    size_t got = fread(header, 1, 3, f);
    if (got != 3) return ferror(f) == 0 && fseek(f, 0, SEEK_SET) == 0;
    if (memcmp(header, "ID3", 3) != 0) return fseek(f, 0, SEEK_SET) == 0;
    if (fread(header + 3, 1, sizeof(header) - 3, f) != sizeof(header) - 3) return false;

    uint8_t version = header[3];
    uint8_t revision = header[4];
    uint8_t flags = header[5];
    if (version < 2 || version > 4 || revision == 0xFF) return false;
    uint8_t allowed_flags = version == 2 ? 0xC0 : version == 3 ? 0xE0 : 0xF0;
    if ((flags & (uint8_t) ~allowed_flags) != 0) return false;

    uint32_t tag_size = 0;
    for (unsigned int i = 6; i < 10; ++i) {
        if ((header[i] & 0x80) != 0) return false;
        tag_size = (tag_size << 7) | header[i];
    }
    bool has_footer = version == 4 && (flags & 0x10) != 0;
    long body_start = ftell(f);
    if (body_start < 0 || fseek(f, 0, SEEK_END) != 0) return false;
    long file_end = ftell(f);
    uint64_t full_tag_size = (uint64_t)tag_size + (has_footer ? 10U : 0U);
    if (file_end < body_start || (uint64_t)(file_end - body_start) < full_tag_size) return false;

    if (has_footer) {
        long footer_pos = body_start + (long)tag_size;
        uint8_t footer[10];
        if (fseek(f, footer_pos, SEEK_SET) != 0 || fread(footer, 1, sizeof(footer), f) != sizeof(footer)) return false;
        if (memcmp(footer, "3DI", 3) != 0 || footer[3] != version || footer[4] != revision ||
            footer[5] != flags || memcmp(footer + 6, header + 6, 4) != 0) return false;
    }

    long tag_end = body_start + (long)full_tag_size;
    return fseek(f, tag_end, SEEK_SET) == 0;
}

/* Scans the whole file up front, recording each ADTS frame's byte offset.
 * Cheap (header parsing only) and gives O(1) seek lookups and an exact
 * frame count for duration. */
static bool prescan_adts(FILE * f, uint64_t ** out_offsets, uint64_t * out_count) {
    *out_offsets = NULL;
    *out_count = 0;
    if (!skip_leading_id3v2(f)) return false;
    long file_start = ftell(f);
    if (file_start < 0 || fseek(f, 0, SEEK_END) != 0) return false;
    long file_end = ftell(f);
    if (file_end < file_start || fseek(f, file_start, SEEK_SET) != 0) return false;

    uint64_t capacity = 1024;
    uint64_t count = 0;
    uint64_t * offsets = malloc(sizeof(uint64_t) * capacity);
    if (!offsets) {
        *out_offsets = NULL;
        *out_count = 0;
        return false;
    }

    while (1) {
        long pos = ftell(f);
        if (pos < 0 || pos > file_end) break;
        uint8_t header[7];
        if (fread(header, 1, sizeof(header), f) != sizeof(header)) break;

        unsigned int frame_length;
        if (!parse_adts_header(header, &frame_length)) break;
        if (frame_length <= 7 || (uint64_t)frame_length > (uint64_t)(file_end - pos)) break;

        if (count == capacity) {
            /* Safely grow the frame offset table, stopping the scan and
             * preserving existing offsets if realloc fails. */
            if (capacity > UINT64_MAX / 2) break;
            uint64_t new_capacity = capacity * 2;
            if (new_capacity > SIZE_MAX / sizeof(*offsets)) break;
            uint64_t * grown = realloc(offsets, sizeof(uint64_t) * new_capacity);
            if (!grown) break;
            offsets = grown;
            capacity = new_capacity;
        }
        offsets[count++] = (uint64_t) pos;

        long next = pos + (long) frame_length;
        if (fseek(f, next, SEEK_SET) != 0) break;
    }

    *out_offsets = offsets;
    *out_count = count;
    return count > 0;
}

/* Reads one compressed access unit (frame_index'th) into buf, regardless of
 * source framing. Returns its size, or 0 on failure/out of range. */
static unsigned int read_compressed_frame(aac_decoder_t * dec, uint64_t frame_index, uint8_t * buf, unsigned int buf_size) {
    if (dec->source_type == AAC_SOURCE_ADTS) {
        if (frame_index >= dec->frame_count) return 0;
        if (dec->frame_offsets[frame_index] > LONG_MAX ||
            fseek(dec->f, (long) dec->frame_offsets[frame_index], SEEK_SET) != 0) return 0;

        if (fread(buf, 1, 7, dec->f) != 7) return 0;
        unsigned int frame_length;
        if (!parse_adts_header(buf, &frame_length)) return 0;
        if (frame_length > buf_size || frame_length <= 7) return 0;
        if (fread(buf + 7, 1, frame_length - 7, dec->f) != frame_length - 7) return 0;
        return frame_length;
    }

    if (dec->source_type == AAC_SOURCE_STREAM) {
        /* A network read may begin between frames after a reconnect or a
         * malformed packet. Keep a seven-byte sliding window until the
         * next valid ADTS sync/header rather than ending playback forever
         * on the first stray byte. The bounded 13-bit ADTS length prevents
         * an attacker/server error from overflowing frame_buf. Capped at
         * AAC_STREAM_MAX_SCAN_BYTES so corrupt streams do not loop unboundedly. */
        if (dec->stream_read_cb(dec->stream_user_data, buf, 7) != 7) return 0;
        unsigned int frame_length;
        size_t scanned_bytes = 0;
        while (!parse_adts_header(buf, &frame_length) || frame_length > buf_size) {
            if (++scanned_bytes > AAC_STREAM_MAX_SCAN_BYTES) return 0;
            memmove(buf, buf + 1, 6);
            if (dec->stream_read_cb(dec->stream_user_data, buf + 6, 1) != 1) return 0;
        }
        if (frame_length <= 7) return 0;
        if (dec->stream_read_cb(dec->stream_user_data, buf + 7, frame_length - 7) != frame_length - 7) return 0;
        return frame_length;
    }

    /* AAC_SOURCE_MP4: no ADTS header, the container already delimits frames */
    uint32_t size;
    if (!mp4_demux_read_sample(dec->demux, (uint32_t) frame_index, buf, buf_size, &size)) return 0;
    return size;
}

static bool decode_frame_bytes(aac_decoder_t * dec, uint8_t * frame_buf, unsigned int frame_length) {
    NeAACDecFrameInfo info;
    memset(&info, 0, sizeof(info));
    void * samples = NeAACDecDecode(dec->handle, &info, frame_buf, frame_length);
    if (info.error != 0 || !samples || info.channels == 0 || info.channels > AAC_MAX_CHANNELS ||
        (dec->channels && info.channels != dec->channels) ||
        (dec->sample_rate && info.samplerate != dec->sample_rate)) return false;

    /* info.samples is the total interleaved sample count across all
     * channels (i.e. PCM frames * channels), matching FAAD2's documented
     * usage convention. */
    uint64_t total_samples = info.samples;
    if (total_samples > AAC_MAX_FRAME_SAMPLES || total_samples % info.channels != 0) return false;
    memcpy(dec->carry_buffer, samples, (size_t) total_samples * sizeof(int16_t));

    dec->carry_frames = total_samples / info.channels;
    dec->carry_read_pos = 0;

    dec->current_frame_index++;
    return true;
}

static bool decode_next_frame_ex(aac_decoder_t * dec, decoder_read_status_t * out_status) {
    uint64_t total_count = (dec->source_type == AAC_SOURCE_ADTS) ? dec->frame_count :
                           (dec->source_type == AAC_SOURCE_MP4) ? mp4_demux_get_sample_count(dec->demux) : 0;
    if (dec->source_type != AAC_SOURCE_STREAM && dec->current_frame_index >= total_count) {
        if (out_status) *out_status = DECODER_READ_EOF;
        return false;
    }

    uint8_t frame_buf[ADTS_MAX_FRAME_BYTES];
    unsigned int frame_length = read_compressed_frame(dec, dec->current_frame_index, frame_buf, sizeof(frame_buf));
    if (frame_length == 0) {
        if (dec->source_type != AAC_SOURCE_STREAM && dec->current_frame_index >= total_count) {
            if (out_status) *out_status = DECODER_READ_EOF;
            return false;
        }
        dec->consecutive_errors++;
        if (dec->source_type != AAC_SOURCE_STREAM) dec->current_frame_index++;
        if (dec->consecutive_errors >= AAC_MAX_CONSECUTIVE_ERRORS) {
            if (out_status) *out_status = DECODER_READ_FATAL_ERROR;
            return false;
        }
        if (out_status) *out_status = DECODER_READ_RECOVERABLE_ERROR;
        return false;
    }

    if (!decode_frame_bytes(dec, frame_buf, frame_length)) {
        dec->consecutive_errors++;
        if (dec->source_type != AAC_SOURCE_STREAM) dec->current_frame_index++;
        if (dec->consecutive_errors >= AAC_MAX_CONSECUTIVE_ERRORS) {
            if (out_status) *out_status = DECODER_READ_FATAL_ERROR;
            return false;
        }
        if (out_status) *out_status = DECODER_READ_RECOVERABLE_ERROR;
        return false;
    }

    dec->consecutive_errors = 0;
    if (out_status) *out_status = DECODER_READ_OK;
    return true;
}

static bool decode_next_frame(aac_decoder_t * dec) {
    return decode_next_frame_ex(dec, NULL);
}

static void configure_decoder(NeAACDecHandle handle) {
    NeAACDecConfigurationPtr config = NeAACDecGetCurrentConfiguration(handle);
    config->outputFormat = FAAD_FMT_16BIT;
    NeAACDecSetConfiguration(handle, config);
}

/* Shared setup once the source-specific fields (frame_offsets/frame_count,
 * or demux) and the first init call are done: prime the decoder past AAC's
 * inherent encoder/decoder delay (the first frame, sometimes more, routinely
 * decodes to zero samples -- using that to establish frame_size would make
 * total_pcm_frames come out as 0, which corrupts caller buffer sizing) and
 * compute the duration estimate. */
static bool finish_open(aac_decoder_t * dec, uint64_t total_frame_count) {
    while (dec->carry_frames == 0) {
        if (!decode_next_frame(dec)) return false;
    }

    dec->frame_size = (unsigned int) dec->carry_frames;
    uint64_t priming_frames_consumed = dec->current_frame_index - 1;
    dec->startup_pcm_frames = priming_frames_consumed * dec->frame_size;
    dec->total_pcm_frames = (total_frame_count - priming_frames_consumed) * dec->frame_size;
    if (dec->source_type == AAC_SOURCE_MP4) {
        uint64_t metadata_priming = 0, metadata_playable = 0;
        if (mp4_demux_get_gapless_trim(dec->demux, &metadata_priming, &metadata_playable)) {
            dec->mp4_priming_frames = metadata_priming;
            dec->total_pcm_frames = metadata_playable;
            uint64_t trim = metadata_priming > dec->startup_pcm_frames ?
                            metadata_priming - dec->startup_pcm_frames : 0;
            while (trim > 0) {
                uint64_t available = dec->carry_frames - dec->carry_read_pos;
                if (trim < available) {
                    dec->carry_read_pos += trim;
                    trim = 0;
                    break;
                }
                trim -= available;
                dec->carry_read_pos = dec->carry_frames;
                if (trim && !decode_next_frame(dec)) return false;
            }
        }
    }
    dec->pcm_position = 0;
    return true;
}

static aac_decoder_t * aac_open_adts_file_stream(FILE * f);

aac_decoder_t * aac_open_file(const char * path) {
    return aac_open_adts_file_stream(fopen(path, "rb"));
}

static aac_decoder_t * aac_open_adts_file_stream(FILE * f) {
    if (!f) return NULL;

    uint64_t * offsets;
    uint64_t count;
    if (!prescan_adts(f, &offsets, &count)) {
        free(offsets);
        fclose(f);
        return NULL;
    }

    NeAACDecHandle handle = NeAACDecOpen();
    if (!handle) {
        free(offsets);
        fclose(f);
        return NULL;
    }
    configure_decoder(handle);

    uint8_t first_frame[ADTS_MAX_FRAME_BYTES];
    if (offsets[0] > LONG_MAX || fseek(f, (long) offsets[0], SEEK_SET) != 0) {
        NeAACDecClose(handle);
        free(offsets);
        fclose(f);
        return NULL;
    }
    if (fread(first_frame, 1, 7, f) != 7) {
        NeAACDecClose(handle);
        free(offsets);
        fclose(f);
        return NULL;
    }
    unsigned int first_frame_length;
    if (!parse_adts_header(first_frame, &first_frame_length) ||
        fread(first_frame + 7, 1, first_frame_length - 7, f) != first_frame_length - 7) {
        NeAACDecClose(handle);
        free(offsets);
        fclose(f);
        return NULL;
    }

    unsigned long init_sample_rate;
    unsigned char init_channels;
    long init_consumed = NeAACDecInit(handle, first_frame, first_frame_length, &init_sample_rate, &init_channels);
    if (init_consumed < 0 || init_sample_rate == 0 || init_channels == 0) {
        NeAACDecClose(handle);
        free(offsets);
        fclose(f);
        return NULL;
    }

    aac_decoder_t * dec = calloc(1, sizeof(*dec));
    if (!dec) {
        NeAACDecClose(handle);
        free(offsets);
        fclose(f);
        return NULL;
    }
    dec->source_type = AAC_SOURCE_ADTS;
    dec->f = f;
    dec->frame_offsets = offsets;
    dec->frame_count = count;
    dec->handle = handle;
    dec->sample_rate = (unsigned int) init_sample_rate;
    dec->channels = (unsigned int) init_channels;

    dec->frame_size = 1024; /* replaced by first non-empty decode below */

    if (!finish_open(dec, count)) {
        aac_close(dec);
        return NULL;
    }
    return dec;
}

static aac_decoder_t * aac_open_demux(mp4_demux_t * demux) {
    if (!demux) return NULL;

    char fourcc[5];
    mp4_demux_get_codec_fourcc(demux, fourcc);
    if (strcmp(fourcc, "mp4a") != 0) {
        mp4_demux_close(demux);
        return NULL;
    }

    uint32_t config_size;
    const uint8_t * config = mp4_demux_get_codec_config(demux, &config_size);
    if (!config || config_size == 0) {
        mp4_demux_close(demux);
        return NULL;
    }

    NeAACDecHandle handle = NeAACDecOpen();
    if (!handle) {
        mp4_demux_close(demux);
        return NULL;
    }
    configure_decoder(handle);

    unsigned long init_sample_rate;
    unsigned char init_channels;
    /* NeAACDecInit2 takes an explicit AudioSpecificConfig -- unlike
     * NeAACDecInit, which expects to find its own ADTS/ADIF sync headers to
     * auto-detect config from, MP4-contained frames are raw/bare with no
     * such headers, framed entirely by the container instead. */
    if (NeAACDecInit2(handle, (unsigned char *) config, config_size, &init_sample_rate, &init_channels) != 0 ||
        init_sample_rate == 0 || init_channels == 0) {
        NeAACDecClose(handle);
        mp4_demux_close(demux);
        return NULL;
    }

    aac_decoder_t * dec = calloc(1, sizeof(*dec));
    if (!dec) {
        NeAACDecClose(handle);
        mp4_demux_close(demux);
        return NULL;
    }
    dec->source_type = AAC_SOURCE_MP4;
    dec->demux = demux;
    dec->handle = handle;
    dec->sample_rate = (unsigned int) init_sample_rate;
    dec->channels = (unsigned int) init_channels;
    dec->frame_size = 1024;
    mp4_demux_set_pcm_sample_rate(demux, dec->sample_rate);

    if (!finish_open(dec, mp4_demux_get_sample_count(demux))) {
        aac_close(dec);
        return NULL;
    }
    return dec;
}

aac_decoder_t * aac_open_file_mp4(const char * path) {
    return aac_open_demux(mp4_demux_open(path));
}

aac_decoder_t * aac_open_mp4_file_stream(FILE * stream) {
    return aac_open_demux(mp4_demux_open_stream(stream));
}

aac_decoder_t * aac_open_stream(aac_stream_read_cb_t read_cb, void * user_data) {
    if (!read_cb) return NULL;

    aac_decoder_t * dec = calloc(1, sizeof(*dec));
    if (!dec) return NULL;
    dec->source_type = AAC_SOURCE_STREAM;
    dec->stream_read_cb = read_cb;
    dec->stream_user_data = user_data;
    dec->handle = NeAACDecOpen();
    if (!dec->handle) { free(dec); return NULL; }
    configure_decoder(dec->handle);

    uint8_t first_frame[ADTS_MAX_FRAME_BYTES];
    unsigned int first_frame_length = read_compressed_frame(dec, 0, first_frame, sizeof(first_frame));
    if (first_frame_length == 0) { aac_close(dec); return NULL; }

    unsigned long init_sample_rate;
    unsigned char init_channels;
    if (NeAACDecInit(dec->handle, first_frame, first_frame_length, &init_sample_rate, &init_channels) < 0 ||
        init_sample_rate == 0 || init_channels == 0 || init_channels > AAC_MAX_CHANNELS) {
        aac_close(dec);
        return NULL;
    }
    dec->sample_rate = (unsigned int) init_sample_rate;
    dec->channels = (unsigned int) init_channels;

    /* The frame used for auto-configuration is still the first compressed
     * access unit and must also be decoded; NeAACDecInit only inspects it.
     * AAC priming can yield zero PCM for one or more initial frames, so keep
     * feeding frames until actual output establishes frame_size. */
    if (!decode_frame_bytes(dec, first_frame, first_frame_length)) {
        aac_close(dec);
        return NULL;
    }
    while (dec->carry_frames == 0) {
        if (!decode_next_frame(dec)) { aac_close(dec); return NULL; }
    }
    dec->frame_size = (unsigned int) dec->carry_frames;
    dec->total_pcm_frames = 0; /* live/unbounded */
    return dec;
}

unsigned int aac_get_channels(const aac_decoder_t * dec) {
    return dec->channels;
}

unsigned int aac_get_sample_rate(const aac_decoder_t * dec) {
    return dec->sample_rate;
}

uint64_t aac_get_total_pcm_frame_count(const aac_decoder_t * dec) {
    return dec->total_pcm_frames;
}

decoder_read_result_t aac_read_pcm_frames_s16(aac_decoder_t * dec, uint64_t frames_to_read, int16_t * buffer_out) {
    decoder_read_result_t res = { .frames = 0, .status = DECODER_READ_OK };
    if (!dec || !buffer_out) {
        res.status = DECODER_READ_FATAL_ERROR;
        return res;
    }

    while (res.frames < frames_to_read) {
        if (dec->source_type != AAC_SOURCE_STREAM && dec->pcm_position >= dec->total_pcm_frames) {
            res.status = DECODER_READ_EOF;
            break;
        }
        if (dec->carry_read_pos >= dec->carry_frames) {
            decoder_read_status_t status = DECODER_READ_OK;
            if (!decode_next_frame_ex(dec, &status)) {
                if (res.frames > 0) {
                    res.status = DECODER_READ_OK;
                } else {
                    res.status = status;
                }
                break;
            }
        }

        uint64_t available = dec->carry_frames - dec->carry_read_pos;
        uint64_t to_copy = frames_to_read - res.frames;
        if (to_copy > available) to_copy = available;
        if (dec->source_type != AAC_SOURCE_STREAM && to_copy > dec->total_pcm_frames - dec->pcm_position)
            to_copy = dec->total_pcm_frames - dec->pcm_position;

        memcpy(buffer_out + res.frames * dec->channels,
               dec->carry_buffer + dec->carry_read_pos * dec->channels,
               (size_t) to_copy * dec->channels * sizeof(int16_t));

        dec->carry_read_pos += to_copy;
        res.frames += to_copy;
        dec->pcm_position += to_copy;
    }

    return res;
}

bool aac_seek_to_pcm_frame(aac_decoder_t * dec, uint64_t frame_index) {
    if (!dec) return false;
    if (dec->source_type == AAC_SOURCE_STREAM) return false;
    if (frame_index > dec->total_pcm_frames) frame_index = dec->total_pcm_frames;

    uint64_t total_frame_count = (dec->source_type == AAC_SOURCE_ADTS) ? dec->frame_count : mp4_demux_get_sample_count(dec->demux);
    if (frame_index == dec->total_pcm_frames) {
        dec->current_frame_index = total_frame_count;
        dec->carry_frames = dec->carry_read_pos = 0;
        dec->pcm_position = frame_index;
        return true;
    }
    uint64_t target_frame;
    uint64_t discard = 0;
    if (dec->source_type == AAC_SOURCE_MP4) {
        uint64_t extra_startup = dec->startup_pcm_frames > dec->mp4_priming_frames ?
                                 dec->startup_pcm_frames - dec->mp4_priming_frames : 0;
        uint32_t mp4_target;
        if (frame_index > UINT64_MAX - extra_startup ||
            !mp4_demux_map_pcm_frame(dec->demux, frame_index + extra_startup, &mp4_target, &discard)) return false;
        target_frame = mp4_target;
    } else {
        uint64_t source_frame = frame_index + dec->startup_pcm_frames;
        target_frame = dec->frame_size ? (uint32_t)(source_frame / dec->frame_size) : 0;
        discard = dec->frame_size ? source_frame % dec->frame_size : 0;
    }
    if (target_frame >= total_frame_count) {
        dec->current_frame_index = total_frame_count;
        dec->carry_frames = dec->carry_read_pos = 0;
        dec->pcm_position = frame_index;
        return true;
    }
    /* AAC state needs a short run-up after a cold reset. Decode two access
     * units before the target and discard their PCM, then trim within the
     * target unit to make the result sample-accurate. */
    uint8_t frame_buf[ADTS_MAX_FRAME_BYTES];
    uint64_t start_frame = target_frame > 2 ? target_frame - 2 : 0;
    unsigned int frame_length;
    /* A damaged run-up frame is not fatal: start closer to the target. */
    while ((frame_length = read_compressed_frame(dec, start_frame, frame_buf, sizeof(frame_buf))) == 0) {
        if (start_frame >= target_frame) return false;
        start_frame++;
    }

    /* Initialise a fresh handle first so a failed seek leaves the old handle
     * and position untouched. */
    NeAACDecHandle fresh = NeAACDecOpen();
    if (!fresh) return false;
    configure_decoder(fresh);

    unsigned long sample_rate;
    unsigned char channels;
    bool init_ok;
    if (dec->source_type == AAC_SOURCE_ADTS) {
        init_ok = NeAACDecInit(fresh, frame_buf, frame_length, &sample_rate, &channels) >= 0;
    } else {
        uint32_t config_size;
        const uint8_t * config = mp4_demux_get_codec_config(dec->demux, &config_size);
        init_ok = NeAACDecInit2(fresh, (unsigned char *) config, config_size, &sample_rate, &channels) == 0;
    }
    if (!init_ok) {
        NeAACDecClose(fresh);
        return false;
    }
    NeAACDecClose(dec->handle);
    dec->handle = fresh;

    dec->current_frame_index = start_frame;
    dec->carry_frames = 0;
    dec->carry_read_pos = 0;
    dec->consecutive_errors = 0;

    /* Recoverable errors in the run-up skip that frame; fail only if no
     * frame decodes. */
    bool decoded = false;
    while (dec->current_frame_index <= target_frame) {
        decoder_read_status_t status = DECODER_READ_OK;
        dec->carry_frames = dec->carry_read_pos = 0;
        if (decode_next_frame_ex(dec, &status)) {
            decoded = true;
            if (dec->current_frame_index <= target_frame) dec->carry_read_pos = dec->carry_frames;
        } else if (status != DECODER_READ_RECOVERABLE_ERROR) {
            return false;
        }
    }
    if (!decoded) return false;
    dec->carry_read_pos = (uint64_t)discard < dec->carry_frames ? discard : dec->carry_frames;
    dec->pcm_position = frame_index;
    return true;
}

void aac_close(aac_decoder_t * dec) {
    if (!dec) return;
    if (dec->handle) NeAACDecClose(dec->handle);
    if (dec->f) fclose(dec->f);
    if (dec->demux) mp4_demux_close(dec->demux);
    free(dec->frame_offsets);
    free(dec);
}
