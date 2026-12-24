#include "artwork_memory.h"
#include "../decode/cover_decode.h"  /* MAX_PNG_STREAMING_NATIVE_SIDE, jpeg_scale_for_target() */
#include "artwork_clock.h"
#include "../../../core/system/runtime/swap_pressure.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* --- System MemAvailable Helper with Short Cache --- */

#define MEMINFO_CACHE_TTL_MS 50ULL

static size_t mock_mem_available_bytes = 0;
static bool swap_pressure_state;

void system_set_mock_mem_available(size_t bytes) {
    mock_mem_available_bytes = bytes;
}

/* compas-sdtool runs on computers with more memory and no /proc/meminfo
 * (macOS, Windows), and builds with a larger value. */
#ifndef ARTWORK_FALLBACK_MEM_BYTES
#define ARTWORK_FALLBACK_MEM_BYTES (64U * 1024U * 1024U)
#endif

size_t system_get_mem_available_bytes(void) {
    if (mock_mem_available_bytes > 0) {
        return mock_mem_available_bytes;
    }

    static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t last_check_ms = 0;
    static size_t cached_mem_bytes = 0;

    uint64_t now = artwork_monotonic_ms();

    pthread_mutex_lock(&mem_lock);
    if (now - last_check_ms < MEMINFO_CACHE_TTL_MS && last_check_ms != 0) {
        size_t result = cached_mem_bytes;
        pthread_mutex_unlock(&mem_lock);
        return result;
    }

    FILE * f = fopen("/proc/meminfo", "r");
    if (!f) {
#ifdef HOST_BUILD
        /* On host simulator without /proc/meminfo, return a healthy default */
        cached_mem_bytes = ARTWORK_FALLBACK_MEM_BYTES;
        last_check_ms = now;
        pthread_mutex_unlock(&mem_lock);
        return cached_mem_bytes;
#else
        /* On target, failure to read /proc/meminfo must fail safe: return 0
         * so optional thumbnail and warmer jobs are refused rather than crashing. */
        cached_mem_bytes = 0;
        last_check_ms = now;
        pthread_mutex_unlock(&mem_lock);
        return 0;
#endif
    }

    char line[128];
    unsigned long mem_avail_kb = 0;
    unsigned long mem_free_kb = 0;
    unsigned long buffers_kb = 0;
    unsigned long cached_kb = 0;
    unsigned long swap_total_kb = 0;
    unsigned long swap_free_kb = 0;
    bool found_avail = false;
    bool found_swap_free = false;

    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemAvailable: %lu kB", &mem_avail_kb) == 1) {
            found_avail = true;
            continue;
        }
        if (sscanf(line, "SwapTotal: %lu kB", &swap_total_kb) == 1) continue;
        if (sscanf(line, "SwapFree: %lu kB", &swap_free_kb) == 1) {
            found_swap_free = true;
            break;  /* SwapFree follows SwapTotal; nothing needed after it */
        }
        sscanf(line, "MemFree: %lu kB", &mem_free_kb);
        sscanf(line, "Buffers: %lu kB", &buffers_kb);
        sscanf(line, "Cached: %lu kB", &cached_kb);
    }
    fclose(f);

    if (found_avail) {
        cached_mem_bytes = (size_t) mem_avail_kb * 1024U;
    } else if (mem_free_kb > 0) {
        cached_mem_bytes = (size_t) (mem_free_kb + buffers_kb + cached_kb) * 1024U;
    } else {
        cached_mem_bytes = 0;
    }

    if (found_swap_free)
        swap_pressure_state = swap_pressure_next(swap_pressure_state, swap_total_kb, swap_free_kb);
    last_check_ms = now;
    size_t result = cached_mem_bytes;
    pthread_mutex_unlock(&mem_lock);
    return result;
}

bool system_swap_under_pressure(void) {
    if (mock_mem_available_bytes > 0) return false;
    (void) system_get_mem_available_bytes();  /* refreshes the cached swap state */
    return swap_pressure_state;
}

/* --- Overflow-Safe Format-Aware Memory Estimation --- */

size_t artwork_estimate_decode_bytes(artwork_format_t fmt, size_t compressed_size,
                                     size_t native_w, size_t native_h,
                                     size_t target_w, size_t target_h,
                                     uint64_t progressive_coeff_bytes,
                                     uint32_t png_native_bpp) {
    if (native_w == 0 || native_h == 0 || target_w == 0 || target_h == 0) return SIZE_MAX;
    /* PNG_STREAMING allows up to MAX_PNG_STREAMING_NATIVE_SIDE because its peak RAM scales with post-scale output, not native size.
     * Keep this limit aligned with cover_decode.c so valid streaming PNGs are not rejected here. */
    size_t max_native = (fmt == ARTWORK_FORMAT_PNG_STREAMING) ? MAX_PNG_STREAMING_NATIVE_SIDE : 4096;
    if (native_w > max_native || native_h > max_native || target_w > 1024 || target_h > 1024) return SIZE_MAX;

    /* Native RGB888 output buffer -- not billed for PNG_STREAMING, which
     * never materializes one at native resolution; its real transient
     * costs (bounded by the post-scale size instead) are billed entirely
     * through decoder_workspace below. */
    uint64_t native_bytes = (fmt == ARTWORK_FORMAT_PNG_STREAMING) ? 0ULL
                           : (uint64_t) native_w * (uint64_t) native_h * 3ULL;
    /* Resized target RGB565 buffer */
    uint64_t target_bytes = (uint64_t) target_w * (uint64_t) target_h * 2ULL;

    /* Per-format transient workspace (bytes): LodePNG inflate/unfilter buffers, tjpgd ~32 KiB, libjpeg 128 KiB + coeff buffer, BMP ~16 KiB.
     * For all JPEG formats, native_w/native_h are post-scale RGB888 dimensions; native-scale coefficient buffers are billed via
     * progressive_coeff_bytes (0 for single-scan sequential files). */
    uint64_t decoder_workspace = 64ULL * 1024ULL;
    if (fmt == ARTWORK_FORMAT_PNG) {
        /* LodePNG holds scanlines+decoded (pair1), frees scanlines, then allocates decoded+conversion (pair2); take max since they never coexist.
         * row_bytes accounts for >32 bpp sources such as 16-bit RGBA (8*w).
         * ICC uses a fixed 256 KiB estimate (not the 1 MiB decoder safety cap) because lodepng_inspect() stops at IHDR before iCCP. */
        uint32_t bpp = png_native_bpp ? png_native_bpp : 32;
        uint64_t row_bytes = ((uint64_t) native_w * (uint64_t) bpp + 7ULL) / 8ULL;
        uint64_t argb_row_bytes = 4ULL * (uint64_t) native_w;
        uint64_t stride_bytes = row_bytes > argb_row_bytes ? row_bytes : argb_row_bytes;
        uint64_t icc_estimate_bytes = 256ULL * 1024ULL;
        uint64_t pair1_bytes = 2ULL * stride_bytes * (uint64_t) native_h;
        uint64_t pair2_bytes = stride_bytes * (uint64_t) native_h
                              + 4ULL * (uint64_t) native_w * (uint64_t) native_h;
        uint64_t peak_pair_bytes = pair1_bytes > pair2_bytes ? pair1_bytes : pair2_bytes;
        decoder_workspace = peak_pair_bytes + icc_estimate_bytes + (128ULL * 1024ULL);
    } else if (fmt == ARTWORK_FORMAT_PNG_STREAMING) {
        /* decode_png_streaming() peak: separate IDAT copy, 32 KiB tinfl dict, two native filter rows, column accumulators,
         * and downscaled RGB888 output (no native-resolution RGB888 buffer is allocated, so native_bytes is 0 above). */
        uint32_t bpp_bytes = png_native_bpp ? (png_native_bpp / 8) : 4;
        uint64_t row_bytes = (uint64_t) native_w * (uint64_t) bpp_bytes + 1ULL;
        uint8_t scale = jpeg_scale_for_target((int) native_w, (int) native_h,
                                              (int) target_w, (int) target_h);
        uint64_t scaled_w = native_w >> scale, scaled_h = native_h >> scale;
        if (scaled_w < 1) scaled_w = 1;
        if (scaled_h < 1) scaled_h = 1;
        uint64_t scaled_rgb888_bytes = scaled_w * scaled_h * 3ULL;
        uint64_t accum_bytes = scaled_w * 4ULL * 3ULL;
        decoder_workspace = (uint64_t) compressed_size /* idat_buf copy */
                           + 32768ULL /* tinfl dictionary */
                           + (2ULL * row_bytes) /* row_curr/row_prev */
                           + accum_bytes
                           + scaled_rgb888_bytes;
    } else if (fmt == ARTWORK_FORMAT_JPEG) {
        decoder_workspace = 32ULL * 1024ULL;
    } else if (fmt == ARTWORK_FORMAT_JPEG_PROGRESSIVE || fmt == ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE) {
        /* 128KiB workspace (Huffman tables, MCU row buffers, jpeg_decompress_
         * struct) -- larger than baseline tjpgd's flat 32KiB since libjpeg's
         * struct/table footprint is genuinely bigger, independent of image
         * size. progressive_coeff_bytes (the real, dimension/sampling-
         * dependent cost) is added on top, not folded into this constant --
         * non-zero for JPEG_LIBJPEG_BASELINE too when it is multiscan;
         * single-scan sequential files bill 0. */
        decoder_workspace = 128ULL * 1024ULL + progressive_coeff_bytes;
    } else if (fmt == ARTWORK_FORMAT_BMP) {
        decoder_workspace = 16ULL * 1024ULL;
    }

    uint64_t total = (uint64_t) compressed_size + native_bytes + target_bytes + decoder_workspace;
    if (total > (uint64_t) SIZE_MAX) return SIZE_MAX;
    return (size_t) total;
}

/* --- Memory Admission Check --- */

#define MEM_RESERVE_PLAYER    (2U * 1024U * 1024U)  /* 2 MiB reserve for player cover */
#define MEM_RESERVE_THUMBNAIL (4U * 1024U * 1024U)  /* 4 MiB reserve for visible thumbnails */
#define MEM_RESERVE_WARMER    (8U * 1024U * 1024U)  /* 8 MiB reserve for background warmer */

/* Single source of truth for the per-priority reserve, shared with
 * src/library/metadata/parsing/metadata.c's metadata_artwork_limit_memory() -- that function
 * bounds the isolated artwork-extraction child process's own RLIMIT_AS
 * ceiling, which used to hardcode this same WARMER reserve regardless of
 * the caller's real priority, holding an interactive PRIO_PLAYER request to
 * the background warmer's own strictest headroom. Unknown/out-of-range
 * values default to the most conservative (WARMER) reserve, same as the
 * fallback this function already had before this was pulled out. */
size_t artwork_reserve_bytes_for_priority(artwork_priority_t prio) {
    if (prio == ARTWORK_PRIO_PLAYER) return MEM_RESERVE_PLAYER;
    if (prio == ARTWORK_PRIO_THUMBNAIL) return MEM_RESERVE_THUMBNAIL;
    return MEM_RESERVE_WARMER;
}

bool artwork_check_memory_admission(artwork_priority_t prio, size_t estimated_bytes) {
    if (estimated_bytes == SIZE_MAX) return false;

    size_t reserve = artwork_reserve_bytes_for_priority(prio);
    size_t available = system_get_mem_available_bytes();
    if (available < reserve) return false;
    return (available - reserve) >= estimated_bytes;
}
