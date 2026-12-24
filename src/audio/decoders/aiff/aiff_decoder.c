#include "aiff_decoder.h"
#include "../../../core/math/byte_order.h"
#include "../../engine/audio_helpers.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AIFF_MAX_CHUNK_FRAMES 8192

struct aiff_decoder {
    FILE * f;
    unsigned int channels;
    unsigned int sample_rate;
    unsigned int bits_per_sample;
    bool little_endian; /* AIFC 'sowt' compression type: PCM stored little-endian */
    uint64_t total_frames;
    long data_start_offset; /* file offset where SSND sample data begins */
    uint64_t current_frame;

    uint8_t * raw_buffer;
    size_t raw_buffer_capacity_bytes;
    uint64_t max_chunk_frames;
};

static bool checked_mul_size(size_t a, size_t b, size_t * out) {
    if (a != 0 && b > SIZE_MAX / a) return false;
    *out = a * b;
    return true;
}

/* AIFF stores sample rate as an 80-bit IEEE 754 extended precision float. */
static double read_ieee80_extended(const uint8_t bytes[10]) {
    int sign = (bytes[0] & 0x80) ? -1 : 1;
    int exponent = ((bytes[0] & 0x7F) << 8) | bytes[1];

    uint64_t mantissa = 0;
    for (int i = 0; i < 8; i++) mantissa = (mantissa << 8) | bytes[2 + i];

    if (exponent == 0 && mantissa == 0) return 0.0;

    double value = (double) mantissa * pow(2.0, (double) (exponent - 16383 - 63));
    return sign * value;
}

/* Where the FORM chunk and the file end. */
typedef struct {
    bool aifc;
    uint64_t form_end;
    uint64_t file_end;
    /* Some existing files omit the final odd-sized SSND pad byte; tolerate
     * its absence whether FORM's size counts that missing byte or not. */
    bool size_counts_missing_pad;
    bool saw_missing_pad;
} aiff_form_t;

typedef struct {
    char id[5];
    uint32_t size;
    uint64_t data_start;
    long next;
} aiff_chunk_t;

static bool read_form(FILE * f, aiff_form_t * form) {
    uint8_t header[12];
    if (fread(header, 1, sizeof(header), f) != sizeof(header) || memcmp(header, "FORM", 4) != 0) return false;
    form->aifc = memcmp(header + 8, "AIFC", 4) == 0;
    if (!form->aifc && memcmp(header + 8, "AIFF", 4) != 0) return false;

    uint32_t form_size = load_be32(header + 4);
    if (form_size < 4 || fseek(f, 0, SEEK_END) != 0) return false;
    long file_end = ftell(f);
    uint64_t form_end = 8U + (uint64_t)form_size;
    if (file_end < 0 || form_end > (uint64_t)LONG_MAX || form_end > (uint64_t)file_end + 1U ||
        fseek(f, 12, SEEK_SET) != 0)
        return false;
    form->file_end = (uint64_t)file_end;
    form->size_counts_missing_pad = form_end > form->file_end;
    form->form_end = form->size_counts_missing_pad ? form->file_end : form_end;
    return true;
}

/* Reads a chunk's header. False when there is no further usable chunk. */
static bool next_chunk(FILE * f, aiff_form_t * form, aiff_chunk_t * chunk) {
    long start = ftell(f);
    if (start < 0 || (uint64_t)start > form->form_end || form->form_end - (uint64_t)start < 8) return false;
    uint8_t header[8];
    if (fread(header, 1, sizeof(header), f) != sizeof(header)) return false;
    memcpy(chunk->id, header, 4);
    chunk->id[4] = '\0';
    chunk->size = load_be32(header + 4);
    chunk->data_start = (uint64_t)start + sizeof(header);

    uint64_t data_end = chunk->data_start + chunk->size;
    if (data_end > form->form_end) return false;
    /* Chunks are padded to an even number of bytes. */
    uint64_t next = data_end + (chunk->size & 1U);
    if (next > form->form_end) {
        if (strcmp(chunk->id, "SSND") != 0 || data_end != form->file_end) return false;
        form->saw_missing_pad = true;
        next = data_end;
    }
    if (next > (uint64_t)LONG_MAX) return false;
    chunk->next = (long)next;
    return true;
}

static bool read_comm(FILE * f, const aiff_chunk_t * chunk, bool aifc, aiff_decoder_t * dec) {
    uint8_t comm[18];
    if (fread(comm, 1, sizeof(comm), f) != sizeof(comm)) return false;
    dec->channels = load_be16(comm);
    dec->total_frames = load_be32(comm + 2);
    dec->bits_per_sample = load_be16(comm + 6);
    dec->sample_rate = (unsigned int) read_ieee80_extended(comm + 8);
    dec->little_endian = false;
    if (!aifc) return true;

    /* AIFC: a compressionType follows COMM's normal 18 bytes. Accept
     * only uncompressed big-endian NONE and little-endian sowt PCM. */
    uint8_t comp_type[4];
    if (chunk->size < 22 || fread(comp_type, 1, sizeof(comp_type), f) != sizeof(comp_type)) return false;
    dec->little_endian = memcmp(comp_type, "sowt", 4) == 0;
    return dec->little_endian || memcmp(comp_type, "NONE", 4) == 0;
}

/* Finds where the samples are. They are read later, on demand. */
static bool read_ssnd(FILE * f, const aiff_form_t * form, const aiff_chunk_t * chunk, aiff_decoder_t * dec,
                      uint64_t * data_bytes) {
    uint8_t header[8];
    if (chunk->size < sizeof(header) || fread(header, 1, sizeof(header), f) != sizeof(header)) return false;
    uint32_t data_offset = load_be32(header);
    if (data_offset > chunk->size - sizeof(header)) return false;
    uint64_t data_start = chunk->data_start + sizeof(header) + data_offset;
    if (data_start > (uint64_t)LONG_MAX || data_start > form->form_end) return false;
    dec->data_start_offset = (long)data_start;
    *data_bytes = (uint64_t)chunk->size - sizeof(header) - data_offset;
    return true;
}

static bool read_chunks(FILE * f, aiff_decoder_t * dec) {
    aiff_form_t form = { 0 };
    if (!read_form(f, &form)) return false;
    bool have_comm = false;
    bool have_ssnd = false;
    uint64_t ssnd_data_bytes = 0;
    aiff_chunk_t chunk;
    while (!(have_comm && have_ssnd) && next_chunk(f, &form, &chunk)) {
        if (strcmp(chunk.id, "COMM") == 0 && chunk.size >= 18) {
            if (!read_comm(f, &chunk, form.aifc, dec)) return false;
            have_comm = true;
        } else if (strcmp(chunk.id, "SSND") == 0) {
            if (!read_ssnd(f, &form, &chunk, dec, &ssnd_data_bytes)) return false;
            have_ssnd = true;
        }
        if (fseek(f, chunk.next, SEEK_SET) != 0) break;
    }
    if (!have_comm || !have_ssnd || (form.size_counts_missing_pad && !form.saw_missing_pad)) return false;
    if (dec->channels == 0 || dec->channels > 8 ||
        (dec->bits_per_sample != 8 && dec->bits_per_sample != 16 &&
         dec->bits_per_sample != 24 && dec->bits_per_sample != 32)) return false;
    return dec->total_frames * (uint64_t)dec->channels * (dec->bits_per_sample / 8) <= ssnd_data_bytes;
}

aiff_decoder_t * aiff_open_stream(FILE * f) {
    if (!f) return NULL;
    aiff_decoder_t * dec = calloc(1, sizeof(*dec));
    size_t frame_bytes = 0;
    if (dec && read_chunks(f, dec) &&
        checked_mul_size((size_t) dec->channels, (size_t) (dec->bits_per_sample / 8), &frame_bytes) &&
        checked_mul_size((size_t) AIFF_MAX_CHUNK_FRAMES, frame_bytes, &dec->raw_buffer_capacity_bytes) &&
        (dec->raw_buffer = malloc(dec->raw_buffer_capacity_bytes)) != NULL &&
        fseek(f, dec->data_start_offset, SEEK_SET) == 0) {
        dec->f = f;
        dec->max_chunk_frames = AIFF_MAX_CHUNK_FRAMES;
        return dec;
    }
    if (dec) free(dec->raw_buffer);
    free(dec);
    fclose(f);
    return NULL;
}

unsigned int aiff_get_channels(const aiff_decoder_t * dec) {
    return dec ? dec->channels : 0;
}

unsigned int aiff_get_sample_rate(const aiff_decoder_t * dec) {
    return dec ? dec->sample_rate : 0;
}

unsigned int aiff_get_bits_per_sample(const aiff_decoder_t * dec) {
    return dec ? dec->bits_per_sample : 0;
}

uint64_t aiff_get_total_pcm_frame_count(const aiff_decoder_t * dec) {
    return dec ? dec->total_frames : 0;
}

decoder_read_result_t aiff_read_pcm_frames_s16(aiff_decoder_t * dec, uint64_t frames_to_read, int16_t * buffer_out) {
    decoder_read_result_t res = { .frames = 0, .status = DECODER_READ_OK };
    if (!dec || !dec->f || !dec->raw_buffer || !buffer_out) {
        res.status = DECODER_READ_FATAL_ERROR;
        return res;
    }

    if (dec->current_frame >= dec->total_frames) {
        res.status = DECODER_READ_EOF;
        return res;
    }

    unsigned int bytes_per_sample = dec->bits_per_sample / 8;
    size_t frame_bytes = (size_t) dec->channels * bytes_per_sample;
    if (frame_bytes == 0) {
        res.status = DECODER_READ_FATAL_ERROR;
        return res;
    }

    uint64_t total_frames_left = dec->total_frames - dec->current_frame;
    if (frames_to_read > total_frames_left) {
        frames_to_read = total_frames_left;
    }

    while (res.frames < frames_to_read) {
        uint64_t chunk = frames_to_read - res.frames;
        if (chunk > dec->max_chunk_frames) {
            chunk = dec->max_chunk_frames;
        }

        size_t bytes_to_read = (size_t) chunk * frame_bytes;
        size_t bytes_read = fread(dec->raw_buffer, 1, bytes_to_read, dec->f);
        uint64_t frames_read = bytes_read / frame_bytes;

        if (frames_read == 0) {
            if (feof(dec->f)) {
                res.status = DECODER_READ_EOF;
                break;
            } else if (ferror(dec->f)) {
                res.status = DECODER_READ_FATAL_ERROR;
                break;
            } else {
                res.status = DECODER_READ_EOF;
                break;
            }
        }

        size_t sample_count = (size_t) frames_read * dec->channels;
        int16_t * out_ptr = buffer_out + (size_t) res.frames * dec->channels;

        for (size_t i = 0; i < sample_count; i++) {
            const uint8_t * s = dec->raw_buffer + i * bytes_per_sample;
            int32_t sample;

            if (dec->bits_per_sample == 8) {
                sample = (int32_t) ((int8_t) s[0]) * 256; /* AIFF 8-bit PCM is signed */
            } else if (dec->bits_per_sample == 16) {
                sample = dec->little_endian ? (int16_t) (s[0] | (s[1] << 8))
                                             : (int16_t) ((s[0] << 8) | s[1]);
            } else if (dec->bits_per_sample == 24) { /* keep the top 16 bits */
                int32_t s24 = dec->little_endian
                    ? (int32_t) ((uint32_t) s[0] | ((uint32_t) s[1] << 8) | ((uint32_t) s[2] << 16))
                    : (int32_t) (((uint32_t) s[0] << 16) | ((uint32_t) s[1] << 8) | (uint32_t) s[2]);
                if (s24 & 0x800000) s24 |= (int32_t) 0xFF000000; /* sign-extend */
                sample = s24 >> 8;
            } else { /* 32-bit: retain the most significant 16 bits */
                uint32_t s32 = dec->little_endian
                    ? ((uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24))
                    : (((uint32_t)s[0] << 24) | ((uint32_t)s[1] << 16) | ((uint32_t)s[2] << 8) | (uint32_t)s[3]);
                uint32_t top = s32 >> 16;
                sample = (top & 0x8000U) ? (int32_t)top - 0x10000 : (int32_t)top;
            }

            out_ptr[i] = (int16_t) sample;
        }

        res.frames += frames_read;
        dec->current_frame += frames_read;

        if (frames_read < chunk) {
            if (feof(dec->f)) {
                res.status = DECODER_READ_EOF;
            } else if (ferror(dec->f)) {
                res.status = DECODER_READ_FATAL_ERROR;
            }
            break;
        }
    }

    if (res.frames > 0) {
        res.status = DECODER_READ_OK;
    } else if (res.status == DECODER_READ_OK) {
        res.status = (dec->current_frame >= dec->total_frames) ? DECODER_READ_EOF : DECODER_READ_FATAL_ERROR;
    }

    return res;
}

decoder_read_result_t aiff_read_pcm_frames_s32(aiff_decoder_t * dec, uint64_t frames_to_read, int32_t * buffer_out) {
    decoder_read_result_t res = { .frames = 0, .status = DECODER_READ_OK };
    if (!dec || !dec->f || !buffer_out) {
        res.status = DECODER_READ_FATAL_ERROR;
        return res;
    }

    if (dec->current_frame >= dec->total_frames) {
        res.status = DECODER_READ_EOF;
        return res;
    }

    unsigned int bytes_per_sample = dec->bits_per_sample / 8;
    size_t frame_bytes = (size_t) dec->channels * bytes_per_sample;
    if (frame_bytes == 0) {
        res.status = DECODER_READ_FATAL_ERROR;
        return res;
    }

    uint64_t total_frames_left = dec->total_frames - dec->current_frame;
    if (frames_to_read > total_frames_left) {
        frames_to_read = total_frames_left;
    }

    while (res.frames < frames_to_read) {
        uint64_t chunk = frames_to_read - res.frames;
        if (chunk > dec->max_chunk_frames) {
            chunk = dec->max_chunk_frames;
        }

        size_t bytes_to_read = (size_t) chunk * frame_bytes;
        size_t bytes_read = fread(dec->raw_buffer, 1, bytes_to_read, dec->f);
        uint64_t frames_read = bytes_read / frame_bytes;

        if (frames_read == 0) {
            if (feof(dec->f)) {
                res.status = DECODER_READ_EOF;
                break;
            } else if (ferror(dec->f)) {
                res.status = DECODER_READ_FATAL_ERROR;
                break;
            } else {
                res.status = DECODER_READ_EOF;
                break;
            }
        }

        size_t sample_count = (size_t) frames_read * dec->channels;
        int32_t * out_ptr = buffer_out + (size_t) res.frames * dec->channels;

        for (size_t i = 0; i < sample_count; i++) {
            const uint8_t * s = dec->raw_buffer + i * bytes_per_sample;
            int32_t sample;

            if (dec->bits_per_sample == 8) {
                sample = (int32_t) ((int8_t) s[0]) * 256; /* AIFF 8-bit PCM is signed */
            } else if (dec->bits_per_sample == 16) {
                sample = dec->little_endian ? (int16_t) (s[0] | (s[1] << 8))
                                             : (int16_t) ((s[0] << 8) | s[1]);
            } else if (dec->bits_per_sample == 24) { /* right-justified in low 24 bits for S24_LE */
                int32_t s24 = dec->little_endian
                    ? (int32_t) ((uint32_t) s[0] | ((uint32_t) s[1] << 8) | ((uint32_t) s[2] << 16))
                    : (int32_t) (((uint32_t) s[0] << 16) | ((uint32_t) s[1] << 8) | (uint32_t) s[2]);
                if (s24 & 0x800000) s24 |= (int32_t) 0xFF000000; /* sign-extend */
                sample = s24;
            } else { /* 32-bit: reduce to signed 24-bit ALSA S24_LE range */
                uint32_t s32 = dec->little_endian
                    ? ((uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24))
                    : (((uint32_t)s[0] << 24) | ((uint32_t)s[1] << 16) | ((uint32_t)s[2] << 8) | (uint32_t)s[3]);
                uint32_t top = s32 >> 8;
                sample = (top & 0x800000U) ? (int32_t)top - 0x1000000 : (int32_t)top;
            }

            out_ptr[i] = sample;
        }

        res.frames += frames_read;
        dec->current_frame += frames_read;

        if (frames_read < chunk) {
            if (feof(dec->f)) {
                res.status = DECODER_READ_EOF;
            } else if (ferror(dec->f)) {
                res.status = DECODER_READ_FATAL_ERROR;
            }
            break;
        }
    }

    if (res.frames > 0) {
        res.status = DECODER_READ_OK;
    } else if (res.status == DECODER_READ_OK) {
        res.status = (dec->current_frame >= dec->total_frames) ? DECODER_READ_EOF : DECODER_READ_FATAL_ERROR;
    }

    return res;
}

bool aiff_seek_to_pcm_frame(aiff_decoder_t * dec, uint64_t frame_index) {
    if (!dec || !dec->f) return false;
    if (frame_index > dec->total_frames) frame_index = dec->total_frames;

    unsigned int bytes_per_sample = dec->bits_per_sample / 8;
    size_t frame_bytes = (size_t) dec->channels * bytes_per_sample;
    if (frame_bytes == 0 || dec->data_start_offset < 0 ||
        frame_index > (uint64_t)(LONG_MAX - dec->data_start_offset) / frame_bytes) return false;
    long byte_offset = dec->data_start_offset + (long)(frame_index * frame_bytes);

    if (fseek(dec->f, byte_offset, SEEK_SET) != 0) return false;
    dec->current_frame = frame_index;
    return true;
}

void aiff_close(aiff_decoder_t * dec) {
    if (!dec) return;
    if (dec->f) fclose(dec->f);
    free(dec->raw_buffer);
    free(dec);
}
