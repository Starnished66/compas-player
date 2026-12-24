#define _FILE_OFFSET_BITS 64

#include "cue_parser.h"
#include "../../../core/math/byte_order.h"
#include "../../sacd/sacd_iso.h"
#include "../../metadata/parsing/metadata.h"
#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>

#define CUE_TEXT_MAX (1024u * 1024u)
#define CUE_TRACK_MAX 1024
#define CUE_FILE_MAX 1024
#define CUE_FRAGMENT "#compas-cue="

typedef struct {
    char name[600];
} cue_file_t;

static bool copy_text_arg(const char *p, char *out, size_t cap) {
    while (*p == ' ' || *p == '\t')
        p++;
    const char *start = p, *end;
    if (*p == '"') {
        start = ++p;
        end = strchr(start, '"');
        if (!end)
            return false;
    } else {
        end = p;
        while (*end && !isspace((unsigned char)*end))
            end++;
    }
    size_t n = (size_t)(end - start);
    if (!n || n >= cap)
        return false;
    memcpy(out, start, n);
    out[n] = 0;
    return true;
}

static const char *keyword(const char *s, const char *word) {
    size_t n = strlen(word);
    if (strlen(s) < n || strncasecmp(s, word, n) || (s[n] && !isspace((unsigned char)s[n])))
        return NULL;
    s += n;
    while (*s == ' ' || *s == '\t')
        s++;
    return s;
}

static bool parse_time(const char *s, double *seconds) {
    unsigned long v[3] = {0};
    for (int i = 0; i < 3; ++i) {
        if (!isdigit((unsigned char)*s))
            return false;
        unsigned digits = 0;
        while (isdigit((unsigned char)*s)) {
            if (++digits > 7 || v[i] > 10000000)
                return false;
            v[i] = v[i] * 10 + (unsigned)(*s++ - '0');
        }
        if (i < 2) {
            if (*s != ':')
                return false;
            s++;
        }
    }
    while (isspace((unsigned char)*s))
        s++;
    if (*s || v[1] > 59 || v[2] > 74)
        return false;
    *seconds = v[0] * 60.0 + v[1] + v[2] / 75.0;
    return true;
}

static bool is_absolute_name(const char *p) {
    size_t len = strlen(p);
    return p[0] == '/' || p[0] == '\\' ||
           (len >= 3 && isalpha((unsigned char)p[0]) && p[1] == ':' &&
            (p[2] == '/' || p[2] == '\\'));
}

static bool resolve_name(const char *base, const char *name, char out[600]) {
    if (is_absolute_name(name)) {
        if (strlen(name) >= 600)
            return false;
        strcpy(out, name);
        return true;
    }
    const char *slash1 = strrchr(base, '/'), *slash2 = strrchr(base, '\\');
    const char *slash = slash1;
    if (slash2 && (!slash || slash2 > slash))
        slash = slash2;
    size_t dir = slash ? (size_t)(slash - base + 1) : 0, n = strlen(name);
    if (dir >= 600 || n >= 600 - dir)
        return false;
    memcpy(out, base, dir);
    memcpy(out + dir, name, n + 1);
    return true;
}

/* A sheet while its lines are being read. */
typedef struct {
    const char *base_path;
    bool embedded; /* describes the file it is stored in, with or without a FILE line */
    cue_file_t *files;
    int file_count, file_capacity;
    int file; /* the FILE in effect, -1 before the first */
    cue_track_t *tracks;
    int track_count, track_capacity;
    int track; /* the TRACK in effect, -1 outside one */
    char title[128];
    char performer[128];
} cue_build_t;

static cue_track_t *append_track(cue_track_t **tracks, int *count, int *capacity, int number) {
    if (*count >= CUE_TRACK_MAX)
        return NULL;
    if (*count == *capacity) {
        int grown = *capacity ? *capacity * 2 : 8;
        cue_track_t *p = realloc(*tracks, (size_t)grown * sizeof(*p));
        if (!p)
            return NULL;
        *tracks = p;
        *capacity = grown;
    }
    cue_track_t *t = &(*tracks)[(*count)++];
    memset(t, 0, sizeof(*t));
    t->number = number;
    t->end_seconds = -1;
    return t;
}

/* The single file an embedded sheet refers to: the tagged file itself. */
static bool use_embedding_file(cue_build_t *b) {
    if (strlen(b->base_path) >= sizeof(b->files[0].name))
        return false;
    b->files = calloc(1, sizeof(*b->files));
    if (!b->files)
        return false;
    strcpy(b->files[0].name, b->base_path);
    b->file_count = b->file_capacity = 1;
    b->file = 0;
    return true;
}

/* The line readers return false if the sheet cannot be used. */
static bool read_file_line(cue_build_t *b, const char *arg) {
    b->track = -1;
    if (b->embedded) {
        while (*arg == ' ' || *arg == '\t')
            arg++;
        return *arg != '\0';
    }
    char name[600];
    if (b->file_count >= CUE_FILE_MAX || !copy_text_arg(arg, name, sizeof(name)))
        return false;
    if (b->file_count == b->file_capacity) {
        int capacity = b->file_capacity ? b->file_capacity * 2 : 4;
        cue_file_t *p = realloc(b->files, (size_t)capacity * sizeof(*p));
        if (!p)
            return false;
        b->files = p;
        b->file_capacity = capacity;
    }
    char *resolved = b->files[b->file_count].name;
    if (!resolve_name(b->base_path, name, resolved) || cue_reference_is(resolved))
        return false;
    b->file = b->file_count++;
    return true;
}

static bool read_track_line(cue_build_t *b, const char *arg) {
    int number = 0;
    char type[16] = "";
    b->track = -1;
    if (sscanf(arg, "%d %15s", &number, type) != 2 || strcasecmp(type, "AUDIO"))
        return true;
    cue_track_t *t = b->file < 0 ? NULL : append_track(&b->tracks, &b->track_count, &b->track_capacity, number);
    if (!t)
        return false;
    strcpy(t->audio_path, b->files[b->file].name);
    b->track = b->track_count - 1;
    return true;
}

static bool read_index_line(cue_track_t *track, const char *arg) {
    int index = -1;
    char time[64] = "";
    if (sscanf(arg, "%d %63s", &index, time) != 2 || index != 1)
        return true;
    double seconds;
    if (!parse_time(time, &seconds))
        return false;
    track->start_seconds = seconds;
    track->has_index_01 = true;
    return true;
}

static bool read_line(cue_build_t *b, const char *line) {
    if (strlen(line) >= 3 && (unsigned char)line[0] == 0xef && (unsigned char)line[1] == 0xbb &&
        (unsigned char)line[2] == 0xbf)
        line += 3;
    while (*line == ' ' || *line == '\t' || *line == '\r')
        line++;
    cue_track_t *track = b->track >= 0 ? &b->tracks[b->track] : NULL;
    char value[128];
    const char *arg;
    if ((arg = keyword(line, "FILE")))
        return read_file_line(b, arg);
    if ((arg = keyword(line, "TRACK")))
        return read_track_line(b, arg);
    if (track && (arg = keyword(line, "INDEX")))
        return read_index_line(track, arg);
    if ((arg = keyword(line, "TITLE"))) {
        if (copy_text_arg(arg, value, sizeof(value)))
            strcpy(track ? track->title : b->title, value);
    } else if ((arg = keyword(line, "PERFORMER"))) {
        if (copy_text_arg(arg, value, sizeof(value)))
            strcpy(track ? track->performer : b->performer, value);
    }
    return true;
}

/* Every track needs a start, later than the previous ones in its file.
 * Fills in missing names. */
static bool complete_tracks(cue_build_t *b) {
    if (b->track_count < 1 || (!b->embedded && b->file_count < 1))
        return false;
    cue_track_t *tracks = b->tracks;
    for (int i = 0; i < b->track_count; i++) {
        if (!tracks[i].has_index_01 || !tracks[i].audio_path[0])
            return false;
        if (!tracks[i].title[0])
            snprintf(tracks[i].title, sizeof(tracks[i].title), "Track %02d", tracks[i].number);
        if (!tracks[i].performer[0])
            snprintf(tracks[i].performer, sizeof(tracks[i].performer), "%s", b->performer);
        for (int j = 0; j < i; j++)
            if (!strcmp(tracks[i].audio_path, tracks[j].audio_path) &&
                tracks[i].start_seconds <= tracks[j].start_seconds)
                return false;
    }
    return true;
}

/* A track ends where the next one of the same file starts. */
static void set_track_ends(cue_track_t *tracks, int count) {
    for (int i = 0; i < count; i++)
        for (int j = i + 1; j < count; j++)
            if (!strcmp(tracks[i].audio_path, tracks[j].audio_path) &&
                tracks[j].start_seconds > tracks[i].start_seconds &&
                (tracks[i].end_seconds < 0 || tracks[j].start_seconds < tracks[i].end_seconds))
                tracks[i].end_seconds = tracks[j].start_seconds;
}

static bool parse_text(const char *text, size_t len, const char *base_path, bool embedded,
                       cue_sheet_t *out) {
    if (len > CUE_TEXT_MAX || memchr(text, '\0', len))
        return false;
    char *copy = malloc(len + 1);
    if (!copy)
        return false;
    memcpy(copy, text, len);
    copy[len] = 0;
    cue_build_t b = {.base_path = base_path, .embedded = embedded, .file = -1, .track = -1};
    bool ok = !embedded || use_embedding_file(&b);
    char *save = NULL;
    for (char *line = strtok_r(copy, "\n", &save); ok && line; line = strtok_r(NULL, "\n", &save))
        ok = read_line(&b, line);
    ok = ok && complete_tracks(&b);
    if (ok) {
        set_track_ends(b.tracks, b.track_count);
        snprintf(out->audio_path, sizeof(out->audio_path), "%s", b.tracks[0].audio_path);
        snprintf(out->title, sizeof(out->title), "%s", b.title);
        snprintf(out->performer, sizeof(out->performer), "%s", b.performer);
        out->tracks = b.tracks;
        out->track_count = b.track_count;
    } else {
        free(b.tracks);
    }
    free(b.files);
    free(copy);
    return ok;
}

bool cue_parse_file(const char *path, cue_sheet_t *out) {
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    if (!path)
        return false;
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    if (fseek(f, 0, SEEK_END)) {
        fclose(f);
        return false;
    }
    long z = ftell(f);
    if (z < 0 || (unsigned long)z > CUE_TEXT_MAX || fseek(f, 0, SEEK_SET)) {
        fclose(f);
        return false;
    }
    char *b = malloc((size_t)z + 1);
    if (!b) {
        fclose(f);
        return false;
    }
    size_t n = fread(b, 1, (size_t)z, f);
    fclose(f);
    bool ok = n == (size_t)z && parse_text(b, n, path, false, out);
    free(b);
    if (!ok)
        cue_sheet_free(out);
    return ok;
}

/* FLAC metadata blocks are read directly so builds without libFLAC still
 * support native CUESHEET and Vorbis-comment CUESHEET fields. */
static uint32_t be24(const unsigned char *p) {
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}
static bool parse_vorbis(const unsigned char *p, size_t n, char **cue) {
    if (n < 8)
        return false;
    uint32_t vendor = load_le32(p);
    p += 4;
    n -= 4;
    if (vendor > n)
        return false;
    p += vendor;
    n -= vendor;
    if (n < 4)
        return false;
    uint32_t count = load_le32(p);
    p += 4;
    n -= 4;
    if (count > 100000)
        return false;
    char *candidate = NULL;
    for (uint32_t i = 0; i < count; i++) {
        if (n < 4) {
            free(candidate);
            return false;
        }
        uint32_t l = load_le32(p);
        p += 4;
        n -= 4;
        if (l > n) {
            free(candidate);
            return false;
        }
        if (l >= 9 && !strncasecmp((const char *)p, "CUESHEET=", 9)) {
            if (!*cue && !candidate) {
                candidate = malloc((size_t)l - 8 + 1);
                if (!candidate)
                    return false;
                memcpy(candidate, p + 9, l - 9);
                candidate[l - 9] = 0;
            }
        }
        p += l;
        n -= l;
    }
    if (candidate)
        *cue = candidate;
    return candidate != NULL || *cue != NULL;
}

static bool parse_native_cuesheet(const unsigned char *sheet, size_t sheet_n, uint32_t rate,
                                  const char *path, cue_sheet_t *out) {
    if (sheet_n < 396 || !rate)
        return false;
    size_t pos = 396;
    unsigned count = sheet[395];
    unsigned leadout_number = sheet[136] & 0x80 ? 170 : 255;
    cue_track_t *tracks = NULL;
    int track_count = 0, track_capacity = 0;
    bool saw_leadout = false, failed = false;

    for (unsigned i = 0; i < count; i++) {
        if (pos > sheet_n || sheet_n - pos < 36) {
            failed = true;
            break;
        }
        uint64_t track_offset = load_be64(sheet + pos);
        unsigned number = sheet[pos + 8];
        unsigned flags = sheet[pos + 21];
        unsigned index_count = sheet[pos + 35];
        pos += 36;
        if ((size_t)index_count > (sheet_n - pos) / 12) {
            failed = true;
            break;
        }
        if (i + 1 == count && number == leadout_number) {
            saw_leadout = true;
            if (track_count == 0) {
                failed = true;
                break;
            }
            double leadout_seconds = (double)track_offset / rate;
            if (leadout_seconds <= tracks[track_count - 1].start_seconds) {
                failed = true;
                break;
            }
            tracks[track_count - 1].end_seconds = leadout_seconds;
            break;
        }
        if (number == leadout_number) {
            failed = true;
            break;
        }

        bool has_index_01 = false;
        uint64_t sample = track_offset;
        for (unsigned j = 0; j < index_count; j++) {
            uint64_t index_offset = load_be64(sheet + pos);
            unsigned index_number = sheet[pos + 8];
            pos += 12;
            if (index_number == 1) {
                if (has_index_01 || index_offset > UINT64_MAX - track_offset) {
                    failed = true;
                    break;
                }
                sample = track_offset + index_offset;
                has_index_01 = true;
            }
        }
        if (failed)
            break;
        if (flags & 0x80)
            continue;
        cue_track_t *track = has_index_01
            ? append_track(&tracks, &track_count, &track_capacity, (int)number) : NULL;
        if (!track) {
            failed = true;
            break;
        }
        track->start_seconds = (double)sample / rate;
        track->has_index_01 = true;
        memcpy(track->audio_path, path, strlen(path) + 1);
        snprintf(track->title, sizeof(track->title), "Track %02u", number);
        if (track_count > 1 && track->start_seconds <= tracks[track_count - 2].start_seconds) {
            failed = true;
            break;
        }
    }

    if (!saw_leadout || !track_count)
        failed = true;
    if (!failed) {
        for (int i = 0; i + 1 < track_count; i++)
            tracks[i].end_seconds = tracks[i + 1].start_seconds;
        memcpy(out->audio_path, path, strlen(path) + 1);
        out->tracks = tracks;
        out->track_count = track_count;
        return true;
    }
    free(tracks);
    return false;
}

struct ape_cue { char *text; size_t len; };

/* Keeps the first APEv2 CUESHEET item as a NUL-terminated copy. */
static void ape_cue_item(void *ctx, const char *key, size_t key_len, const char *value, size_t value_len) {
    struct ape_cue *ac = ctx;
    if (ac->text || key_len != 8 || strncasecmp(key, "CUESHEET", 8) || value_len > CUE_TEXT_MAX)
        return;
    if ((ac->text = malloc(value_len + 1))) {
        memcpy(ac->text, value, value_len);
        ac->len = value_len;
    }
}

/* Positions f just past "fLaC", skipping any ID3v2 tags written in front of it. */
static bool flac_stream_start(FILE *f) {
    unsigned char h[10];
    while (fread(h, 1, 4, f) == 4) {
        if (!memcmp(h, "fLaC", 4))
            return true;
        if (memcmp(h, "ID3", 3) || fread(h + 4, 1, 6, f) != 6)
            return false;
        long size = ((h[6] & 0x7f) << 21) | ((h[7] & 0x7f) << 14) | ((h[8] & 0x7f) << 7) | (h[9] & 0x7f);
        if (h[5] & 0x10) /* footer present */
            size += 10;
        if (fseek(f, size, SEEK_CUR))
            return false;
    }
    return false;
}

/* A SACD image lists its tracks in its own table of contents. */
static bool cue_from_sacd(const char *path, cue_sheet_t *out) {
    FILE *file = fopen(path, "rb");
    sacd_toc_t *toc = calloc(1, sizeof(*toc));
    bool ok = file && toc && sacd_read_toc(file, toc);
    if (file) fclose(file);
    if (!ok) { free(toc); return false; }
    out->tracks = calloc(toc->track_count, sizeof(*out->tracks));
    if (!out->tracks) { free(toc); return false; }
    out->track_count = (int)toc->track_count;
    snprintf(out->audio_path, sizeof(out->audio_path), "%s", path);
    snprintf(out->title, sizeof(out->title), "%s", toc->title);
    snprintf(out->performer, sizeof(out->performer), "%s", toc->artist);
    for (unsigned i = 0; i < toc->track_count; ++i) {
        cue_track_t *track = &out->tracks[i];
        track->number = (int)i + 1;
        snprintf(track->title, sizeof(track->title), "%s", toc->tracks[i].title);
        snprintf(track->performer, sizeof(track->performer), "%s", toc->tracks[i].artist);
        snprintf(track->audio_path, sizeof(track->audio_path), "%s", path);
        track->start_seconds = (double)toc->tracks[i].start_frame / 75.0;
        uint32_t end_frame = i + 1 < toc->track_count
            ? toc->tracks[i + 1].start_frame
            : toc->tracks[i].start_frame + toc->tracks[i].frame_count;
        track->end_seconds = (double)end_frame / 75.0;
        track->has_index_01 = true;
    }
    free(toc);
    return true;
}

/* An embedded sheet always plays the file it is in. */
static void point_tracks_at(cue_sheet_t *out, const char *path) {
    strncpy(out->audio_path, path, sizeof(out->audio_path) - 1);
    for (int i = 0; i < out->track_count; i++)
        strncpy(out->tracks[i].audio_path, path, sizeof(out->tracks[i].audio_path) - 1);
}

/* WavPack and APE both keep the sheet as an APEv2 item, whatever the codec inside. */
static bool cue_from_ape_tag(const char *path, cue_sheet_t *out) {
    struct ape_cue ac = {0};
    metadata_ape_text_items(path, ape_cue_item, &ac);
    if (!ac.text)
        return false;
    ac.text[ac.len] = 0;
    bool ok = parse_text(ac.text, ac.len, path, true, out);
    free(ac.text);
    if (ok)
        point_tracks_at(out, path);
    return ok;
}

/* The parts of a FLAC file's metadata that can hold a sheet. */
typedef struct {
    char *comment;
    unsigned char *sheet;
    size_t sheet_size;
    uint32_t rate;
    size_t bytes_read;
} flac_cue_blocks_t;

/* Reads one metadata block, or skips it if a sheet cannot be there. */
static bool read_flac_cue_block(FILE *f, off_t file_end, flac_cue_blocks_t *blocks, bool *last) {
    unsigned char h[4];
    if (fread(h, 1, 4, f) != 4)
        return false;
    *last = !!(h[0] & 128);
    unsigned type = h[0] & 127;
    uint32_t n = be24(h + 1);
    off_t data_start = ftello(f);
    if (data_start < 0 || data_start > file_end || (uintmax_t)n > (uintmax_t)(file_end - data_start))
        return false;
    if (type != 0 && type != 4 && type != 5)
        return fseeko(f, (off_t)n, SEEK_CUR) == 0;
    if (type == 0 ? n != 34 : n > CUE_TEXT_MAX)
        return false;
    if (blocks->bytes_read > CUE_TEXT_MAX - n)
        return false;
    blocks->bytes_read += n;
    unsigned char *b = malloc(n ? n : 1);
    if (!b)
        return false;
    bool ok = fread(b, 1, n, f) == n;
    if (ok && type == 0) {
        blocks->rate = (uint32_t)((load_be64(b + 10) >> 44) & 0xfffff);
    } else if (ok && type == 4) {
        parse_vorbis(b, n, &blocks->comment);
    } else if (ok) {
        free(blocks->sheet);
        blocks->sheet = b;
        blocks->sheet_size = n;
        b = NULL;
    }
    free(b);
    return ok;
}

static bool read_flac_cue_blocks(FILE *f, flac_cue_blocks_t *blocks) {
    if (!flac_stream_start(f))
        return false;
    off_t file_end, metadata_start = ftello(f);
    if (metadata_start < 0 || fseeko(f, 0, SEEK_END) || (file_end = ftello(f)) < 0 ||
        fseeko(f, metadata_start, SEEK_SET))
        return false;
    bool last = false;
    for (unsigned count = 0; !last; count++)
        if (count >= 1024 || !read_flac_cue_block(f, file_end, blocks, &last))
            return false;
    return true;
}

static bool cue_from_flac(const char *path, cue_sheet_t *out) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    flac_cue_blocks_t blocks = {0};
    bool ok = false;
    if (read_flac_cue_blocks(f, &blocks)) {
        if (blocks.comment)
            ok = parse_text(blocks.comment, strlen(blocks.comment), path, true, out);
        if (!ok && blocks.sheet && blocks.sheet_size >= 396 && blocks.rate)
            ok = parse_native_cuesheet(blocks.sheet, blocks.sheet_size, blocks.rate, path, out);
        if (ok)
            point_tracks_at(out, path);
        else
            cue_sheet_free(out);
    }
    fclose(f);
    free(blocks.comment);
    free(blocks.sheet);
    return ok;
}

bool cue_parse_embedded(const char *path, cue_sheet_t *out) {
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    if (!path || strlen(path) >= sizeof(out->audio_path))
        return false;
    const char *ext = strrchr(path, '.');
    if (!ext)
        return false;
    if (!strcasecmp(ext, ".iso"))
        return cue_from_sacd(path, out);
    if (!strcasecmp(ext, ".wv") || !strcasecmp(ext, ".ape"))
        return cue_from_ape_tag(path, out);
    return !strcasecmp(ext, ".flac") && cue_from_flac(path, out);
}

bool cue_reference_format(const char *path, unsigned ordinal, char *out, size_t cap) {
    if (!path || !*path || cue_reference_is(path) || !ordinal || !out || !cap)
        return false;
    int n = snprintf(out, cap, "%s" CUE_FRAGMENT "%u", path, ordinal);
    return n >= 0 && (size_t)n < cap;
}
char **cue_sheet_references(const char *path, int count) {
    if (count <= 0) return NULL;
    char **paths = calloc((size_t)count, sizeof(*paths));
    if (!paths) return NULL;
    for (int i = 0; i < count; i++) {
        char reference[PATH_MAX];
        if (!cue_reference_format(path, (unsigned)i + 1, reference, sizeof(reference)) ||
            !(paths[i] = strdup(reference))) {
            for (int j = 0; j < i; j++) free(paths[j]);
            free(paths);
            return NULL;
        }
    }
    return paths;
}
bool cue_reference_is(const char *s) { return s && strstr(s, CUE_FRAGMENT) != NULL; }
bool cue_reference_parse(const char *s, char *out, size_t cap, unsigned *ordinal) {
    if (!s || !out || !cap || !ordinal)
        return false;
    const char *p = strstr(s, CUE_FRAGMENT);
    if (!p || strstr(p + 1, CUE_FRAGMENT) || p == s)
        return false;
    const char *n = p + strlen(CUE_FRAGMENT);
    if (!*n)
        return false;
    unsigned long v = 0;
    for (; *n; n++) {
        if (!isdigit((unsigned char)*n))
            return false;
        if (v > (UINT32_MAX - (unsigned)(*n - '0')) / 10)
            return false;
        v = v * 10 + (unsigned)(*n - '0');
    }
    if (!v || (size_t)(p - s) >= cap)
        return false;
    memmove(out, s, (size_t)(p - s));
    out[p - s] = 0;
    *ordinal = (unsigned)v;
    return true;
}
bool cue_sheet_load(const char *path, cue_sheet_t *out) {
    const char *e = strrchr(path, '.');
    const char *slash = strrchr(path, '/');
    const char *backslash = strrchr(path, '\\');
    if (backslash && (!slash || backslash > slash))
        slash = backslash;
    if (e && slash && e < slash)
        e = NULL;
    return e && !strcasecmp(e, ".cue") ? cue_parse_file(path, out) : cue_parse_embedded(path, out);
}

bool cue_reference_resolve(const char *s, cue_sheet_t *out, unsigned *ord) {
    char path[600];
    unsigned n;
    if (!cue_reference_parse(s, path, sizeof(path), &n) || !out)
        return false;
    if (!cue_sheet_load(path, out)) return false;
    if (n > (unsigned)out->track_count) {
        cue_sheet_free(out);
        return false;
    }
    if (ord)
        *ord = n;
    return true;
}
bool cue_reference_audio_path(const char *reference, char *out, size_t cap) {
    if (!out || !cap)
        return false;
    cue_sheet_t sheet;
    unsigned ordinal;
    if (!cue_reference_resolve(reference, &sheet, &ordinal))
        return false;
    const char *path = sheet.tracks[ordinal - 1].audio_path;
    size_t len = strlen(path);
    bool ok = len < cap;
    if (ok)
        memcpy(out, path, len + 1);
    cue_sheet_free(&sheet);
    return ok;
}
void cue_sheet_free(cue_sheet_t *out) {
    if (!out)
        return;
    free(out->tracks);
    memset(out, 0, sizeof(*out));
}
