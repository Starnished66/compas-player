/* Background waveform preview extraction. Uses a private decoder and never
 * touches playback state or audio_mutex. */
#include "audio_internal.h"
#include "audio_helpers.h"
#include "../../ui/text/i18n/i18n.h"
#include "../demux/mp4/mp4_demux.h"
#include "../demux/ape/ape_demux.h"
#include "../decoders/ogg/ogg_probe.h"
#include "../effects/peq.h"
#include "../timing/audio_tempo.h"
#include "../../network/http/stream/http_stream_file.h"
#include "../../library/remote/remote_track.h"
#include "../../library/metadata/parsing/metadata.h"
#include "../../library/parsers/cue/cue_parser.h"
#include "../../core/system/logging/debug_log.h"
#include "../../core/persistence/storage_paths.h"

#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <unistd.h>
#include <limits.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>

#ifdef HOST_BUILD
  #include <SDL2/SDL.h>
#else
  #include "../output/audio_output.h"
#endif

/* A separate, bounded decode pass for waveform previews. This deliberately
 * uses decoder_t directly and never touches the active decoder, output, PEQ,
 * replaygain, or playback mutex. */
typedef struct {
    bool (*cancel)(void *);
    void * user;
    struct timespec started;
} waveform_cancel_context_t;

static int64_t timespec_diff_ns(const struct timespec * from, const struct timespec * to) {
    return (int64_t) (to->tv_sec - from->tv_sec) * INT64_C(1000000000) +
           (int64_t) to->tv_nsec - (int64_t) from->tv_nsec;
}

static bool waveform_cancel_or_expired(void * user) {
    waveform_cancel_context_t * context = user;
    if (context->cancel && context->cancel(context->user)) return true;
    struct timespec now;
    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    return timespec_diff_ns(&context->started, &now) > INT64_C(90000000000);
}

/* Normalize one decoded prefix against its loudest bin. The caller's output
 * is always a full-count snapshot, so bins after `completed` stay empty. */
static void waveform_normalize_prefix(uint8_t * bins, size_t count,
                                      size_t completed, uint64_t * sums,
                                      uint64_t * sample_counts, double * rms) {
    double peak_rms = 0.0;
    for (size_t i = 0; i < completed; ++i) {
        if (!sample_counts[i]) {
            rms[i] = 0.0;
            continue;
        }
        rms[i] = sqrt((double)sums[i] / (double)sample_counts[i]);
        if (rms[i] > peak_rms) peak_rms = rms[i];
    }
    if (peak_rms > 0.0) {
        for (size_t i = 0; i < completed; ++i)
            bins[i] = (uint8_t)lround((rms[i] / peak_rms) * 255.0);
    } else {
        memset(bins, 0, completed);
    }
    if (completed < count) memset(bins + completed, 0, count - completed);
}

/* Build a private dense table on a throwaway decoder. The table is attached
 * only to the waveform decoder and freed by decoder_close(); playback and the
 * production MP3 index worker never see or adopt it. */
static bool waveform_prepare_mp3_seek_table(decoder_t * dec, const char * path,
                                             waveform_cancel_context_t * cancel_context,
                                             bool * cancelled) {
    enum { WAVEFORM_MP3_MAX_POINTS = 8192 };
    *cancelled = false;
    if (!dec || dec->type != DECODER_MP3 || dec->net_stream || dec->sample_rate == 0 ||
        dec->channels == 0 || dec->total_frames == 0) return false;

    uint64_t interval = dec->sample_rate / 4;
    if (interval == 0) interval = 1;
    uint64_t desired = dec->total_frames / interval;
    if (desired < 2) return false;
    if (desired > WAVEFORM_MP3_MAX_POINTS) desired = WAVEFORM_MP3_MAX_POINTS;

    drmp3_seek_point * points = calloc((size_t)desired, sizeof(*points));
    drmp3 * scan = malloc(sizeof(*scan));
    if (!points || !scan) {
        free(points);
        free(scan);
        return false;
    }

    bool opened = drmp3_init_file(scan, path, NULL) != 0;
    mp3_stream_id_t stream = mp3_stream_id_of(dec->as.mp3);
    bool same_file = opened && mp3_stream_matches(scan, &stream);
    drmp3_uint32 placed = 0;
    if (same_file) {
        if (waveform_cancel_or_expired(cancel_context)) {
            *cancelled = true;
        } else {
            placed = mp3_build_seek_points_cancellable(scan, dec->total_frames, (drmp3_uint32)desired,
                                                       points, cancelled,
                                                       waveform_cancel_or_expired, cancel_context);
        }
    }
    if (opened) drmp3_uninit(scan);
    free(scan);

    if (*cancelled) {
        free(points);
        return false;
    }
    if (!same_file || placed == 0 ||
        !drmp3_bind_seek_table(dec->as.mp3, placed, points)) {
        free(points);
        return false;
    }
    dec->mp3_seek_points = points;
    dec->mp3_seek_point_count = placed;
    dec->mp3_seek_index_attempted = true;
    return true;
}

enum {
    WAVEFORM_MAX_BINS = 256,
    WAVEFORM_READ_FRAMES = 4096,
    WAVEFORM_WINDOW_MS = 40,
    WAVEFORM_YIELD_INTERVAL_MS = 100,
    WAVEFORM_YIELD_SLEEP_US = 1000,
    WAVEFORM_MAX_CONSECUTIVE_ERRORS = 10
};
#define WAVEFORM_BUDGET_NS (UINT64_C(90) * 1000000000)

/* PCM is 64 KiB and the bin accumulators another ~6 KiB. Together with
 * faad2's HE-AAC v2 frames this overflowed musl's 128 KiB thread stack. */
typedef struct {
    int16_t pcm[WAVEFORM_READ_FRAMES * MAX_CHANNELS];
    uint64_t sums[WAVEFORM_MAX_BINS];
    uint64_t sample_counts[WAVEFORM_MAX_BINS];
    double rms[WAVEFORM_MAX_BINS];
} waveform_scratch_t;

/* One waveform being made. */
typedef struct {
    decoder_t dec;
    waveform_scratch_t * scratch;
    waveform_cancel_context_t cancel;
    struct timespec last_yield;
    uint64_t frame;
    uint64_t window_frames;
    uint64_t flac_file_size;
    waveform_seek_anchor_t seek_anchor;
    unsigned consecutive_errors;
    bool sparse_seek; /* read a short window of each bin instead of all of it */
    bool reached_eof;
    bool decoded_samples;
} waveform_job_t;

static bool waveform_user_cancelled(const waveform_job_t * job) {
    return job->cancel.cancel && job->cancel.cancel(job->cancel.user);
}

static bool waveform_over_budget(const waveform_job_t * job) {
    struct timespec now = { 0 };
    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t) timespec_diff_ns(&job->cancel.started, &now) > WAVEFORM_BUDGET_NS;
}

/* Only a local file in a format that decodes fast enough. */
static bool waveform_source_supported(const char * path) {
    struct stat st;
    char waveform_source[600];
    const char * stat_path = path;
    if (cue_reference_is(path)) {
        if (!cue_reference_audio_path(path, waveform_source, sizeof(waveform_source))) return false;
        stat_path = waveform_source;
    }
    if (stat(stat_path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    const char * ext = strrchr(stat_path, '.');
    return !(ext && (strcasecmp(ext, ".dsf") == 0 || strcasecmp(ext, ".dff") == 0 || strcasecmp(ext, ".iso") == 0 ||
                     strcasecmp(ext, ".ape") == 0));
}

static bool waveform_decoder_supported(const decoder_t * dec) {
    return dec->type != DECODER_DSD && dec->type != DECODER_APE && dec->total_frames != 0 &&
           dec->sample_rate != 0 && dec->sample_rate <= 192000 && dec->channels != 0 &&
           dec->channels <= MAX_CHANNELS && dec->total_frames <= (uint64_t)dec->sample_rate * 60 * 60 * 2;
}

/* Decides how much of each bin to read. False if cancelled. */
static bool waveform_plan_reads(waveform_job_t * job, const char * path, size_t count) {
    decoder_t * dec = &job->dec;
    bool can_sparse_seek = dec->type == DECODER_WAV || dec->type == DECODER_AIFF ||
                           dec->type == DECODER_CAF || dec->type == DECODER_AAC ||
                           dec->type == DECODER_ALAC || dec->type == DECODER_WAVPACK ||
                           dec->type == DECODER_OPUS || dec->type == DECODER_FLAC ||
                           dec->type == DECODER_VORBIS || dec->type == DECODER_MP3;
    job->window_frames = ((uint64_t)dec->sample_rate * WAVEFORM_WINDOW_MS) / 1000;
    if (job->window_frames == 0) job->window_frames = 1;
    job->sparse_seek = can_sparse_seek && dec->total_frames > (uint64_t)count * job->window_frames;
    if (job->sparse_seek && dec->type == DECODER_MP3 && !dec->segmented) {
        bool index_cancelled = false;
        if (!waveform_prepare_mp3_seek_table(dec, path, &job->cancel, &index_cancelled)) {
            if (index_cancelled || waveform_cancel_or_expired(&job->cancel)) return false;
            job->sparse_seek = false; /* A private index failure leaves the original decoder untouched. */
        }
    }
    return true;
}

static bool waveform_seek(waveform_job_t * job, uint64_t target) {
    if (waveform_user_cancelled(job)) return false;
    bool ok = job->dec.type == DECODER_FLAC && !job->dec.segmented
        ? waveform_flac_seeded_seek(&job->dec, target, job->flac_file_size,
                                    waveform_cancel_or_expired, &job->cancel, &job->seek_anchor)
        : decoder_seek(&job->dec, target);
    if (!ok) return false;
    job->frame = target;
    return !waveform_user_cancelled(job) && !waveform_over_budget(job);
}

static void waveform_add_samples(waveform_job_t * job, size_t bin, uint64_t frames) {
    waveform_scratch_t * scratch = job->scratch;
    for (uint64_t i = 0; i < frames; ++i) {
        for (unsigned ch = 0; ch < job->dec.channels; ++ch) {
            int32_t sample = scratch->pcm[i * job->dec.channels + ch];
            scratch->sums[bin] += (uint64_t)(sample * sample);
            scratch->sample_counts[bin]++;
        }
    }
}

/* Lets other threads run now and then. False if cancelled. */
static bool waveform_yield(waveform_job_t * job) {
    struct timespec now = { 0 };
    (void) clock_gettime(CLOCK_MONOTONIC, &now);
    if (timespec_diff_ns(&job->last_yield, &now) < (int64_t)WAVEFORM_YIELD_INTERVAL_MS * 1000000) return true;
    if (waveform_cancel_or_expired(&job->cancel)) return false;
    usleep(WAVEFORM_YIELD_SLEEP_US);
    job->last_yield = now;
    return true;
}

/* Decodes up to `end` into one bin. False if the waveform must be given up. */
static bool waveform_read_bin(waveform_job_t * job, size_t bin, uint64_t end) {
    while (job->frame < end) {
        if (waveform_cancel_or_expired(&job->cancel) || waveform_over_budget(job)) return false;

        uint64_t want = end - job->frame;
        if (want > WAVEFORM_READ_FRAMES) want = WAVEFORM_READ_FRAMES;
        decoder_read_result_t read = decoder_read_s16(&job->dec, want, job->scratch->pcm);
        if (read.status == DECODER_READ_FATAL_ERROR) return false;
        if (read.status == DECODER_READ_RECOVERABLE_ERROR) {
            if (++job->consecutive_errors >= WAVEFORM_MAX_CONSECUTIVE_ERRORS) return false;
            if (read.frames == 0) continue;
        } else {
            job->consecutive_errors = 0;
        }
        if (read.frames == 0) {
            /* Container estimates can outlive a truncated or damaged stream.
             * A clean EOF is useful when earlier bins contain real samples. */
            job->reached_eof = read.status == DECODER_READ_EOF && job->decoded_samples;
            return job->reached_eof;
        }
        if (read.frames > want) return false;

        job->decoded_samples = true;
        waveform_add_samples(job, bin, read.frames);
        job->frame += read.frames;
        if (read.status == DECODER_READ_EOF) {
            /* A decoder may report real samples with EOF on its final read.
             * Preserve those bins and leave the remaining estimate empty. */
            job->reached_eof = true;
            return true;
        }
        if (!waveform_yield(job)) return false;
    }
    return true;
}

bool audio_extract_waveform_progress(const char * path, uint8_t * bins, size_t count,
                                     bool (*cancel)(void *), void * user,
                                     void (*progress)(const uint8_t *, size_t, size_t, void *),
                                     void * progress_user) {
    if (bins && count <= WAVEFORM_MAX_BINS) memset(bins, 0, count);
    if (!path || !path[0] || !bins || count == 0 || count > WAVEFORM_MAX_BINS ||
        is_stream_url(path) || remote_track_path_is_remote(path) ||
        (cancel && cancel(user))) return false;
    if (!waveform_source_supported(path)) return false;

    waveform_job_t job = { .cancel = { .cancel = cancel, .user = user } };
    (void) clock_gettime(CLOCK_MONOTONIC, &job.cancel.started);
    job.last_yield = job.cancel.started;
    job.scratch = calloc(1, sizeof(*job.scratch));
    if (!job.scratch) return false;
    waveform_scratch_t * scratch = job.scratch;
    decoder_t * dec = &job.dec;
    bool ok = false;
    bool opened = decoder_open(dec, path);
    if (!opened) goto done;
    if (dec->type == DECODER_FLAC && dec->reader && ra_size(dec->reader) > 0)
        job.flac_file_size = (uint64_t) ra_size(dec->reader);
    if (waveform_user_cancelled(&job) || !waveform_decoder_supported(dec)) goto done;
    if (!waveform_plan_reads(&job, path, count)) goto done;

    size_t completed_bins = 0;
    for (size_t bin = 0; bin < count && !job.reached_eof; ++bin) {
        uint64_t read_start = (dec->total_frames * (uint64_t)bin + count - 1) / count;
        uint64_t read_end = (dec->total_frames * (uint64_t)(bin + 1) + count - 1) / count;
        if (read_end > read_start) {
            if (job.sparse_seek) {
                if (read_end - read_start > job.window_frames) {
                    read_start += ((read_end - read_start) - job.window_frames) / 2;
                    read_end = read_start + job.window_frames;
                }
                if (!waveform_seek(&job, read_start)) goto done;
            }
            if (job.frame > read_end) continue;
            if (!waveform_read_bin(&job, bin, read_end)) goto done;
        }
        completed_bins = bin + 1;
        if (progress && completed_bins % 4 == 0) {
            if (waveform_cancel_or_expired(&job.cancel)) goto done;
            waveform_normalize_prefix(bins, count, completed_bins, scratch->sums,
                                      scratch->sample_counts, scratch->rms);
            progress(bins, count, completed_bins, progress_user);
        }
    }

    if (waveform_over_budget(&job) || !job.decoded_samples || waveform_cancel_or_expired(&job.cancel)) goto done;
    waveform_normalize_prefix(bins, count, count, scratch->sums,
                              scratch->sample_counts, scratch->rms);
    if (progress && completed_bins && completed_bins % 4 != 0) {
        if (waveform_cancel_or_expired(&job.cancel)) goto done;
        /* This is the terminal prefix (possibly shortened by an early EOF). */
        waveform_normalize_prefix(bins, count, completed_bins, scratch->sums,
                                  scratch->sample_counts, scratch->rms);
        progress(bins, count, completed_bins, progress_user);
    }
    ok = !waveform_cancel_or_expired(&job.cancel);

done:
    if (opened) decoder_close(dec);
    free(scratch);
    if (!ok) memset(bins, 0, count);
    return ok;
}
