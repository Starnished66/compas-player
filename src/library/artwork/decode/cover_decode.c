#include "cover_decode.h"
#include "../support/library_endian.h"

#include "lvgl/src/libs/tjpgd/tjpgd.h"
#include "lvgl/src/libs/lodepng/lodepng.h"
#include "miniz_tinfl.h"
/* libjpeg fallback (decode_jpeg_libjpeg_rgb888() below) -- tjpgd above stays
 * the first decoder tried for every ORDINARY baseline JPEG. Three cases
 * reach libjpeg: progressive (SOF2, which tjpgd rejects outright), baseline
 * (SOF0) with a chroma sampling factor tjpgd's own minimal whitelist rejects
 * (e.g. vertical-only/4:4:0 subsampling), and an "ordinary" baseline SOF0
 * that tjpgd's own jd_prepare()/jd_decomp() nonetheless fails on (a
 * combined/fat Huffman table over its JD_SZBUF segment-read limit, an SOS
 * Huffman-selector pairing its minimal implementation doesn't expect,
 * sequential-multiscan, ...) -- see cover_decode_to_rgb565_ex()'s own
 * ARTWORK_FORMAT_JPEG handling for that last, unconditional retry. See
 * jpeg_probe_t. */
#include <stdio.h>  /* jpeglib.h expects size_t/FILE to already be visible */
#include "jpeglib.h"
#include "jerror.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <setjmp.h>

#include "../coordinator/artwork_coordinator.h"
#include "../albumart/albumart.h"
#include "../../../core/system/logging/debug_log.h"
#include "../../../core/ui/display/rgb565_dither.h"
#include "../../../core/ui/display/rgb565_sample.h"

static bool rgb888_size_ok(size_t width, size_t height, size_t max_side, size_t * out_bytes) {
    if (width == 0 || height == 0 || width > max_side || height > max_side) return false;
    if (width > SIZE_MAX / height || width * height > SIZE_MAX / 3U) return false;
    size_t bytes = width * height * 3U;
    if (bytes > (size_t) max_side * (size_t) max_side * 3U) return false;
    if (out_bytes) *out_bytes = bytes;
    return true;
}

typedef struct {
    const uint8_t * data;
    uint32_t size;
    uint32_t pos;
    uint8_t * out_buf; /* RGB888, one row per native decoded pixel */
    int out_w;
    int out_h;
} jpeg_ctx_t;

static size_t jpeg_mem_read(JDEC * jd, uint8_t * buff, size_t ndata) {
    jpeg_ctx_t * ctx = (jpeg_ctx_t *) jd->device;
    if (ctx->pos >= ctx->size) return 0;

    size_t avail = ctx->size - ctx->pos;
    size_t n = ndata < avail ? ndata : avail;
    if (buff) memcpy(buff, ctx->data + ctx->pos, n);
    ctx->pos += (uint32_t) n;
    return n;
}

static int jpeg_mem_output(JDEC * jd, void * bitmap, JRECT * rect) {
    jpeg_ctx_t * ctx = (jpeg_ctx_t *) jd->device;
    int w = rect->right - rect->left + 1;
    int h = rect->bottom - rect->top + 1;
    const uint8_t * src = (const uint8_t *) bitmap;

    for (int y = 0; y < h; y++) {
        int dy = rect->top + y;
        if (dy < 0 || dy >= ctx->out_h) continue;

        int copy_w = w;
        if (rect->left + copy_w > ctx->out_w) copy_w = ctx->out_w - rect->left;
        if (copy_w <= 0) continue;

        uint8_t * dst_row = ctx->out_buf + (size_t) dy * ctx->out_w * 3 + (size_t) rect->left * 3;
        const uint8_t * src_row = src + (size_t) y * w * 3;
        for (int x = 0; x < copy_w; x++) {
            dst_row[x * 3 + 0] = src_row[x * 3 + 2]; /* R <- src B */
            dst_row[x * 3 + 1] = src_row[x * 3 + 1]; /* G <- src G */
            dst_row[x * 3 + 2] = src_row[x * 3 + 0]; /* B <- src R */
        }
    }
    return 1;
}

/* Real coefficient-buffer estimate from actual SOF component sampling
 * factors -- see jpeg_probe_t's own doc comment (cover_decode.h) for the
 * MCU-rounding rationale. Never assumes 4:2:0; reads the real factors. */
static uint64_t jpeg_probe_coeff_bytes(int width, int height, int num_comp,
                                       const uint8_t * h_samp, const uint8_t * v_samp) {
    int h_max = 1, v_max = 1;
    for (int i = 0; i < num_comp; i++) {
        if (h_samp[i] > h_max) h_max = h_samp[i];
        if (v_samp[i] > v_max) v_max = v_samp[i];
    }
    if (h_max <= 0 || v_max <= 0) return 0;

    uint64_t mcus_per_row = ((uint64_t) width + (uint64_t) (8 * h_max) - 1) / (uint64_t) (8 * h_max);
    uint64_t mcus_per_col = ((uint64_t) height + (uint64_t) (8 * v_max) - 1) / (uint64_t) (8 * v_max);

    uint64_t total = 0;
    for (int i = 0; i < num_comp; i++) {
        uint64_t blocks_wide = mcus_per_row * (uint64_t) h_samp[i];
        uint64_t blocks_high = mcus_per_col * (uint64_t) v_samp[i];
        /* 64 coefficients/block * sizeof(int16_t) = 128 bytes/block. Checked
         * multiply order (blocks first, then *128) keeps every intermediate
         * well under uint64_t range for any width/height this ever sees --
         * SOF fields are 16-bit, so blocks_wide/high are individually
         * bounded near 8192 each, nowhere near overflow. */
        total += blocks_wide * blocks_high * 128ULL;
    }
    return total;
}

/* Mirrors lvgl/src/libs/tjpgd/tjpgd.c's own SOF0 sampling-factor whitelist
 * exactly (its jd_prepare() switch(marker) case 0xC0 handler): only 1 or 3
 * components; component 0 (Y) must be 4:4:4 (h=1,v=1), 4:2:0 (h=2,v=2), or
 * 4:2:2-horizontal (h=2,v=1); every other component (Cb/Cr) must be h=1,v=1.
 * Used only for SOF0 -- SOF2 is routed via is_progressive regardless. The
 * component-count test also keeps 4-component CMYK/YCCK files away from
 * tjpgd: they go to the libjpeg path, which converts them to RGB. */
static bool tjpgd_supports_sof0_sampling(int num_comp, const uint8_t * h_samp, const uint8_t * v_samp) {
    if (num_comp != 1 && num_comp != 3) return false;
    bool y_ok = (h_samp[0] == 1 && v_samp[0] == 1) ||
               (h_samp[0] == 2 && v_samp[0] == 2) ||
               (h_samp[0] == 2 && v_samp[0] == 1);
    if (!y_ok) return false;
    for (int i = 1; i < num_comp; i++) {
        if (h_samp[i] != 1 || v_samp[i] != 1) return false;
    }
    return true;
}

static bool jpeg_probe_frame(const uint8_t * data, uint32_t size, jpeg_probe_t * result, uint32_t * after_sof);
static bool jpeg_probe_sof(const uint8_t * data, uint32_t size, uint32_t pos, uint32_t seg_len,
                           uint8_t marker, jpeg_probe_t * result, uint32_t * after_sof);

/* Component count of the first SOS at or after pos, or 0 if none is found. */
static int jpeg_first_scan_components(const uint8_t * data, uint32_t size, uint32_t pos) {
    while (size - pos > 3 && data[pos] == 0xFF) {
        uint8_t marker = data[pos + 1];
        pos += 2;
        if (marker == 0xFF) { pos--; continue; } /* fill byte */
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) continue;
        if (marker == 0xD9) return 0;
        uint32_t seg_len = ((uint32_t) data[pos] << 8) | (uint32_t) data[pos + 1];
        if (seg_len < 2 || size - pos < seg_len) return 0;
        if (marker == 0xDA) return seg_len >= 3 ? data[pos + 2] : 0;
        pos += seg_len;
    }
    return 0;
}

bool jpeg_probe(const uint8_t * data, uint32_t size, jpeg_probe_t * result) {
    uint32_t after_sof = 0;
    if (!jpeg_probe_frame(data, size, result, &after_sof)) return false;
    /* libjpeg only keeps a coefficient array when the first scan lacks a
     * component (or the file is progressive). */
    if (result->supported && !result->is_progressive && result->coeff_bytes &&
        jpeg_first_scan_components(data, size, after_sof) == result->num_components)
        result->coeff_bytes = 0;
    return true;
}

static bool jpeg_probe_frame(const uint8_t * data, uint32_t size, jpeg_probe_t * result, uint32_t * after_sof) {
    memset(result, 0, sizeof(*result));
    if (!data || size < 4 || data[0] != 0xFF || data[1] != 0xD8) return false; /* not even a JPEG SOI */

    uint32_t pos = 2; /* invariant, maintained by every advance below: pos <= size */
    while (size - pos > 1) {
        if (data[pos] != 0xFF) return false; /* expected a marker, stream is malformed */
        uint8_t marker = data[pos + 1];
        pos += 2;
        /* JPEG allows arbitrary 0xFF fill bytes before the real marker code. */
        while (marker == 0xFF && pos < size) {
            marker = data[pos];
            pos++;
        }
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue; /* TEM, RSTn -- no length/payload */
        if (marker == 0xD9) return false; /* EOI reached, no SOF ever found */
        /* Every remaining-length check below is `size - pos` (never
         * `pos + N > size`) specifically because pos/size are both
         * attacker-influenced uint32_t: an addition-based check can wrap
         * around near UINT32_MAX and silently pass when it shouldn't.
         * Subtraction is safe here only because pos <= size is an
         * invariant maintained by every advance in this function -- never
         * introduce a new advance without re-checking that it holds. */
        if (size - pos < 2) return false; /* truncated before a length field */
        uint32_t seg_len = ((uint32_t) data[pos] << 8) | (uint32_t) data[pos + 1];
        if (seg_len < 2 || size - pos < seg_len) return false; /* malformed/truncated segment */

        bool is_sof = (marker >= 0xC0 && marker <= 0xCF) && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
        if (is_sof) return jpeg_probe_sof(data, size, pos, seg_len, marker, result, after_sof);

        pos += seg_len; /* not a SOF -- skip this segment (APPn/COM/DQT/DHT/DRI/...) */
    }
    return false; /* ran out of data before any SOF marker */
}

static bool jpeg_probe_sof(const uint8_t * data, uint32_t size, uint32_t pos, uint32_t seg_len,
                           uint8_t marker, jpeg_probe_t * result, uint32_t * after_sof) {
    /* SOF payload: precision, height, width, count, then three bytes per component. */
    uint32_t payload = pos + 2;
    if (seg_len < 8 || size - payload < 6) return false;
    int height = ((int) data[payload + 1] << 8) | (int) data[payload + 2];
    int width = ((int) data[payload + 3] << 8) | (int) data[payload + 4];
    int num_comp = data[payload + 5];
    if (width <= 0 || height <= 0 || num_comp <= 0 || num_comp > 4) return false;
    uint32_t comp_bytes = (uint32_t) num_comp * 3;
    /* Bound the component table by both its declared segment and the input. */
    if (seg_len < 8 + comp_bytes) return false;
    if (size - payload < 6 + comp_bytes) return false;

    /* Support sequential/progressive DCT frames; libjpeg rejects unsupported precision. */
    bool sequential = marker == 0xC0 || marker == 0xC1 || marker == 0xC9;
    bool progressive = marker == 0xC2 || marker == 0xCA;
    if (!sequential && !progressive) {
        result->supported = false;
        return true;
    }

    uint8_t h_samp[4], v_samp[4];
    for (int i = 0; i < num_comp; i++) {
        uint8_t samp = data[payload + 6 + i * 3 + 1];
        h_samp[i] = (samp >> 4) & 0x0F;
        v_samp[i] = samp & 0x0F;
        /* JPEG sampling factors must be in 1..4. */
        if (h_samp[i] == 0 || h_samp[i] > 4 || v_samp[i] == 0 || v_samp[i] > 4) return false;
    }

    result->is_progressive = progressive;
    result->supported = true;
    result->native_w = width;
    result->native_h = height;
    result->num_components = num_comp;
    *after_sof = pos + seg_len;
    result->coeff_bytes =
        jpeg_probe_coeff_bytes(width, height, num_comp, h_samp, v_samp);
    result->tjpgd_incompatible = !result->is_progressive &&
        (marker != 0xC0 || !tjpgd_supports_sof0_sampling(num_comp, h_samp, v_samp));
    return true;
}
static cover_decode_result_t decode_jpeg_rgb888(const uint8_t * data, uint32_t size, size_t max_side,
                                                int target_w, int target_h,
                                                uint8_t ** out_buf, int * out_w, int * out_h) {
    uint8_t workbuf[8192];
    JDEC jd;
    jpeg_ctx_t ctx = { .data = data, .size = size, .pos = 0, .out_buf = NULL, .out_w = 0, .out_h = 0 };

    if (jd_prepare(&jd, jpeg_mem_read, workbuf, sizeof(workbuf), &ctx) != JDR_OK) {
        return COVER_DECODE_FAIL_UNSUPPORTED;
    }

    if (!jpeg_decode_dims_ok((int) jd.width, (int) jd.height, target_w, target_h)) {
        return COVER_DECODE_FAIL_OVERSIZED;
    }

    uint8_t scale = jpeg_scale_for_target((int) jd.width, (int) jd.height, target_w, target_h);
    int scaled_w = (int) (jd.width >> scale);
    int scaled_h = (int) (jd.height >> scale);
    size_t scaled_bytes = 0;
    if (!rgb888_size_ok((size_t) scaled_w, (size_t) scaled_h, max_side, &scaled_bytes)) {
        return COVER_DECODE_FAIL_OVERSIZED;
    }

    uint8_t * buf = calloc(1, scaled_bytes);
    if (!buf) {
        return COVER_DECODE_FAIL_ALLOC;
    }

    ctx.out_buf = buf;
    ctx.out_w = scaled_w;
    ctx.out_h = scaled_h;

    if (jd_decomp(&jd, jpeg_mem_output, scale) != JDR_OK) {
        free(buf);
        return COVER_DECODE_FAIL_UNSUPPORTED;
    }

    *out_buf = buf;
    *out_w = scaled_w;
    *out_h = scaled_h;
    return COVER_DECODE_OK;
}

struct my_jpeg_error_mgr {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
    cover_decode_result_t fail_code;
};

static void my_jpeg_error_exit(j_common_ptr cinfo) {
    struct my_jpeg_error_mgr * myerr = (struct my_jpeg_error_mgr *) cinfo->err;
    if (cinfo->err && cinfo->err->msg_code == JERR_OUT_OF_MEMORY) {
        myerr->fail_code = COVER_DECODE_FAIL_ALLOC;
    } else {
        myerr->fail_code = COVER_DECODE_FAIL_UNSUPPORTED;
    }
    longjmp(myerr->setjmp_buffer, 1);
}

/* Convert one libjpeg CMYK row to RGB888. Adobe CMYK and YCCK use inverted
 * channels; ordinary CMYK stores ink amounts and needs the complementary
 * channels. */
static void cmyk_row_to_rgb888(const uint8_t * cmyk, uint8_t * rgb, int width, bool inverted) {
    for (int x = 0; x < width; x++) {
        unsigned k = cmyk[x * 4 + 3];
        if (!inverted) k = 255U - k;
        for (int channel = 0; channel < 3; channel++) {
            unsigned ink = cmyk[x * 4 + channel];
            if (!inverted) ink = 255U - ink;
            rgb[x * 3 + channel] = (uint8_t) ((ink * k + 127) / 255);
        }
    }
}

static bool jpeg_read_rgb_row(struct jpeg_decompress_struct * cinfo, uint8_t * rgb_row, uint8_t * cmyk_row,
                              int width, bool is_cmyk, bool inverted_cmyk) {
    JSAMPROW row_ptr = (JSAMPROW) (is_cmyk ? cmyk_row : rgb_row);
    if (jpeg_read_scanlines(cinfo, &row_ptr, 1) == 0) return false;
    if (is_cmyk) cmyk_row_to_rgb888(cmyk_row, rgb_row, width, inverted_cmyk);
    return true;
}

/* Handles progressive (SOF2) JPEGs, baseline (SOF0) JPEGs whose chroma
 * sampling tjpgd's own minimal whitelist rejects, and any other "ordinary"
 * baseline SOF0 that tjpgd's own jd_prepare()/jd_decomp() nonetheless failed
 * on (decode_jpeg_rgb888()'s caller retries here) -- see jpeg_probe_t. The
 * actual decode logic below is not progressive-specific in any way; it is a
 * plain libjpeg header/scale/scanline-loop decode. A genuinely
 * sequential-multiscan SOF0 (legal JPEG, but rare) needs the same full
 * native-sized coefficient buffer as true progressive; jpeg_probe() now
 * bills that conservatively for every SOF0/SOF2 via coeff_bytes regardless
 * of whether a given file turns out to be multiscan, so admission already
 * accounts for the worst case and no separate rejection is needed here. */

static cover_decode_result_t decode_jpeg_libjpeg_rgb888(const uint8_t * data, uint32_t size, size_t max_side,
                                                         int target_w, int target_h,
                                                         uint8_t ** out_buf, int * out_w, int * out_h) {
    if (!out_buf || !out_w || !out_h) return COVER_DECODE_FAIL_UNSUPPORTED;
    *out_buf = NULL;
    *out_w = 0;
    *out_h = 0;
    if (!data || size == 0) return COVER_DECODE_FAIL_UNSUPPORTED;

    struct jpeg_decompress_struct cinfo;
    struct my_jpeg_error_mgr jerr;
    /* volatile: modified after setjmp() and read in the setjmp() recovery
     * block below (reached via longjmp() from deep inside libjpeg, e.g.
     * during jpeg_read_scanlines()) -- a non-volatile automatic variable's
     * value after a longjmp is unspecified by the C standard unless it was
     * never written between the setjmp() call and the longjmp(). */
    uint8_t * volatile raw_buf = NULL;
    uint8_t * volatile cmyk_row = NULL; /* one CMYK scanline, only for 4-component files */

    memset(&cinfo, 0, sizeof(cinfo));
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = my_jpeg_error_exit;
    jerr.fail_code = COVER_DECODE_FAIL_UNSUPPORTED;

    if (setjmp(jerr.setjmp_buffer)) {
        if (raw_buf) {
            free(raw_buf);
            raw_buf = NULL;
        }
        free(cmyk_row);
        jpeg_destroy_decompress(&cinfo);
        return jerr.fail_code;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, (size_t) size);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return COVER_DECODE_FAIL_UNSUPPORTED;
    }

    /* Scaling: mirror baseline tjpgd policy for consistency across decoders */
    uint8_t n = jpeg_scale_for_target((int) cinfo.image_width, (int) cinfo.image_height,
                                      target_w, target_h);
    cinfo.scale_num = 1;
    cinfo.scale_denom = 1U << n;

    /* libjpeg cannot convert 4-component input (Adobe CMYK / YCCK) to RGB;
     * decode it as CMYK and fold K in per row below. */
    bool is_cmyk = cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK;
    bool inverted_cmyk = cinfo.saw_Adobe_marker || cinfo.jpeg_color_space == JCS_YCCK;
    cinfo.out_color_space = is_cmyk ? JCS_CMYK : JCS_RGB;
    cinfo.do_fancy_upsampling = FALSE;
    cinfo.do_block_smoothing = FALSE;
    cinfo.dct_method = JDCT_ISLOW;

    jpeg_calc_output_dimensions(&cinfo);

    int out_width = (int) cinfo.output_width;
    int out_height = (int) cinfo.output_height;

    size_t needed_bytes = 0;
    if (!rgb888_size_ok((size_t) out_width, (size_t) out_height, max_side, &needed_bytes)) {
        jpeg_destroy_decompress(&cinfo);
        return COVER_DECODE_FAIL_OVERSIZED;
    }

    raw_buf = malloc(needed_bytes);
    if (!raw_buf) {
        jpeg_destroy_decompress(&cinfo);
        return COVER_DECODE_FAIL_ALLOC;
    }

    if (is_cmyk) {
        cmyk_row = malloc((size_t) out_width * 4U);
        if (!cmyk_row) {
            free(raw_buf);
            jpeg_destroy_decompress(&cinfo);
            return COVER_DECODE_FAIL_ALLOC;
        }
    }

    /* jpeg_start_decompress handles multi-scan input consumption for progressive JPEG */
    (void) jpeg_start_decompress(&cinfo);

    while (cinfo.output_scanline < cinfo.output_height) {
        uint8_t * rgb_row = raw_buf + (size_t) cinfo.output_scanline * (size_t) out_width * 3U;
        if (!jpeg_read_rgb_row(&cinfo, rgb_row, cmyk_row, out_width, is_cmyk, inverted_cmyk)) {
            free(raw_buf);
            free(cmyk_row);
            jpeg_destroy_decompress(&cinfo);
            return COVER_DECODE_FAIL_UNSUPPORTED;
        }
    }
    free(cmyk_row);
    cmyk_row = NULL;

    (void) jpeg_finish_decompress(&cinfo);

    /* libjpeg's default error policy is lenient about corrupt/truncated
     * entropy data (e.g. premature end of file): it emits a warning via
     * emit_message() and pads the remaining scanlines instead of failing,
     * whereas tjpgd correctly hard-fails on the same input. Silently
     * accepting that here would turn a genuinely corrupt/truncated
     * cover.jpg into a garbled image instead of correctly reporting no
     * usable art. jpeglib.h's own struct jpeg_error_mgr documents exactly
     * this check ("the surrounding application can check for bad data by
     * seeing if num_warnings is nonzero at the end of processing"). */
    if (jerr.pub.num_warnings > 0) {
        free(raw_buf);
        jpeg_destroy_decompress(&cinfo);
        return COVER_DECODE_FAIL_UNSUPPORTED;
    }

    jpeg_destroy_decompress(&cinfo);

    *out_buf = raw_buf;
    *out_w = out_width;
    *out_h = out_height;
    return COVER_DECODE_OK;
}

static bool inspect_png(const uint8_t * data, uint32_t size, int * out_w, int * out_h, uint32_t * out_bpp,
                        unsigned * out_colortype, unsigned * out_bitdepth, unsigned * out_interlace) {
    unsigned w = 0, h = 0;
    LodePNGState state;
    lodepng_state_init(&state);
    unsigned inspect_error = lodepng_inspect(&w, &h, &state, data, size);
    unsigned bpp = (inspect_error == 0) ? lodepng_get_bpp(&state.info_png.color) : 0;
    unsigned colortype = (inspect_error == 0) ? state.info_png.color.colortype : 0;
    unsigned bitdepth = (inspect_error == 0) ? state.info_png.color.bitdepth : 0;
    unsigned interlace = (inspect_error == 0) ? state.info_png.interlace_method : 0;
    lodepng_state_cleanup(&state);
    if (inspect_error != 0) return false;
    *out_w = (int) w;
    *out_h = (int) h;
    if (out_bpp) *out_bpp = (uint32_t) bpp;
    if (out_colortype) *out_colortype = colortype;
    if (out_bitdepth) *out_bitdepth = bitdepth;
    if (out_interlace) *out_interlace = interlace;
    return true;
}

/* Real ICC profiles (sRGB, Display P3, etc) this app will ever see attached
 * to actual cover art run a few KB to low hundreds of KB. LodePNG's own
 * default cap (max_icc_size, 16MB) exists only to stop a pathological
 * profile from inflating unbounded -- 16MB is still enough to blow past
 * artwork admission's own memory budget on this device, so cap it much
 * tighter here. This is decode-local, not a vendored-file change: iCCP
 * data is parsed but never used for cover art (no color management is
 * applied to decoded pixels), so a real profile larger than this is
 * rejected (COVER_DECODE_FAIL_UNSUPPORTED) with zero visible effect. */
#define COVER_PNG_MAX_ICC_BYTES (1024UL * 1024UL)

static cover_decode_result_t decode_png_rgb888(const uint8_t * data, uint32_t size, size_t max_side,
                                               uint8_t ** out_buf, int * out_w, int * out_h) {
    unsigned w = 0, h = 0;
    LodePNGState state;
    lodepng_state_init(&state);
    unsigned inspect_error = lodepng_inspect(&w, &h, &state, data, size);
    lodepng_state_cleanup(&state);
    if (inspect_error != 0) return COVER_DECODE_FAIL_UNSUPPORTED;
    if (!rgb888_size_ok(w, h, max_side, NULL)) return COVER_DECODE_FAIL_OVERSIZED;
    unsigned inspected_w = w, inspected_h = h;

    /* Inlined equivalent of lodepng_decode24() (LCT_RGB/8-bit output), not
     * the convenience wrapper, so max_icc_size can be capped -- see
     * COVER_PNG_MAX_ICC_BYTES's own comment. Also disables ancillary text
     * chunk storage, matching lodepng_decode_memory()'s own defaults (their
     * data is never used here either). */
    unsigned char * decoded = NULL;
    LodePNGState dec_state;
    lodepng_state_init(&dec_state);
    dec_state.info_raw.colortype = LCT_RGB;
    dec_state.info_raw.bitdepth = 8;
#ifdef LODEPNG_COMPILE_ANCILLARY_CHUNKS
    dec_state.decoder.read_text_chunks = 0;
    dec_state.decoder.remember_unknown_chunks = 0;
    dec_state.decoder.max_icc_size = COVER_PNG_MAX_ICC_BYTES;
#endif
    unsigned decode_error = lodepng_decode(&decoded, &w, &h, &dec_state, data, size);
    lodepng_state_cleanup(&dec_state);
    /* Our LVGL LodePNG fork returns a draw-buffer descriptor, not a raw
     * malloc buffer. RGB24 conversion writes packed RGB into its data field
     * (the descriptor's ARGB8888 stride is allocation capacity only). */
    lv_draw_buf_t * draw_buf = (lv_draw_buf_t *) decoded;
    if (decode_error == 83 /* LODEPNG_ERROR_OUT_OF_MEMORY */) {
        if (draw_buf) lv_draw_buf_destroy(draw_buf);
        return COVER_DECODE_FAIL_ALLOC;
    }
    if (decode_error != 0 || !draw_buf) {
        if (draw_buf) lv_draw_buf_destroy(draw_buf);
        return COVER_DECODE_FAIL_UNSUPPORTED;
    }
    size_t bytes = 0;
    if (w != inspected_w || h != inspected_h || !rgb888_size_ok(w, h, max_side, &bytes) ||
        !draw_buf->data || draw_buf->data_size < bytes) {
        lv_draw_buf_destroy(draw_buf);
        return COVER_DECODE_FAIL_UNSUPPORTED;
    }
    uint8_t * pixels = malloc(bytes);
    if (pixels) memcpy(pixels, draw_buf->data, bytes);
    lv_draw_buf_destroy(draw_buf);
    if (!pixels) return COVER_DECODE_FAIL_ALLOC;

    *out_buf = pixels;
    *out_w = (int) w;
    *out_h = (int) h;
    return COVER_DECODE_OK;
}

/* Enlarged covers use nearest-neighbor so small source art keeps its pixels
 * sharp instead of blurring. Truncation of f + 0.5 equals rounding for
 * f > -0.5; anything below clamps to 0 either way. */
static inline int nearest_index(float f, int n) {
    int i = (int) (f + 0.5f);
    return i < 0 ? 0 : (i >= n ? n - 1 : i);
}

/* Per-axis box-filter spans for downscaling. Destination index d covers the
 * source interval [(d + crop) / scale, (d + 1 + crop) / scale); each source
 * pixel it overlaps gets a weight proportional to the overlap. Weights are
 * 8-bit fixed point and sum to exactly 256 per index, so a flat area stays
 * flat and the 2-D accumulation (256 * 256 * 255) fits in 32 bits. Built once
 * per call; data holds first[n], count[n], then weights[n * stride]. */
typedef struct {
    int stride;
    int32_t * data;
} box_axis_t;

static bool box_axis_build(box_axis_t * axis, int src_n, int dst_n, float scale, float crop) {
    int stride = (int) (1.0f / scale) + 3;
    int32_t * data = malloc(sizeof(int32_t) * (size_t) dst_n * (size_t) (2 + stride));
    if (!data) return false;
    int32_t * first = data;
    int32_t * count = data + dst_n;
    int32_t * weights = data + 2 * (size_t) dst_n;

    for (int d = 0; d < dst_n; d++) {
        float a = (d + crop) / scale;
        float b = (d + 1 + crop) / scale;
        if (a < 0.0f) a = 0.0f;
        if (b > (float) src_n) b = (float) src_n;
        int f = (int) a;
        if (f > src_n - 1) f = src_n - 1;
        int l = b > a ? (int) ceilf(b) - 1 : f;
        if (l < f) l = f;
        if (l > src_n - 1) l = src_n - 1;
        if (l - f + 1 > stride) l = f + stride - 1;

        int32_t * w = weights + (size_t) d * stride;
        first[d] = f;
        count[d] = l - f + 1;
        if (l == f || b <= a) {
            w[0] = 256;
            count[d] = 1;
            continue;
        }
        /* Cumulative rounding so the weights telescope to exactly 256. */
        int prev = 0;
        for (int i = f; i <= l; i++) {
            float edge = (float) (i + 1) < b ? (float) (i + 1) : b;
            int cum = i == l ? 256 : (int) ((edge - a) / (b - a) * 256.0f + 0.5f);
            w[i - f] = cum - prev;
            prev = cum;
        }
    }
    axis->stride = stride;
    axis->data = data;
    return true;
}

/* Area-weighted downscale with cover-crop, shared by the RGB888 and RGB565
 * sources; is565 is a constant at both call sites so the fetch inlines. */
static inline __attribute__((always_inline)) bool box_downscale(const void * src, bool is565, int src_w, int src_h,
                                                                 uint16_t * dst, int dst_w, int dst_h, float scale,
                                                                 float crop_x, float crop_y) {
    box_axis_t xs, ys;
    if (!box_axis_build(&xs, src_w, dst_w, scale, crop_x)) return false;
    if (!box_axis_build(&ys, src_h, dst_h, scale, crop_y)) {
        free(xs.data);
        return false;
    }
    const int32_t * xfirst = xs.data;
    const int32_t * xcount = xs.data + dst_w;
    const int32_t * xw = xs.data + 2 * (size_t) dst_w;
    const int32_t * yfirst = ys.data;
    const int32_t * ycount = ys.data + dst_h;
    const int32_t * yw = ys.data + 2 * (size_t) dst_h;

    for (int dy = 0; dy < dst_h; dy++) {
        uint16_t * dst_row = dst + (size_t) dy * dst_w;
        const int32_t * wy = yw + (size_t) dy * ys.stride;
        for (int dx = 0; dx < dst_w; dx++) {
            const int32_t * wx = xw + (size_t) dx * xs.stride;
            uint32_t r_sum = 0, g_sum = 0, b_sum = 0;
            for (int j = 0; j < ycount[dy]; j++) {
                size_t row = (size_t) (yfirst[dy] + j) * src_w + xfirst[dx];
                uint32_t r_row = 0, g_row = 0, b_row = 0;
                for (int i = 0; i < xcount[dx]; i++) {
                    int r, g, b;
                    if (is565) {
                        rgb565_unpack(((const uint16_t *) src)[row + i], &r, &g, &b);
                    } else {
                        const uint8_t * p = (const uint8_t *) src + (row + i) * 3;
                        r = p[0];
                        g = p[1];
                        b = p[2];
                    }
                    r_row += (uint32_t) wx[i] * r;
                    g_row += (uint32_t) wx[i] * g;
                    b_row += (uint32_t) wx[i] * b;
                }
                r_sum += (uint32_t) wy[j] * r_row;
                g_sum += (uint32_t) wy[j] * g_row;
                b_sum += (uint32_t) wy[j] * b_row;
            }
            dst_row[dx] = rgb888_to_565_spatial_dithered((int) ((r_sum + 32768) >> 16), (int) ((g_sum + 32768) >> 16),
                                                         (int) ((b_sum + 32768) >> 16), dx, dy);
        }
    }
    free(xs.data);
    free(ys.data);
    return true;
}

static uint16_t * resize_cover_fit(const uint8_t * src, int src_w, int src_h, int dst_w, int dst_h) {
    uint16_t * dst = malloc((size_t) dst_w * dst_h * sizeof(uint16_t));
    if (!dst) return NULL;

    if (src_w == dst_w && src_h == dst_h) {
        for (int y = 0; y < dst_h; y++) {
            const uint8_t * p = src + (size_t) y * dst_w * 3;
            uint16_t * row = dst + (size_t) y * dst_w;
            for (int x = 0; x < dst_w; x++, p += 3) row[x] = rgb888_to_565_spatial_dithered(p[0], p[1], p[2], x, y);
        }
        return dst;
    }

    float scale_w = (float) dst_w / (float) src_w;
    float scale_h = (float) dst_h / (float) src_h;
    float scale = scale_w > scale_h ? scale_w : scale_h;
    bool upscaling = scale > 1.0f;

    float scaled_w = src_w * scale;
    float scaled_h = src_h * scale;
    float crop_x = (scaled_w - dst_w) / 2.0f;
    float crop_y = (scaled_h - dst_h) / 2.0f;

    if (!upscaling) {
        if (!box_downscale(src, false, src_w, src_h, dst, dst_w, dst_h, scale, crop_x, crop_y)) {
            free(dst);
            return NULL;
        }
        return dst;
    }

    for (int dy = 0; dy < dst_h; dy++) {
        uint16_t * dst_row = dst + (size_t) dy * dst_w;
        const uint8_t * row = src + (size_t) nearest_index(((dy + 0.5f) + crop_y) / scale - 0.5f, src_h) * src_w * 3;
        for (int dx = 0; dx < dst_w; dx++) {
            const uint8_t * p = row + (size_t) nearest_index(((dx + 0.5f) + crop_x) / scale - 0.5f, src_w) * 3;
            dst_row[dx] = rgb888_to_565_spatial_dithered(p[0], p[1], p[2], dx, dy);
        }
    }
    return dst;
}

uint16_t * cover_resize_rgb565(const uint16_t * src, int src_w, int src_h, int dst_w, int dst_h) {
    if (!src || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return NULL;

    /* Same-size must copy: the downscale path would filter at scale=1.0 only
     * when the crop is non-zero, and the copy is far cheaper. R1's
     * player-cache and on-screen cover are both 480x480, so this is the hot
     * path there. */
    if (src_w == dst_w && src_h == dst_h) {
        size_t bytes = (size_t) dst_w * (size_t) dst_h * sizeof(uint16_t);
        uint16_t * dst = malloc(bytes);
        if (!dst) return NULL;
        memcpy(dst, src, bytes);
        return dst;
    }

    uint16_t * dst = malloc((size_t) dst_w * dst_h * sizeof(uint16_t));
    if (!dst) return NULL;

    float scale_w = (float) dst_w / (float) src_w;
    float scale_h = (float) dst_h / (float) src_h;
    float scale = scale_w > scale_h ? scale_w : scale_h;
    bool upscaling = scale > 1.0f;

    float scaled_w = src_w * scale;
    float scaled_h = src_h * scale;
    float crop_x = (scaled_w - dst_w) / 2.0f;
    float crop_y = (scaled_h - dst_h) / 2.0f;

    if (!upscaling) {
        if (!box_downscale(src, true, src_w, src_h, dst, dst_w, dst_h, scale, crop_x, crop_y)) {
            free(dst);
            return NULL;
        }
        return dst;
    }

    for (int dy = 0; dy < dst_h; dy++) {
        uint16_t * dst_row = dst + (size_t) dy * dst_w;
        const uint16_t * row = src + (size_t) nearest_index(((dy + 0.5f) + crop_y) / scale - 0.5f, src_h) * src_w;
        for (int dx = 0; dx < dst_w; dx++) {
            dst_row[dx] = row[nearest_index(((dx + 0.5f) + crop_x) / scale - 0.5f, src_w)];
        }
    }
    return dst;
}

static int32_t le32s(const uint8_t * p) {
    return (int32_t) library_read_u32le(p);
}

static bool inspect_bmp(const uint8_t * data, uint32_t size, int * out_w, int * out_h) {
    if (size < 54 || data[0] != 'B' || data[1] != 'M') return false;
    int width = le32s(data + 18);
    int height_raw = le32s(data + 22);
    if (width <= 0 || height_raw == INT32_MIN) return false;
    int height = height_raw < 0 ? -height_raw : height_raw;
    if (height <= 0) return false;
    *out_w = width;
    *out_h = height;
    return true;
}

/* albumart_store_rgb565 writes this bottom-up BGR24 layout (no unique magic).
 * Filter its bytes directly, with the same cumulative 8-bit area weights as
 * box_downscale. Only the output image is allocated. */
static bool cache_bmp_layout(const uint8_t * d, uint32_t size, int n, int w, int h) {
    size_t stride = ((size_t) n * 3 + 3) & ~(size_t) 3;
    return n > w && w == h && le32s(d + 22) == n &&
        library_read_u32le(d + 2) == size && library_read_u32le(d + 10) == 54 &&
        library_read_u32le(d + 14) == 40 && library_read_u32le(d + 26) == 0x180001 &&
        library_read_u32le(d + 30) == 0 && size == 54 + stride * n &&
        library_read_u32le(d + 34) == 0 && library_read_u32le(d + 38) == 0 &&
        library_read_u32le(d + 42) == 0 && library_read_u32le(d + 46) == 0 &&
        library_read_u32le(d + 50) == 0;
}

static cover_decode_result_t cache_bmp_downscale(const uint8_t * data, int n, int w,
        artwork_priority_t prio, artwork_cancel_fn cancel, void * user, uint16_t ** out) {
    int span = n / w + 2;
    uint16_t weights[w][span];
    for (int d = 0; d < w; d++) {
        int a = d * n, b = a + n, first = a / w, prev = 0;
        for (int i = 0; i < span; i++) {
            int edge = (first + i + 1) * w;
            int cum = edge >= b ? 256 : ((edge - a) * 256 + n / 2) / n;
            weights[d][i] = cum - prev;
            prev = cum;
        }
    }
    uint16_t * dst = malloc((size_t) w * w * 2);
    if (!dst) return COVER_DECODE_FAIL_ALLOC;
    size_t stride = ((size_t) n * 3 + 3) & ~(size_t) 3;
    for (int y = 0; y < w; y++) {
        if (artwork_coordinator_should_yield(prio, cancel, user)) {
            free(dst);
            return COVER_DECODE_FAIL_CANCELLED;
        }
        int sy = y * n / w, ny = ((y + 1) * n + w - 1) / w - sy;
        for (int x = 0; x < w; x++) {
            int sx = x * n / w, nx = ((x + 1) * n + w - 1) / w - sx;
            uint32_t r = 0, g = 0, b = 0;
            for (int j = 0; j < ny; j++) {
                const uint8_t * p = data + 54 + (n - 1 - sy - j) * stride + sx * 3;
                for (int i = 0; i < nx; i++, p += 3) {
                    uint32_t weight = weights[y][j] * weights[x][i];
                    b += p[0] * weight; g += p[1] * weight; r += p[2] * weight;
                }
            }
            dst[y * w + x] = rgb888_to_565_spatial_dithered((int) ((r + 32768) >> 16), (int) ((g + 32768) >> 16),
                                                            (int) ((b + 32768) >> 16), x, y);
        }
    }
    *out = dst;
    return COVER_DECODE_OK;
}

static cover_decode_result_t decode_bmp_rgb888(const uint8_t * data, uint32_t size, size_t max_side,
                                               uint8_t ** out_buf, int * out_w, int * out_h) {
    if (size < 54 || data[0] != 'B' || data[1] != 'M') return COVER_DECODE_FAIL_UNSUPPORTED;
    uint32_t off = library_read_u32le(data + 10);
    uint32_t dib = library_read_u32le(data + 14);
    /* uint64_t, not uint32_t: "14 + dib" wraps for dib near UINT32_MAX
     * (e.g. dib=0xFFFFFFFF wraps to 13), which would falsely satisfy
     * "off < 14+dib" for a small, otherwise-plausible off and defeat this
     * check's actual intent (pixel data must start after a validly-sized
     * DIB header). Not reachable as a real out-of-bounds read today (off
     * itself is still bounds-checked below against the real pixel-data
     * extent, and dib is never used for anything else), but the check
     * should mean what it says. */
    if (dib < 40 || (uint64_t) off < 14ULL + (uint64_t) dib || off >= size) return COVER_DECODE_FAIL_UNSUPPORTED;
    int width = le32s(data + 18);
    int height_raw = le32s(data + 22);
    if (height_raw == INT32_MIN) return COVER_DECODE_FAIL_UNSUPPORTED;
    bool top_down = height_raw < 0;
    int height = top_down ? -height_raw : height_raw;
    uint16_t planes = library_read_u16le(data + 26);
    uint16_t bits = library_read_u16le(data + 28);
    uint32_t compression = library_read_u32le(data + 30);
    if (width <= 0 || height <= 0 || planes != 1 || compression != 0) return COVER_DECODE_FAIL_UNSUPPORTED;
    if (bits != 24 && bits != 32) return COVER_DECODE_FAIL_UNSUPPORTED;
    size_t need;
    if (!rgb888_size_ok((size_t) width, (size_t) height, max_side, &need)) return COVER_DECODE_FAIL_OVERSIZED;
    int bpp = bits / 8;
    size_t row_bytes = (size_t) width * (size_t) bpp;
    size_t stride = (row_bytes + 3U) & ~(size_t) 3U;
    if ((uint64_t) off + (uint64_t) stride * (uint64_t) height > size) return COVER_DECODE_FAIL_UNSUPPORTED;
    uint8_t * buf = malloc(need);
    if (!buf) return COVER_DECODE_FAIL_ALLOC;
    for (int y = 0; y < height; y++) {
        int src_y = top_down ? y : (height - 1 - y);
        const uint8_t * src = data + off + (size_t) src_y * (size_t) stride;
        uint8_t * dst = buf + (size_t) y * (size_t) width * 3;
        for (int x = 0; x < width; x++) {
            dst[x * 3 + 0] = src[x * bpp + 2];
            dst[x * 3 + 1] = src[x * bpp + 1];
            dst[x * 3 + 2] = src[x * bpp + 0];
        }
    }
    *out_buf = buf;
    *out_w = width;
    *out_h = height;
    return COVER_DECODE_OK;
}

/* Ceiling-based equivalent of jpeg_scale_for_target()'s scaled dims for the
 * SAME chosen scale factor -- libjpeg's own jpeg_core_output_dimensions()
 * (jpeg/jdinput.c) rounds UP via jdiv_round_up(), not down like tjpgd's
 * floor(native/2^n) (see jpeg_scale_for_target()'s own doc comment). Used
 * only for the two libjpeg-routed formats (JPEG_PROGRESSIVE,
 * JPEG_LIBJPEG_BASELINE) so their admission estimate/dimension cap matches
 * what libjpeg will actually produce, rather than tjpgd's rounding. */
static void jpeg_libjpeg_scaled_dims(int native_w, int native_h, int target_w, int target_h,
                                     int * out_w, int * out_h) {
    uint8_t n = jpeg_scale_for_target(native_w, native_h, target_w, target_h);
    int denom = 1 << n;
    *out_w = (native_w + denom - 1) / denom;
    *out_h = (native_h + denom - 1) / denom;
}


/* Standard CRC-32/ISO-HDLC (the same algorithm PNG, zlib, and gzip all use),
 * computed bit-by-bit rather than via a lookup table -- this only ever runs
 * once per chunk on cover-art-sized files, not in a per-pixel hot loop, so
 * the table's flash footprint isn't worth trading for speed here. */
static uint32_t png_crc32(const uint8_t * buf, size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int k = 0; k < 8; k++) {
            crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320U : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFU;
}

/* Verifies a chunk's trailing 4-byte CRC-32, computed (per PNG spec) over
 * its 4-byte type field plus its chunk_len-byte payload -- NOT including
 * the preceding 4-byte length field. Caller must have already established
 * that scan_pos+12+chunk_len <= size (the same bound every chunk in
 * decode_png_streaming()'s parse loop is already checked against). */
static bool png_chunk_crc_ok(const uint8_t * data, uint32_t scan_pos, uint32_t chunk_len) {
    uint32_t computed = png_crc32(data + scan_pos + 4, 4 + (size_t) chunk_len);
    uint32_t stored = ((uint32_t) data[scan_pos + 8 + chunk_len] << 24) |
                      ((uint32_t) data[scan_pos + 9 + chunk_len] << 16) |
                      ((uint32_t) data[scan_pos + 10 + chunk_len] << 8) |
                      data[scan_pos + 11 + chunk_len];
    return computed == stored;
}

static inline uint8_t paeth_predictor(int a, int b, int c) {
    int p = a + b - c;
    int pa = abs(p - a);
    int pb = abs(p - b);
    int pc = abs(p - c);
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

/* PNG layouts the streaming decoder handles: non-interlaced gray, gray+alpha,
 * RGB and RGBA at 8 or 16 bits, and 8-bit palette. Anything else (interlaced,
 * 1/2/4-bit) only opens within the regular decoder's size cap. Used by both
 * the router and the decoder so they cannot disagree. */
static bool png_streamable(unsigned bit_depth, unsigned color_type, unsigned interlace) {
    if (interlace != 0) return false;
    if (color_type == 3) return bit_depth == 8;
    return (color_type == 0 || color_type == 2 || color_type == 4 || color_type == 6) &&
           (bit_depth == 8 || bit_depth == 16);
}

static void png_stream_pixel_rgb(const uint8_t * pixel, uint8_t color_type, uint32_t channels,
                                 uint32_t bytes_per_channel, const uint8_t * palette,
                                 uint32_t * r, uint32_t * g, uint32_t * b) {
    if (color_type == 3) {
        const uint8_t * rgb = palette + (size_t) pixel[0] * 3U;
        *r = rgb[0]; *g = rgb[1]; *b = rgb[2];
    } else if (channels <= 2) {
        *r = *g = *b = pixel[0];
    } else {
        *r = pixel[0];
        *g = pixel[bytes_per_channel];
        *b = pixel[2 * bytes_per_channel];
    }
}

/* Streaming decoder for large (up to MAX_PNG_STREAMING_NATIVE_SIDE) PNGs of a
 * png_streamable() layout -- the one case regular
 * PNG decode (decode_png_rgb888(), lodepng) can't handle within a bounded
 * memory budget, since lodepng always materializes the full native-size
 * image before any scaling. Mirrors decode_jpeg_rgb888()'s own contract
 * exactly (same signature shape, same "decode at the largest 1/2^n that
 * still covers target_w x target_h, output that scaled RGB888 buffer"
 * behavior) so the shared resize_cover_fit() call in
 * cover_decode_to_rgb565_ex() does the final scale-to-target/crop for both
 * decoders identically -- this function does not do any target-shaped
 * cropping of its own. */

static cover_decode_result_t decode_png_streaming(const uint8_t * data, uint32_t size, size_t max_side,
                                                   int target_w, int target_h,
                                                   artwork_cancel_fn cancel_cb, void * user_data,
                                                   uint8_t ** out_buf, int * out_w, int * out_h) {
    if (size < 8 + 25) return COVER_DECODE_FAIL_UNSUPPORTED;
    if (memcmp(data, "\x89PNG\r\n\x1a\n", 8) != 0) return COVER_DECODE_FAIL_UNSUPPORTED;

    int native_w = 0, native_h = 0;
    uint8_t bit_depth = 0, color_type = 0, compression_method = 0, filter_method = 0, interlace_method = 0;
    uint64_t total_idat_size = 0;
    bool found_ihdr = false, found_iend = false;
    /* Palette as RGB triplets; entries a short PLTE does not cover stay black. */
    uint8_t palette[256 * 3] = { 0 };
    bool found_plte = false;

    /* Parse chunks. Every bound check below is subtraction-based against the
     * bytes actually remaining in `data` (never an addition on
     * attacker-controlled chunk_len) -- see jpeg_probe()'s own comment for
     * why an addition-based check is unsafe: it can wrap a uint32_t near
     * UINT32_MAX and silently pass when it shouldn't. Because every accepted
     * chunk_len is bounded this way and scan_pos only ever advances within
     * `size`, total_idat_size (the sum of disjoint IDAT chunk_lens, each
     * part of this same size-byte buffer) can never itself overflow either.
     *
     * IHDR is required to be the very first chunk (PNG's own requirement)
     * and only the first: a second chunk later in the stream that also
     * claims to be "IHDR" is rejected outright rather than silently
     * overwriting the dimensions already used for the routing/admission
     * decision upstream (inspect_png()'s lodepng_inspect() only ever reads
     * the first chunk) -- otherwise a crafted file could pass admission at
     * one small, legal size and then decode as though it were a different,
     * unchecked (and unbounded) size. */
    uint32_t scan_pos = 8;
    while (size - scan_pos >= 8) {
        uint32_t chunk_len = ((uint32_t) data[scan_pos] << 24) | ((uint32_t) data[scan_pos + 1] << 16) |
                             ((uint32_t) data[scan_pos + 2] << 8) | data[scan_pos + 3];
        uint32_t remaining = size - scan_pos - 8;
        if (remaining < 4 || chunk_len > remaining - 4) return COVER_DECODE_FAIL_UNSUPPORTED;
        const uint8_t * type = data + scan_pos + 4;

        if (memcmp(type, "IHDR", 4) == 0) {
            if (scan_pos != 8 || found_ihdr || chunk_len < 13) return COVER_DECODE_FAIL_UNSUPPORTED;
            if (!png_chunk_crc_ok(data, scan_pos, chunk_len)) return COVER_DECODE_FAIL_UNSUPPORTED;
            native_w = (int) (((uint32_t) data[scan_pos + 8] << 24) | ((uint32_t) data[scan_pos + 9] << 16) |
                              ((uint32_t) data[scan_pos + 10] << 8) | data[scan_pos + 11]);
            native_h = (int) (((uint32_t) data[scan_pos + 12] << 24) | ((uint32_t) data[scan_pos + 13] << 16) |
                              ((uint32_t) data[scan_pos + 14] << 8) | data[scan_pos + 15]);
            bit_depth = data[scan_pos + 16];
            color_type = data[scan_pos + 17];
            compression_method = data[scan_pos + 18];
            filter_method = data[scan_pos + 19];
            interlace_method = data[scan_pos + 20];
            found_ihdr = true;
        } else if (memcmp(type, "IDAT", 4) == 0) {
            if (!found_ihdr) return COVER_DECODE_FAIL_UNSUPPORTED;
            if (!png_chunk_crc_ok(data, scan_pos, chunk_len)) return COVER_DECODE_FAIL_UNSUPPORTED;
            total_idat_size += chunk_len;
        } else if (memcmp(type, "PLTE", 4) == 0) {
            if (found_plte || chunk_len == 0 || chunk_len > sizeof(palette) || chunk_len % 3 != 0) return COVER_DECODE_FAIL_UNSUPPORTED;
            if (!png_chunk_crc_ok(data, scan_pos, chunk_len)) return COVER_DECODE_FAIL_UNSUPPORTED;
            memcpy(palette, data + scan_pos + 8, chunk_len);
            found_plte = true;
        } else if (memcmp(type, "IEND", 4) == 0) {
            if (!png_chunk_crc_ok(data, scan_pos, chunk_len)) return COVER_DECODE_FAIL_UNSUPPORTED;
            found_iend = true;
            break;
        }
        scan_pos += 12 + chunk_len;
    }

    /* Requiring IEND (not just "ran out of chunks to scan") rejects a file
     * that happens to decompress enough IDAT bytes to fill every row but
     * was truncated before ever reaching its real end -- CRC-checking IHDR/
     * IDAT/IEND individually (above) catches a corrupted-but-still-valid-
     * looking chunk; this catches the file being cut off between chunks
     * instead of within one. */
    if (!found_ihdr || !found_iend || total_idat_size == 0) return COVER_DECODE_FAIL_UNSUPPORTED;
    /* PNG spec: compression method and filter method are both always 0 --
     * any other value isn't a real PNG, so reject at header parse rather
     * than relying on the zlib/filter-byte handling below to eventually
     * fail on it. */
    if (compression_method != 0 || filter_method != 0) return COVER_DECODE_FAIL_UNSUPPORTED;
    if (!png_streamable(bit_depth, color_type, interlace_method) || (color_type == 3 && !found_plte))
        return COVER_DECODE_FAIL_UNSUPPORTED;
    if (native_w <= 0 || native_h <= 0 ||
        native_w > MAX_PNG_STREAMING_NATIVE_SIDE || native_h > MAX_PNG_STREAMING_NATIVE_SIDE)
        return COVER_DECODE_FAIL_UNSUPPORTED;

    uint8_t scale = jpeg_scale_for_target(native_w, native_h, target_w, target_h);
    int scaled_w = native_w >> scale;
    int scaled_h = native_h >> scale;
    if (scaled_w < 1) scaled_w = 1;
    if (scaled_h < 1) scaled_h = 1;

    size_t scaled_bytes = 0;
    if (!rgb888_size_ok((size_t) scaled_w, (size_t) scaled_h, max_side, &scaled_bytes))
        return COVER_DECODE_FAIL_OVERSIZED;

    uint8_t * idat_buf = malloc(total_idat_size);
    if (!idat_buf) return COVER_DECODE_FAIL_ALLOC;

    uint64_t idat_pos = 0;
    scan_pos = 8;
    while (size - scan_pos >= 8) {
        uint32_t chunk_len = ((uint32_t) data[scan_pos] << 24) | ((uint32_t) data[scan_pos + 1] << 16) |
                             ((uint32_t) data[scan_pos + 2] << 8) | data[scan_pos + 3];
        const uint8_t * type = data + scan_pos + 4;
        if (memcmp(type, "IDAT", 4) == 0) {
            memcpy(idat_buf + idat_pos, data + scan_pos + 8, chunk_len);
            idat_pos += chunk_len;
        } else if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
        scan_pos += 12 + chunk_len;
    }

    uint8_t * rgb888_buf = malloc(scaled_bytes);
    uint8_t * dict_buf = malloc(TINFL_LZ_DICT_SIZE);
    /* bytes_per_channel is 1 for 8-bit, 2 for 16-bit (PNG samples are always
     * a whole number of bytes at these depths). bpp_bytes -- PNG's own
     * "bytes per complete pixel" used by the Sub/Paeth filter math below to
     * find each byte's left neighbor -- scales with it the same way the
     * admission estimate already does via png_native_bpp/8
     * (artwork_coordinator.c), so no changes are needed there. */
    uint32_t bytes_per_channel = bit_depth / 8;
    uint32_t channels = (color_type == 6) ? 4U : (color_type == 2) ? 3U : (color_type == 4) ? 2U : 1U;
    uint32_t bpp_bytes = channels * bytes_per_channel;
    uint32_t row_bytes = (uint32_t) native_w * bpp_bytes + 1;
    uint8_t * row_curr = malloc(row_bytes);
    uint8_t * row_prev = calloc(1, row_bytes);
    uint32_t * accum_r = calloc((size_t) scaled_w, sizeof(uint32_t));
    uint32_t * accum_g = calloc((size_t) scaled_w, sizeof(uint32_t));
    uint32_t * accum_b = calloc((size_t) scaled_w, sizeof(uint32_t));

    if (!rgb888_buf || !dict_buf || !row_curr || !row_prev || !accum_r || !accum_g || !accum_b) {
        free(idat_buf); free(rgb888_buf); free(dict_buf); free(row_curr); free(row_prev);
        free(accum_r); free(accum_g); free(accum_b);
        return COVER_DECODE_FAIL_ALLOC;
    }

    tinfl_decompressor decomp;
    tinfl_init(&decomp);

    uint64_t in_pos = 0;
    size_t dict_ofs = 0;
    uint32_t current_y = 0;
    uint32_t row_filled = 0;
    uint32_t block_size = 1U << scale;
    uint32_t rows_in_bucket = 0;
    int dst_y_bucket = 0;

    cover_decode_result_t result = COVER_DECODE_OK;
    int status = TINFL_STATUS_NEEDS_MORE_INPUT;

    while (current_y < (uint32_t) native_h) {
        /* Unlike every other decoder in this file (tjpgd, the libjpeg
         * fallback, lodepng), this one can be asked to process up to
         * MAX_PNG_STREAMING_NATIVE_SIDE (8192) pixels on a side -- real CPU
         * time on this device's class of hardware, not the near-instant
         * decode a <=1200px cap always was. Checking cancellation only
         * before/after the whole decode (cover_decode_to_rgb565_ex()'s own
         * artwork_coordinator_should_yield() calls) would let a cancelled
         * request keep holding the coordinator's decode slot for that
         * entire duration; checking once per outer-loop iteration here
         * (naturally bounded by how much of the 32KB tinfl window each
         * pass drains, so this can't fire excessively often) bails out
         * promptly instead. */
        if (cancel_cb && cancel_cb(user_data)) {
            result = COVER_DECODE_FAIL_CANCELLED;
            break;
        }

        size_t in_bytes = (size_t) (total_idat_size - in_pos);
        size_t out_bytes = TINFL_LZ_DICT_SIZE - dict_ofs;

        /* The whole IDAT stream is concatenated into idat_buf up front, so
         * every call passes the true remaining tail as `in_bytes` and never
         * sets TINFL_FLAG_HAS_MORE_INPUT -- tinfl is correctly told "this is
         * all the input there ever will be" on every call. */
        status = tinfl_decompress(&decomp, idat_buf + in_pos, &in_bytes, dict_buf, dict_buf + dict_ofs,
                                  &out_bytes, TINFL_FLAG_PARSE_ZLIB_HEADER);
        if (status < 0) { result = COVER_DECODE_FAIL_UNSUPPORTED; break; }
        if (in_bytes == 0 && out_bytes == 0 && status != TINFL_STATUS_DONE) {
            /* No forward progress and not finished -- without
             * TINFL_FLAG_HAS_MORE_INPUT tinfl should itself already fail
             * with TINFL_STATUS_FAILED_CANNOT_MAKE_PROGRESS in this
             * situation, but this guard makes that explicit rather than
             * relying on it, closing off any chance of an infinite loop on
             * truncated/corrupt input while artwork_coordinator's decode
             * slot is held. */
            result = COVER_DECODE_FAIL_UNSUPPORTED;
            break;
        }
        in_pos += in_bytes;

        size_t processed = 0;
        while (processed < out_bytes) {
            size_t to_copy = row_bytes - row_filled;
            if (to_copy > out_bytes - processed) to_copy = out_bytes - processed;

            memcpy(row_curr + row_filled, dict_buf + dict_ofs + processed, to_copy);
            row_filled += to_copy;
            processed += to_copy;

            if (row_filled == row_bytes) {
                uint8_t filter = row_curr[0];
                for (uint32_t x = 1; x < row_bytes; x++) {
                    uint8_t a = (x > bpp_bytes) ? row_curr[x - bpp_bytes] : 0;
                    uint8_t b = row_prev[x];
                    uint8_t c = (x > bpp_bytes) ? row_prev[x - bpp_bytes] : 0;

                    if (filter == 1) row_curr[x] = (uint8_t) (row_curr[x] + a);
                    else if (filter == 2) row_curr[x] = (uint8_t) (row_curr[x] + b);
                    else if (filter == 3) row_curr[x] = (uint8_t) (row_curr[x] + (a + b) / 2);
                    else if (filter == 4) row_curr[x] = (uint8_t) (row_curr[x] + paeth_predictor(a, b, c));
                    else if (filter != 0) { result = COVER_DECODE_FAIL_UNSUPPORTED; break; }
                }
                if (result != COVER_DECODE_OK) break;

                /* Horizontal box-downsample of this one native row into the
                 * scaled_w-wide column accumulators. dst_x is clamped to
                 * scaled_w-1 for the trailing columns left over when
                 * native_w isn't a multiple of block_size (floor-scale
                 * semantics -- see jpeg_scale_for_target()'s doc comment --
                 * fold the remainder into the final column rather than
                 * indexing one past accum_r/g/b, which is otherwise the
                 * common case: dst_x = (native_w-1)>>scale equals scaled_w,
                 * not scaled_w-1, whenever native_w isn't block_size-
                 * aligned). */
                for (int sx = 0; sx < native_w; sx++) {
                    int dst_x = sx >> scale;
                    if (dst_x >= scaled_w) dst_x = scaled_w - 1;
                    /* Each channel is bytes_per_channel wide, big-endian
                     * (PNG spec) -- taking only the first (most-significant)
                     * byte of a 16-bit sample is the standard 16-to-8-bit
                     * truncation, matching what the non-streaming PNG path
                     * (decode_png_rgb888(), via lodepng_decode() into an
                     * explicit 8-bit LCT_RGB target) already does for a
                     * small 16-bit PNG. This pipeline only ever needs an
                     * 8-bit RGB888/RGB565 result, so the low byte of each
                     * sample carries no information this decoder uses. */
                    uint32_t base = 1 + (uint32_t) sx * bpp_bytes;
                    uint32_t r, g, b;
                    png_stream_pixel_rgb(row_curr + base, color_type, channels, bytes_per_channel,
                                         palette, &r, &g, &b);
                    accum_r[dst_x] += r;
                    accum_g[dst_x] += g;
                    accum_b[dst_x] += b;
                }
                rows_in_bucket++;

                /* Vertical flush: every output row except the last is
                 * exactly block_size native rows; the last output row
                 * (dst_y_bucket == scaled_h-1) instead absorbs whatever
                 * remains up to native_h-1, however many rows that is --
                 * it is only ever flushed by the current_y==native_h-1
                 * condition below, never by the rows_in_bucket==block_size
                 * one, so a non-block_size-aligned native_h can't cause an
                 * early partial flush of that bucket (dividing by
                 * block_size while only block_size, not block_size+
                 * remainder, rows had actually been accumulated). */
                bool at_last_row = (current_y == (uint32_t) native_h - 1);
                bool flush_now = at_last_row ||
                                 (rows_in_bucket == block_size && dst_y_bucket < scaled_h - 1);
                if (flush_now) {
                    uint32_t rows_in_block = rows_in_bucket;
                    uint8_t * out_row = rgb888_buf + (size_t) dst_y_bucket * (size_t) scaled_w * 3U;
                    for (int dx = 0; dx < scaled_w; dx++) {
                        uint32_t cols_in_block = (dx == scaled_w - 1)
                            ? ((uint32_t) native_w - ((uint32_t) dx << scale))
                            : block_size;
                        uint32_t total_px = rows_in_block * cols_in_block;
                        if (total_px == 0) total_px = 1;
                        out_row[dx * 3 + 0] = (uint8_t) (accum_r[dx] / total_px);
                        out_row[dx * 3 + 1] = (uint8_t) (accum_g[dx] / total_px);
                        out_row[dx * 3 + 2] = (uint8_t) (accum_b[dx] / total_px);
                        accum_r[dx] = 0; accum_g[dx] = 0; accum_b[dx] = 0;
                    }
                    dst_y_bucket++;
                    rows_in_bucket = 0;
                }

                uint8_t * temp = row_prev;
                row_prev = row_curr;
                row_curr = temp;
                row_filled = 0;
                current_y++;
                if (current_y == (uint32_t) native_h) {
                    /* The drain loop below only ever sees output from
                     * SUBSEQUENT tinfl_decompress() calls (it only runs
                     * once this outer loop has exited) -- any leftover
                     * decompressed bytes already sitting in this same call's
                     * out_bytes, past what the last row consumed, would
                     * otherwise never be checked. A well-formed IDAT
                     * decompresses to exactly row_bytes*native_h bytes, so
                     * leftover here means the same "unaccounted-for extra
                     * scanline data" the drain loop's own out_bytes != 0
                     * check exists to reject. */
                    if (processed < out_bytes) result = COVER_DECODE_FAIL_UNSUPPORTED;
                    break;
                }
            }
        }

        if (result != COVER_DECODE_OK || current_y == (uint32_t) native_h) break;

        /* tinfl's own contract (miniz_tinfl.h): once it returns DONE, every
         * subsequent call -- regardless of input -- just returns DONE again
         * with zero output. Without this check, a syntactically valid but
         * short zlib stream (fewer than native_h rows' worth of scanline
         * bytes, followed by a valid end-of-stream/Adler-32) would leave
         * current_y stuck below native_h forever: the zero-progress guard
         * above never fires (status IS DONE, not negative or stalled), so
         * the outer while (current_y < native_h) loop would spin
         * indefinitely while artwork_coordinator's decode slot is held. */
        if (status == TINFL_STATUS_DONE) {
            result = COVER_DECODE_FAIL_UNSUPPORTED;
            break;
        }

        dict_ofs += out_bytes;
        if (dict_ofs == TINFL_LZ_DICT_SIZE) dict_ofs = 0;
    }

    /* Every scaled_h output row can be produced without the zlib stream
     * ever actually finishing -- a stream truncated right after the last
     * needed byte, or with a corrupt/missing trailing Adler-32, would
     * otherwise decode every pixel correctly and still be silently
     * accepted. Keep draining until tinfl itself reports DONE (verifying
     * the checksum) or fails, exactly the same "don't trust a decode that
     * merely produced enough bytes" policy as decode_jpeg_libjpeg_rgb888()'s
     * own num_warnings check. A well-formed PNG's IDAT decompresses to
     * exactly row_bytes*native_h bytes and no more -- any further output
     * bytes here mean the stream is carrying extra, unaccounted-for
     * scanline data, which is rejected rather than silently discarded. */
    while (result == COVER_DECODE_OK && status != TINFL_STATUS_DONE) {
        if (in_pos >= total_idat_size) { result = COVER_DECODE_FAIL_UNSUPPORTED; break; }
        size_t in_bytes = (size_t) (total_idat_size - in_pos);
        size_t out_bytes = TINFL_LZ_DICT_SIZE - dict_ofs;
        status = tinfl_decompress(&decomp, idat_buf + in_pos, &in_bytes, dict_buf, dict_buf + dict_ofs,
                                  &out_bytes, TINFL_FLAG_PARSE_ZLIB_HEADER);
        in_pos += in_bytes;
        dict_ofs += out_bytes;
        if (dict_ofs == TINFL_LZ_DICT_SIZE) dict_ofs = 0;
        if (status < 0) { result = COVER_DECODE_FAIL_UNSUPPORTED; break; }
        if (out_bytes != 0) { result = COVER_DECODE_FAIL_UNSUPPORTED; break; }
        if (in_bytes == 0 && out_bytes == 0 && status != TINFL_STATUS_DONE) {
            result = COVER_DECODE_FAIL_UNSUPPORTED;
            break;
        }
    }

    free(accum_r); free(accum_g); free(accum_b);
    free(dict_buf); free(row_curr); free(row_prev); free(idat_buf);

    if (result == COVER_DECODE_OK) {
        *out_buf = rgb888_buf;
        *out_w = scaled_w;
        *out_h = scaled_h;
    } else {
        free(rgb888_buf);
    }
    return result;
}


static cover_decode_result_t cover_decode_acquire_result(artwork_acquire_result_t result) {
    if (result == ARTWORK_ACQUIRE_OK) return COVER_DECODE_OK;
    if (result == ARTWORK_ACQUIRE_LOW_MEM) return COVER_DECODE_FAIL_LOW_MEMORY;
    if (result == ARTWORK_ACQUIRE_CANCELLED || result == ARTWORK_ACQUIRE_SUSPENDED)
        return COVER_DECODE_FAIL_CANCELLED;
    return COVER_DECODE_FAIL_BUSY;
}

cover_decode_result_t cover_decode_to_rgb565_ex(const uint8_t * data, uint32_t size,
                                               int target_w, int target_h,
                                               artwork_priority_t prio,
                                               artwork_cancel_fn cancel_cb, void * user_data,
                                               uint16_t ** out_pixels) {
    if (!out_pixels) return COVER_DECODE_FAIL_UNSUPPORTED;
    *out_pixels = NULL;
    if (!data || size < 8 || target_w <= 0 || target_h <= 0) return COVER_DECODE_FAIL_UNSUPPORTED;
    if (cancel_cb && cancel_cb(user_data)) return COVER_DECODE_FAIL_CANCELLED;

    size_t max_side = (target_w <= ALBUMART_THUMBNAIL_SIZE && target_h <= ALBUMART_THUMBNAIL_SIZE) ? MAX_THUMBNAIL_COVER_SIDE : MAX_PLAYER_COVER_SIDE;

    /* 1. Inspect dimensions before allocating any native buffer */
    int native_w = 0, native_h = 0;
    artwork_format_t fmt = ARTWORK_FORMAT_UNKNOWN;
    uint64_t progressive_coeff_bytes = 0;
    uint32_t png_native_bpp = 0;
    unsigned png_color_type = 0, png_bit_depth = 0, png_interlace = 0;

    if (data[0] == 0xFF && data[1] == 0xD8) {
        /* jpeg_probe()'s own SOF parse supplies native_w/native_h for every
         * branch below -- none of them re-parse via a second jd_prepare()
         * call. Doing that for the "ordinary baseline" case used to be how
         * this dispatched (a since-removed inspect_jpeg() helper), but that
         * meant a file whose ordinary-looking SOF0 still trips up tjpgd's
         * own jd_prepare() (fat Huffman tables, unusual SOS selectors,
         * sequential-multiscan, ...) would hit that failure HERE and return
         * permanently-unsupported before ever reaching decode_jpeg_rgb888()
         * below, let alone that function's own libjpeg fallback -- silently
         * defeating the fallback for exactly the files it exists for. */
        jpeg_probe_t probe;
        if (!jpeg_probe(data, size, &probe) || !probe.supported) return COVER_DECODE_FAIL_UNSUPPORTED;
        if (probe.is_progressive) {
            fmt = ARTWORK_FORMAT_JPEG_PROGRESSIVE;
        } else if (probe.tjpgd_incompatible) {
            /* Baseline JPEG, but a chroma-subsampling combination tjpgd's
             * own minimal SOF0 whitelist rejects (e.g. vertical-only/4:4:0
             * subsampling -- valid JPEG, just rare). Routed straight to the
             * libjpeg fallback; tjpgd would fail this for the same reason
             * this whole case exists, so there's no point trying it first. */
            fmt = ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE;
        } else {
            /* Ordinary baseline: try tjpgd first, below, via
             * decode_jpeg_rgb888() -- if THAT fails, the ARTWORK_FORMAT_JPEG
             * branch further down retries through libjpeg using these same
             * native dimensions and coefficient estimate. */
            fmt = ARTWORK_FORMAT_JPEG;
        }
        native_w = probe.native_w;
        native_h = probe.native_h;
        progressive_coeff_bytes = probe.coeff_bytes;
    } else if (data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
        fmt = ARTWORK_FORMAT_PNG;
        if (!inspect_png(data, size, &native_w, &native_h, &png_native_bpp, &png_color_type, &png_bit_depth, &png_interlace)) return COVER_DECODE_FAIL_UNSUPPORTED;
    } else if (data[0] == 'B' && data[1] == 'M') {
        fmt = ARTWORK_FORMAT_BMP;
        if (!inspect_bmp(data, size, &native_w, &native_h)) return COVER_DECODE_FAIL_UNSUPPORTED;
    } else {
        return COVER_DECODE_FAIL_UNSUPPORTED;
    }

    if (native_w <= 0 || native_h <= 0) return COVER_DECODE_FAIL_UNSUPPORTED;
    if (fmt == ARTWORK_FORMAT_JPEG) {
        if (!jpeg_decode_dims_ok(native_w, native_h, target_w, target_h)) {
            DBG_LOG("cover_decode: JPEG rejected by dimension cap (%dx%d target %dx%d)\n",
                    native_w, native_h, target_w, target_h);
            return COVER_DECODE_FAIL_OVERSIZED;
        }
    } else if (fmt == ARTWORK_FORMAT_JPEG_PROGRESSIVE) {
        /* Coefficients stay at native resolution even when output is scaled.
         * Reject work beyond the device budget permanently, not on every play. */
        if (progressive_coeff_bytes > MAX_JPEG_PROGRESSIVE_COEFF_BYTES)
            return COVER_DECODE_FAIL_OVERSIZED;
        if (native_w > MAX_JPEG_NATIVE_SIDE || native_h > MAX_JPEG_NATIVE_SIDE) {
            DBG_LOG("cover_decode: progressive JPEG rejected by native dimension cap (%dx%d > %d)\n",
                    native_w, native_h, MAX_JPEG_NATIVE_SIDE);
            return COVER_DECODE_FAIL_OVERSIZED;
        }
    } else if (fmt == ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE) {
        /* Single-scan input streams; multiscan costs are billed in admission.
         * Use libjpeg's ceiling-rounded output size. */
        if (progressive_coeff_bytes > MAX_JPEG_PROGRESSIVE_COEFF_BYTES)
            return COVER_DECODE_FAIL_OVERSIZED;
        if (native_w > MAX_JPEG_NATIVE_SIDE || native_h > MAX_JPEG_NATIVE_SIDE) {
            DBG_LOG("cover_decode: libjpeg-baseline JPEG rejected by native dimension cap (%dx%d > %d)\n",
                    native_w, native_h, MAX_JPEG_NATIVE_SIDE);
            return COVER_DECODE_FAIL_OVERSIZED;
        }
        int sw, sh;
        jpeg_libjpeg_scaled_dims(native_w, native_h, target_w, target_h, &sw, &sh);
        if (sw > MAX_DECODED_COVER_SIDE || sh > MAX_DECODED_COVER_SIDE) {
            DBG_LOG("cover_decode: libjpeg-baseline JPEG rejected by post-scale cap (%dx%d > %d)\n",
                    sw, sh, MAX_DECODED_COVER_SIDE);
            return COVER_DECODE_FAIL_OVERSIZED;
        }
    } else {
        if ((size_t) native_w > max_side || (size_t) native_h > max_side) {
            if (fmt == ARTWORK_FORMAT_PNG && png_streamable(png_bit_depth, png_color_type, png_interlace)) {
                if (native_w > MAX_PNG_STREAMING_NATIVE_SIDE || native_h > MAX_PNG_STREAMING_NATIVE_SIDE) {
                    DBG_LOG("cover_decode: streaming PNG rejected by hard native dimension cap (%dx%d > max %d)\n",
                            native_w, native_h, MAX_PNG_STREAMING_NATIVE_SIDE);
                    return COVER_DECODE_FAIL_OVERSIZED;
                }
                fmt = ARTWORK_FORMAT_PNG_STREAMING;
            } else {
                DBG_LOG("cover_decode: image rejected by dimension cap (%dx%d > max %zu)\n",
                        native_w, native_h, max_side);
                return COVER_DECODE_FAIL_OVERSIZED;
            }
        }
    }

    /* 2. Estimate required memory and acquire decode slot from coordinator.
     * JPEG (baseline and progressive alike) bills the post-scale RGB888
     * buffer via est_w/est_h -- progressive's real, dimension-dependent
     * coefficient cost is billed separately via progressive_coeff_bytes,
     * computed from the SOF's true native size, not this post-scale size. */
    int est_w = native_w, est_h = native_h;
    if (fmt == ARTWORK_FORMAT_JPEG) {
        uint8_t scale = jpeg_scale_for_target(native_w, native_h, target_w, target_h);
        est_w = native_w >> scale;
        est_h = native_h >> scale;
    } else if (fmt == ARTWORK_FORMAT_JPEG_PROGRESSIVE || fmt == ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE) {
        jpeg_libjpeg_scaled_dims(native_w, native_h, target_w, target_h, &est_w, &est_h);
    }
    bool cache_scaled = fmt == ARTWORK_FORMAT_BMP && native_w == native_h &&
        cache_bmp_layout(data, size, native_w, target_w, target_h);
    size_t est_bytes = artwork_estimate_decode_bytes(fmt, size, (size_t) est_w, (size_t) est_h,
                                                     (size_t) target_w, (size_t) target_h,
                                                     progressive_coeff_bytes, png_native_bpp);
    if (cache_scaled) est_bytes = size + (size_t) target_w * target_h * 2;
    uint32_t timeout_ms = (prio == ARTWORK_PRIO_PLAYER) ? 1000 : 300;

    artwork_acquire_result_t acq = artwork_coordinator_acquire(prio, est_bytes, timeout_ms,
                                                               cancel_cb, user_data);
    if (acq == ARTWORK_ACQUIRE_LOW_MEM && fmt == ARTWORK_FORMAT_PNG &&
        png_streamable(png_bit_depth, png_color_type, png_interlace) &&
        native_w <= MAX_PNG_STREAMING_NATIVE_SIDE && native_h <= MAX_PNG_STREAMING_NATIVE_SIDE) {
        /* The full decode keeps several native-size buffers; the streaming one
         * needs about the file size plus the scaled output. Retry under that
         * smaller estimate before giving up. */
        fmt = ARTWORK_FORMAT_PNG_STREAMING;
        est_bytes = artwork_estimate_decode_bytes(fmt, size, (size_t) est_w, (size_t) est_h,
                                                  (size_t) target_w, (size_t) target_h,
                                                  progressive_coeff_bytes, png_native_bpp);
        acq = artwork_coordinator_acquire(prio, est_bytes, timeout_ms, cancel_cb, user_data);
    }
    cover_decode_result_t acquire_result = cover_decode_acquire_result(acq);
    if (acquire_result != COVER_DECODE_OK) return acquire_result;

    /* 3. Check for preemption right before starting expensive native decode */
    if (artwork_coordinator_should_yield(prio, cancel_cb, user_data)) {
        artwork_coordinator_release(prio);
        return COVER_DECODE_FAIL_CANCELLED;
    }

    if (cache_scaled) {
        cover_decode_result_t result = cache_bmp_downscale(data, native_w, target_w, prio,
                                                          cancel_cb, user_data, out_pixels);
        artwork_coordinator_release(prio);
        return result;
    }
    uint8_t * native_buf = NULL;
    int decoded_w = 0, decoded_h = 0;
    cover_decode_result_t dec_res = COVER_DECODE_FAIL_UNSUPPORTED;

    if (fmt == ARTWORK_FORMAT_JPEG) {
        dec_res = decode_jpeg_rgb888(data, size, max_side, target_w, target_h,
                                     &native_buf, &decoded_w, &decoded_h);
        if (dec_res == COVER_DECODE_FAIL_UNSUPPORTED) {
            /* tjpgd itself failed on a file jpeg_probe() called "ordinary
             * baseline" (fat Huffman table, unusual SOS selectors, ...) --
             * retry through the libjpeg fallback instead of giving up. The
             * tjpgd-sized admission already held is wrong for this (libjpeg
             * needs a larger, 128KB+coeff_bytes workspace, not tjpgd's flat
             * 32KB) -- release it and re-acquire under the correct estimate
             * before attempting the real (expensive) decode. */
            artwork_coordinator_release(prio);
            if (progressive_coeff_bytes > MAX_JPEG_PROGRESSIVE_COEFF_BYTES)
                return COVER_DECODE_FAIL_OVERSIZED;

            jpeg_libjpeg_scaled_dims(native_w, native_h, target_w, target_h, &est_w, &est_h);
            est_bytes = artwork_estimate_decode_bytes(ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE, size,
                                                      (size_t) est_w, (size_t) est_h,
                                                      (size_t) target_w, (size_t) target_h,
                                                      progressive_coeff_bytes, png_native_bpp);
            acq = artwork_coordinator_acquire(prio, est_bytes, timeout_ms, cancel_cb, user_data);
            acquire_result = cover_decode_acquire_result(acq);
            if (acquire_result != COVER_DECODE_OK) return acquire_result;

            if (artwork_coordinator_should_yield(prio, cancel_cb, user_data)) {
                artwork_coordinator_release(prio);
                return COVER_DECODE_FAIL_CANCELLED;
            }

            dec_res = decode_jpeg_libjpeg_rgb888(data, size, max_side, target_w, target_h,
                                                 &native_buf, &decoded_w, &decoded_h);
        }
    } else if (fmt == ARTWORK_FORMAT_JPEG_PROGRESSIVE || fmt == ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE) {
        dec_res = decode_jpeg_libjpeg_rgb888(data, size, max_side, target_w, target_h,
                                             &native_buf, &decoded_w, &decoded_h);
    } else if (fmt == ARTWORK_FORMAT_PNG_STREAMING) {
        dec_res = decode_png_streaming(data, size, max_side, target_w, target_h,
                                       cancel_cb, user_data,
                                       &native_buf, &decoded_w, &decoded_h);
    } else if (fmt == ARTWORK_FORMAT_PNG) {
        dec_res = decode_png_rgb888(data, size, max_side, &native_buf, &decoded_w, &decoded_h);
    } else if (fmt == ARTWORK_FORMAT_BMP) {
        dec_res = decode_bmp_rgb888(data, size, max_side, &native_buf, &decoded_w, &decoded_h);
    }

    if (dec_res != COVER_DECODE_OK || !native_buf || decoded_w <= 0 || decoded_h <= 0) {
        free(native_buf);
        artwork_coordinator_release(prio);
        return dec_res;
    }

    /* 4. Check for preemption right after native decode */
    if (artwork_coordinator_should_yield(prio, cancel_cb, user_data)) {
        free(native_buf);
        artwork_coordinator_release(prio);
        return COVER_DECODE_FAIL_CANCELLED;
    }

    /* 5. Perform fast cover-fit resize and immediately free native buffer */
    uint16_t * resized = resize_cover_fit(native_buf, decoded_w, decoded_h, target_w, target_h);
    free(native_buf);

    /* 6. Release coordinator decode slot */
    artwork_coordinator_release(prio);

    if (!resized) return COVER_DECODE_FAIL_ALLOC;

    *out_pixels = resized;
    return COVER_DECODE_OK;
}

bool cover_decode_to_rgb565(const uint8_t * data, uint32_t size, int target_w, int target_h,
                            uint16_t ** out_pixels) {
    artwork_priority_t prio = (target_w <= ALBUMART_THUMBNAIL_SIZE && target_h <= ALBUMART_THUMBNAIL_SIZE) ? ARTWORK_PRIO_THUMBNAIL : ARTWORK_PRIO_PLAYER;
    cover_decode_result_t res = cover_decode_to_rgb565_ex(data, size, target_w, target_h,
                                                          prio, NULL, NULL, out_pixels);
    return (res == COVER_DECODE_OK);
}
