#ifndef ARTWORK_MEMORY_H
#define ARTWORK_MEMORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "artwork_priority.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ARTWORK_FORMAT_UNKNOWN = 0,
    ARTWORK_FORMAT_JPEG,
    ARTWORK_FORMAT_PNG,
    ARTWORK_FORMAT_BMP,
    ARTWORK_FORMAT_PNG_STREAMING,
    /* Progressive (SOF2) JPEG -- decoded via a separate vendored libjpeg
     * fallback (src/library/artwork/decode/cover_decode.c), never tjpgd (which rejects
     * SOF2 outright). Its memory profile is fundamentally different from
     * baseline ARTWORK_FORMAT_JPEG: dominated by a coefficient buffer that
     * scales with NATIVE image dimensions, not the requested output size --
     * see artwork_estimate_decode_bytes()'s progressive_coeff_bytes
     * parameter. */
    ARTWORK_FORMAT_JPEG_PROGRESSIVE,
    /* Baseline (SOF0) JPEG decoded via libjpeg when tjpgd rejects its chroma sampling or fails to decode.
     * Uses the libjpeg workspace plus progressive_coeff_bytes from jpeg_probe(), because a header probe
     * cannot distinguish single-scan from sequential-multiscan SOF0 (passing 0 risks OOM on multiscan files). */
    ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE,
} artwork_format_t;

/* Returns current MemAvailable in bytes from /proc/meminfo (cached briefly). */
size_t system_get_mem_available_bytes(void);

/* True while swap is nearly full (see swap_pressure.h). Shares the cached
 * /proc/meminfo read of system_get_mem_available_bytes(). */
bool system_swap_under_pressure(void);

/* Test hook: inject mock available memory (0 to disable mock) */
void system_set_mock_mem_available(size_t bytes);

/* Estimates peak decode RAM in bytes, or returns SIZE_MAX on overflow or invalid dimensions.
 * native_w/native_h: post-scale output size for JPEG/JPEG_PROGRESSIVE/JPEG_LIBJPEG_BASELINE; true source size for PNG, PNG_STREAMING, and BMP.
 * PNG_STREAMING derives its downscaled output internally while billing native-width row buffers.
 * progressive_coeff_bytes: coefficient buffer estimate from jpeg_probe() for JPEG_PROGRESSIVE and JPEG_LIBJPEG_BASELINE; pass 0 for other formats.
 * png_native_bpp: IHDR bits-per-pixel from lodepng_get_bpp() for PNG and PNG_STREAMING (scales row/scanline buffers); pass 0 for other formats. */
size_t artwork_estimate_decode_bytes(artwork_format_t fmt, size_t compressed_size,
                                     size_t native_w, size_t native_h,
                                     size_t target_w, size_t target_h,
                                     uint64_t progressive_coeff_bytes,
                                     uint32_t png_native_bpp);

/* Checks if MemAvailable satisfies (reserve + estimated_bytes). */
bool artwork_check_memory_admission(artwork_priority_t prio, size_t estimated_bytes);

/* The per-priority reserve artwork_check_memory_admission() itself uses --
 * exported as the single source of truth for src/library/metadata/parsing/metadata.c's own
 * child-process memory-ceiling use of the same reserve tiers. Unknown/
 * out-of-range values return the most conservative (WARMER) reserve. */
size_t artwork_reserve_bytes_for_priority(artwork_priority_t prio);

#ifdef __cplusplus
}
#endif

#endif /* ARTWORK_MEMORY_H */
