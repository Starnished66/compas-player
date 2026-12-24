/* APE container reader modeled on FFmpeg's libavformat/ape.c (LGPL-2.1+). */
#include "ape_demux.h"
#include "../../engine/audio_helpers.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APE_MAX_FRAMES (1U << 16)
#define APE_MAX_BLOCKS (1U << 24)
#define APE_MAX_FRAME_BYTES (16U * 1024U * 1024U)
#define APE_FORMAT_8_BIT 1U
#define APE_FORMAT_PEAK 4U
#define APE_FORMAT_24_BIT 8U
#define APE_FORMAT_SEEK_ELEMENTS 16U
#define APE_FORMAT_CREATE_WAV 32U

typedef struct {
    uint64_t pos;
    uint64_t size;
    uint32_t skip; /* from pos to the first coded bit: bytes, or bits before 3.81 */
} ape_frame_t;

struct ape_demux {
    FILE *f;
    int version;
    uint16_t compression;
    uint16_t channels;
    uint16_t bps;
    uint32_t samplerate;
    uint32_t blocksperframe;
    uint32_t finalframeblocks;
    uint32_t totalframes;
    uint64_t total_samples;
    ape_frame_t *frames;
};

static bool seek_abs(FILE *f, uint64_t off) {
    if (off > LONG_MAX) return false;
    return fseek(f, (long)off, SEEK_SET) == 0;
}

static bool file_size(FILE *f, uint64_t *size) {
    if (fseek(f, 0, SEEK_END)) return false;
    long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET)) return false;
    *size = (uint64_t)n;
    return true;
}

/* Where the frames are, as the headers declare it. */
typedef struct {
    uint64_t file_size;
    uint64_t table_pos; /* seek table: one 32-bit position per frame */
    uint32_t table_len;
    uint64_t first_pos; /* audio from here */
    uint64_t end_pos;   /* to here */
} ape_layout_t;

/* Header of versions 3.98 and later, from just after the version field. */
static bool read_header(ape_demux_t *d, ape_layout_t *l) {
    uint8_t b[46];
    if (fread(b, 1, 46, d->f) != 46) return false;
    uint32_t descriptor_len = audio_read_u32le(b + 2);
    uint32_t header_len = audio_read_u32le(b + 6);
    l->table_len = audio_read_u32le(b + 10);
    uint32_t wav_header_len = audio_read_u32le(b + 14);
    uint64_t audio_len = ((uint64_t)audio_read_u32le(b + 22) << 32) | audio_read_u32le(b + 18);
    uint32_t wav_tail_len = audio_read_u32le(b + 26);
    if (descriptor_len < 52 || descriptor_len > 4096 || header_len < 24 || header_len > 4096) return false;

    if (!seek_abs(d->f, descriptor_len) || fread(b, 1, 24, d->f) != 24) return false;
    d->compression = audio_read_u16le(b);
    d->blocksperframe = audio_read_u32le(b + 4);
    d->finalframeblocks = audio_read_u32le(b + 8);
    d->totalframes = audio_read_u32le(b + 12);
    d->bps = audio_read_u16le(b + 16);
    d->channels = audio_read_u16le(b + 18);
    d->samplerate = audio_read_u32le(b + 20);

    /* Four 32-bit lengths cannot overflow 64 bits. */
    l->table_pos = (uint64_t)descriptor_len + header_len;
    l->first_pos = l->table_pos + l->table_len + wav_header_len;
    if (l->first_pos > l->file_size || wav_tail_len > l->file_size - l->first_pos) return false;
    l->end_pos = l->file_size - wav_tail_len;
    if (audio_len) {
        /* A cut-off file ends before its declared length. */
        if (audio_len > UINT64_MAX - l->first_pos) return false;
        uint64_t declared_end = l->first_pos + audio_len;
        if (declared_end > l->file_size) declared_end = l->file_size;
        if (declared_end > l->end_pos) return false;
        l->end_pos = declared_end;
    }
    return true;
}

static uint32_t legacy_blocks_per_frame(int version, int compression) {
    if (version >= 3950) return 73728U * 4U;
    if (version >= 3900 || compression >= 4000) return 73728U;
    return 9216U;
}

/* Header of versions 3.80 to 3.97, from just after the version field. */
static bool read_legacy_header(ape_demux_t *d, ape_layout_t *l) {
    uint8_t b[26];
    if (fread(b, 1, 26, d->f) != 26) return false;
    d->compression = audio_read_u16le(b);
    uint16_t flags = audio_read_u16le(b + 2);
    d->channels = audio_read_u16le(b + 4);
    d->samplerate = audio_read_u32le(b + 6);
    uint32_t wav_header_len = audio_read_u32le(b + 10);
    uint32_t wav_tail_len = audio_read_u32le(b + 14);
    d->totalframes = audio_read_u32le(b + 18);
    d->finalframeblocks = audio_read_u32le(b + 22);
    d->bps = flags & APE_FORMAT_8_BIT ? 8 : flags & APE_FORMAT_24_BIT ? 24 : 16;
    d->blocksperframe = legacy_blocks_per_frame(d->version, d->compression);

    if ((flags & APE_FORMAT_PEAK) && fread(b, 1, 4, d->f) != 4) return false;
    uint32_t entries = d->totalframes;
    if (flags & APE_FORMAT_SEEK_ELEMENTS) {
        if (fread(b, 1, 4, d->f) != 4) return false;
        entries = audio_read_u32le(b);
    }
    if (entries > UINT32_MAX / 4) return false;
    l->table_len = entries * 4;

    long pos = ftell(d->f);
    if (pos < 0) return false;
    l->table_pos = (uint64_t)pos + (flags & APE_FORMAT_CREATE_WAV ? 0 : wav_header_len);
    l->first_pos = l->table_pos + l->table_len;
    if (d->version < 3810) l->first_pos += d->totalframes; /* bit offsets, one byte each */
    l->end_pos = l->file_size - (wav_tail_len <= l->file_size ? wav_tail_len : l->file_size);
    return l->first_pos < l->end_pos;
}

static bool format_supported(const ape_demux_t *d, const ape_layout_t *l) {
    return d->totalframes && d->totalframes <= APE_MAX_FRAMES && l->table_len >= d->totalframes * 4 &&
           d->blocksperframe && d->blocksperframe <= APE_MAX_BLOCKS &&
           d->finalframeblocks && d->finalframeblocks <= d->blocksperframe &&
           (d->channels == 1 || d->channels == 2) && d->samplerate &&
           (d->bps == 8 || d->bps == 16 || d->bps == 24);
}

/* Widens a frame to whole 32-bit words, counted from the first frame. A frame
 * that is not in the file gets size 0, and plays as silence. */
static void align_frame(ape_frame_t *fr, const ape_layout_t *l) {
    if (fr->pos >= l->end_pos) {
        fr->size = 0;
        return;
    }
    fr->pos -= fr->skip;
    fr->size = (fr->size + fr->skip + 3U) & ~(uint64_t)3U;
    if (fr->size > APE_MAX_FRAME_BYTES || fr->size > l->file_size - fr->pos) fr->size = 0;
}

static bool read_frame_table(ape_demux_t *d, const ape_layout_t *l) {
    uint32_t count = d->totalframes;
    d->frames = calloc(count, sizeof(*d->frames));
    if (!d->frames || !seek_abs(d->f, l->table_pos)) return false;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t entry[4];
        if (fread(entry, 1, 4, d->f) != 4) return false;
        /* The first entry is redundant, and wrong in some files. */
        uint64_t pos = i ? audio_read_u32le(entry) : l->first_pos;
        if (i && pos <= d->frames[i - 1].pos) return false;
        d->frames[i].pos = pos;
        d->frames[i].skip = (uint32_t)((pos - l->first_pos) & 3U);
    }
    for (uint32_t i = 0; i < count; i++) {
        ape_frame_t *fr = &d->frames[i];
        bool last = i + 1 == count;
        uint64_t end = last || d->frames[i + 1].pos > l->end_pos ? l->end_pos : d->frames[i + 1].pos;
        fr->size = fr->pos < end ? end - fr->pos : 0;
        if (last) {
            fr->size &= ~(uint64_t)3U;
            if (!fr->size && d->version < 3980) fr->size = (uint64_t)d->finalframeblocks * 8;
        }
    }
    for (uint32_t i = 0; i < count; i++) align_frame(&d->frames[i], l);
    return true;
}

/* Before 3.81, frames start at any bit: a second table has the bit offsets. */
static bool read_bit_offsets(ape_demux_t *d, const ape_layout_t *l) {
    if (!seek_abs(d->f, l->table_pos + l->table_len)) return false;
    for (uint32_t i = 0; i < d->totalframes; i++) {
        int bits = fgetc(d->f);
        if (bits == EOF) return false;
        if (i && bits) d->frames[i - 1].size += 4; /* it ends inside the next word */
        d->frames[i].skip = (d->frames[i].skip << 3) | (uint32_t)bits;
    }
    return true;
}

static bool read_layout(ape_demux_t *d) {
    ape_layout_t l = {0};
    uint8_t b[6];
    if (!file_size(d->f, &l.file_size) || l.file_size < 32 || fread(b, 1, 6, d->f) != 6 || memcmp(b, "MAC ", 4))
        return false;
    d->version = audio_read_u16le(b + 4);
    if (d->version < 3800 || d->version > 3990) return false;
    if (!(d->version >= 3980 ? read_header(d, &l) : read_legacy_header(d, &l))) return false;
    return format_supported(d, &l) && read_frame_table(d, &l) && (d->version >= 3810 || read_bit_offsets(d, &l));
}

ape_demux_t *ape_demux_open(const char *path) {
    ape_demux_t *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->f = fopen(path, "rb");
    if (!d->f || !read_layout(d)) {
        ape_demux_close(d);
        return NULL;
    }
    d->total_samples = (uint64_t)d->blocksperframe * (d->totalframes - 1) + d->finalframeblocks;
    return d;
}

unsigned int ape_demux_get_channels(const ape_demux_t *d) { return d ? d->channels : 0; }
unsigned int ape_demux_get_sample_rate(const ape_demux_t *d) { return d ? d->samplerate : 0; }
unsigned int ape_demux_get_bits_per_sample(const ape_demux_t *d) { return d ? d->bps : 0; }
int ape_demux_get_fileversion(const ape_demux_t *d) { return d ? d->version : 0; }
int ape_demux_get_compression_level(const ape_demux_t *d) { return d ? d->compression : 0; }
uint64_t ape_demux_get_total_samples(const ape_demux_t *d) { return d ? d->total_samples : 0; }
uint32_t ape_demux_get_frame_count(const ape_demux_t *d) { return d ? d->totalframes : 0; }
uint32_t ape_demux_get_blocks_per_frame(const ape_demux_t *d) { return d ? d->blocksperframe : 0; }
uint32_t ape_demux_get_frame_blocks(const ape_demux_t *d, uint32_t i) {
    if (!d || i >= d->totalframes) return 0;
    return i + 1 == d->totalframes ? d->finalframeblocks : d->blocksperframe;
}
uint32_t ape_demux_get_frame_size(const ape_demux_t *d, uint32_t i) { return d && i < d->totalframes ? (uint32_t)d->frames[i].size : 0; }
uint32_t ape_demux_get_frame_skip(const ape_demux_t *d, uint32_t i) { return d && i < d->totalframes ? d->frames[i].skip : 0; }

bool ape_demux_read_frame(ape_demux_t *d, uint32_t i, uint8_t *buf, uint32_t cap, uint32_t *out) {
    if (!d || i >= d->totalframes || !buf || !out || d->frames[i].size > cap || d->frames[i].pos > LONG_MAX) return false;
    if (fseek(d->f, (long)d->frames[i].pos, SEEK_SET)) return false;
    size_t n = (size_t)d->frames[i].size;
    if (fread(buf, 1, n, d->f) != n) return false;
    *out = (uint32_t)n;
    return true;
}

bool ape_demux_read_frame_at(ape_demux_t *d, uint32_t i, uint32_t rel, uint8_t *buf,
                             uint32_t bytes, uint32_t *out_bytes) {
    if (!d || i >= d->totalframes || !buf || !out_bytes || rel > d->frames[i].size ||
        d->frames[i].pos > LONG_MAX || (uint64_t)rel > (uint64_t)LONG_MAX - d->frames[i].pos)
        return false;
    uint64_t remaining = d->frames[i].size - rel;
    if (bytes > remaining) bytes = (uint32_t)remaining;
    if (fseek(d->f, (long)(d->frames[i].pos + rel), SEEK_SET)) return false;
    *out_bytes = (uint32_t)fread(buf, 1, bytes, d->f);
    return *out_bytes > 0 || bytes == 0;
}

void ape_demux_close(ape_demux_t *d) {
    if (!d) return;
    if (d->f) fclose(d->f);
    free(d->frames);
    free(d);
}
