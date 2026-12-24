#include "cover_decode.h"
#include "../../../core/math/byte_order.h"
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

static cover_decode_result_t jpeg_give_up(struct jpeg_decompress_struct * cinfo, uint8_t * raw_buf,
                                          uint8_t * cmyk_row, cover_decode_result_t why) {
    free(raw_buf);
    free(cmyk_row);
    jpeg_destroy_decompress(cinfo);
    return why;
}

static void jpeg_choose_output(struct jpeg_decompress_struct * cinfo, int target_w, int target_h, bool * is_cmyk,
                               bool * inverted_cmyk) {
    /* Scaling: mirror baseline tjpgd policy for consistency across decoders */
    uint8_t n = jpeg_scale_for_target((int) cinfo->image_width, (int) cinfo->image_height,
                                      target_w, target_h);
    cinfo->scale_num = 1;
    cinfo->scale_denom = 1U << n;

    /* libjpeg cannot convert 4-component input (Adobe CMYK / YCCK) to RGB;
     * decode it as CMYK and fold K in per row below. */
    *is_cmyk = cinfo->jpeg_color_space == JCS_CMYK || cinfo->jpeg_color_space == JCS_YCCK;
    *inverted_cmyk = cinfo->saw_Adobe_marker || cinfo->jpeg_color_space == JCS_YCCK;
    cinfo->out_color_space = *is_cmyk ? JCS_CMYK : JCS_RGB;
    cinfo->do_fancy_upsampling = FALSE;
    cinfo->do_block_smoothing = FALSE;
    cinfo->dct_method = JDCT_ISLOW;

    jpeg_calc_output_dimensions(cinfo);
}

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
        return jpeg_give_up(&cinfo, raw_buf, cmyk_row, jerr.fail_code);
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, (size_t) size);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        return jpeg_give_up(&cinfo, raw_buf, cmyk_row, COVER_DECODE_FAIL_UNSUPPORTED);
    }

    bool is_cmyk, inverted_cmyk;
    jpeg_choose_output(&cinfo, target_w, target_h, &is_cmyk, &inverted_cmyk);

    int out_width = (int) cinfo.output_width;
    int out_height = (int) cinfo.output_height;

    size_t needed_bytes = 0;
    if (!rgb888_size_ok((size_t) out_width, (size_t) out_height, max_side, &needed_bytes)) {
        return jpeg_give_up(&cinfo, raw_buf, cmyk_row, COVER_DECODE_FAIL_OVERSIZED);
    }

    raw_buf = malloc(needed_bytes);
    if (!raw_buf) {
        return jpeg_give_up(&cinfo, raw_buf, cmyk_row, COVER_DECODE_FAIL_ALLOC);
    }

    if (is_cmyk) {
        cmyk_row = malloc((size_t) out_width * 4U);
        if (!cmyk_row) {
            return jpeg_give_up(&cinfo, raw_buf, cmyk_row, COVER_DECODE_FAIL_ALLOC);
        }
    }

    /* jpeg_start_decompress handles multi-scan input consumption for progressive JPEG */
    (void) jpeg_start_decompress(&cinfo);

    while (cinfo.output_scanline < cinfo.output_height) {
        uint8_t * rgb_row = raw_buf + (size_t) cinfo.output_scanline * (size_t) out_width * 3U;
        if (!jpeg_read_rgb_row(&cinfo, rgb_row, cmyk_row, out_width, is_cmyk, inverted_cmyk)) {
            return jpeg_give_up(&cinfo, raw_buf, cmyk_row, COVER_DECODE_FAIL_UNSUPPORTED);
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
        return jpeg_give_up(&cinfo, raw_buf, cmyk_row, COVER_DECODE_FAIL_UNSUPPORTED);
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
    return (int32_t) load_le32(p);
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
        load_le32(d + 2) == size && load_le32(d + 10) == 54 &&
        load_le32(d + 14) == 40 && load_le32(d + 26) == 0x180001 &&
        load_le32(d + 30) == 0 && size == 54 + stride * n &&
        load_le32(d + 34) == 0 && load_le32(d + 38) == 0 &&
        load_le32(d + 42) == 0 && load_le32(d + 46) == 0 &&
        load_le32(d + 50) == 0;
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
    uint32_t off = load_le32(data + 10);
    uint32_t dib = load_le32(data + 14);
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
    uint16_t planes = load_le16(data + 26);
    uint16_t bits = load_le16(data + 28);
    uint32_t compression = load_le32(data + 30);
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

/* What the streaming decoder needs from a PNG's chunks. */
typedef struct {
    int width;
    int height;
    uint8_t bit_depth;
    uint8_t color_type;
    uint64_t idat_size;
    uint8_t palette[256 * 3]; /* RGB; entries a short PLTE does not cover stay black */
} png_stream_info_t;

/* Checks the chunks and fills *info. The bounds checks subtract from the bytes
 * left, never add to the untrusted length, which could wrap. A second IHDR is
 * rejected: admission upstream only saw the first one's size. IEND is required,
 * so a file cut off between chunks fails here. */
static bool png_stream_parse(const uint8_t * data, uint32_t size, png_stream_info_t * info) {
    if (size < 8 + 25 || memcmp(data, "\x89PNG\r\n\x1a\n", 8) != 0) return false;
    memset(info, 0, sizeof(*info));
    uint8_t compression = 0, filter = 0, interlace = 0;
    bool found_ihdr = false, found_plte = false, found_iend = false;
    uint32_t pos = 8;
    while (!found_iend && size - pos >= 8) {
        uint32_t len = load_be32(data + pos);
        uint32_t remaining = size - pos - 8;
        if (remaining < 4 || len > remaining - 4) return false;
        const uint8_t * type = data + pos + 4;
        const uint8_t * body = data + pos + 8;

        if (memcmp(type, "IHDR", 4) == 0) {
            if (pos != 8 || len < 13 || !png_chunk_crc_ok(data, pos, len)) return false;
            info->width = (int) load_be32(body);
            info->height = (int) load_be32(body + 4);
            info->bit_depth = body[8];
            info->color_type = body[9];
            compression = body[10];
            filter = body[11];
            interlace = body[12];
            found_ihdr = true;
        } else if (memcmp(type, "IDAT", 4) == 0) {
            if (!found_ihdr || !png_chunk_crc_ok(data, pos, len)) return false;
            info->idat_size += len;
        } else if (memcmp(type, "PLTE", 4) == 0) {
            if (found_plte || len == 0 || len > sizeof(info->palette) || len % 3 != 0 ||
                !png_chunk_crc_ok(data, pos, len)) return false;
            memcpy(info->palette, body, len);
            found_plte = true;
        } else if (memcmp(type, "IEND", 4) == 0) {
            if (!png_chunk_crc_ok(data, pos, len)) return false;
            found_iend = true;
        }
        pos += 12 + len;
    }
    return found_ihdr && found_iend && info->idat_size > 0 && compression == 0 && filter == 0 &&
           png_streamable(info->bit_depth, info->color_type, interlace) &&
           (info->color_type != 3 || found_plte) &&
           info->width > 0 && info->height > 0 &&
           info->width <= MAX_PNG_STREAMING_NATIVE_SIDE && info->height <= MAX_PNG_STREAMING_NATIVE_SIDE;
}

/* Joins the IDAT chunks of a file png_stream_parse() accepted. */
static void png_stream_join_idat(const uint8_t * data, uint32_t size, uint8_t * out) {
    uint32_t pos = 8;
    while (size - pos >= 8) {
        uint32_t len = load_be32(data + pos);
        const uint8_t * type = data + pos + 4;
        if (memcmp(type, "IEND", 4) == 0) return;
        if (memcmp(type, "IDAT", 4) == 0) {
            memcpy(out, data + pos + 8, len);
            out += len;
        }
        pos += 12 + len;
    }
}

/* Turns decompressed bytes into rows, and rows into a box-averaged RGB888
 * image 2^scale times smaller. Native columns and rows left over by the
 * division are folded into the last output column and row. */
typedef struct {
    const png_stream_info_t * info;
    uint8_t scale;
    int out_w;
    int out_h;
    uint32_t channels;
    uint32_t sample_bytes;
    uint32_t pixel_bytes;
    uint32_t row_bytes; /* filter byte included */
    uint32_t row_filled;
    uint8_t * row;
    uint8_t * prev_row;
    uint32_t * sum_r;
    uint32_t * sum_g;
    uint32_t * sum_b;
    int y;
    int out_y;
    uint32_t rows_summed;
    uint8_t * out;
} png_row_scaler_t;

static bool png_scaler_init(png_row_scaler_t * s, const png_stream_info_t * info, uint8_t scale,
                            int out_w, int out_h, size_t out_bytes) {
    memset(s, 0, sizeof(*s));
    s->info = info;
    s->scale = scale;
    s->out_w = out_w;
    s->out_h = out_h;
    s->sample_bytes = info->bit_depth / 8;
    s->channels = info->color_type == 6 ? 4U : info->color_type == 2 ? 3U : info->color_type == 4 ? 2U : 1U;
    s->pixel_bytes = s->channels * s->sample_bytes;
    s->row_bytes = (uint32_t) info->width * s->pixel_bytes + 1;
    s->out = malloc(out_bytes);
    s->row = malloc(s->row_bytes);
    s->prev_row = calloc(1, s->row_bytes);
    s->sum_r = calloc((size_t) out_w, sizeof(uint32_t));
    s->sum_g = calloc((size_t) out_w, sizeof(uint32_t));
    s->sum_b = calloc((size_t) out_w, sizeof(uint32_t));
    return s->out && s->row && s->prev_row && s->sum_r && s->sum_g && s->sum_b;
}

/* Frees the work buffers; the caller owns s->out. */
static void png_scaler_free(png_row_scaler_t * s) {
    free(s->row); free(s->prev_row);
    free(s->sum_r); free(s->sum_g); free(s->sum_b);
}

/* Undoes the PNG filter in place. */
static bool png_unfilter_row(uint8_t * row, const uint8_t * prev, uint32_t row_bytes, uint32_t pixel_bytes) {
    uint8_t filter = row[0];
    if (filter > 4) return false;
    for (uint32_t x = 1; x < row_bytes; x++) {
        uint8_t a = (x > pixel_bytes) ? row[x - pixel_bytes] : 0;
        uint8_t b = prev[x];
        uint8_t c = (x > pixel_bytes) ? prev[x - pixel_bytes] : 0;

        if (filter == 1) row[x] = (uint8_t) (row[x] + a);
        else if (filter == 2) row[x] = (uint8_t) (row[x] + b);
        else if (filter == 3) row[x] = (uint8_t) (row[x] + (a + b) / 2);
        else if (filter == 4) row[x] = (uint8_t) (row[x] + paeth_predictor(a, b, c));
    }
    return true;
}

/* Adds one native row to the column sums. The locals keep the compiler from
 * reloading them after every write to a sum. */
static void png_scaler_sum_row(png_row_scaler_t * s) {
    const uint8_t * pixel = s->row + 1;
    const uint8_t * palette = s->info->palette;
    const uint8_t color_type = s->info->color_type, scale = s->scale;
    const uint32_t channels = s->channels, sample_bytes = s->sample_bytes, pixel_bytes = s->pixel_bytes;
    const int width = s->info->width, out_w = s->out_w;
    uint32_t * sum_r = s->sum_r, * sum_g = s->sum_g, * sum_b = s->sum_b;
    for (int x = 0; x < width; x++, pixel += pixel_bytes) {
        int out_x = x >> scale;
        if (out_x >= out_w) out_x = out_w - 1;
        uint32_t r, g, b;
        png_stream_pixel_rgb(pixel, color_type, channels, sample_bytes, palette, &r, &g, &b);
        sum_r[out_x] += r;
        sum_g[out_x] += g;
        sum_b[out_x] += b;
    }
    s->rows_summed++;
}

/* Writes the averaged output row and starts the next one. */
static void png_scaler_emit_row(png_row_scaler_t * s) {
    uint8_t * out = s->out + (size_t) s->out_y * (size_t) s->out_w * 3U;
    for (int x = 0; x < s->out_w; x++) {
        uint32_t cols = x == s->out_w - 1 ? (uint32_t) s->info->width - ((uint32_t) x << s->scale)
                                          : 1U << s->scale;
        uint32_t pixels = s->rows_summed * cols;
        if (pixels == 0) pixels = 1;
        out[x * 3 + 0] = (uint8_t) (s->sum_r[x] / pixels);
        out[x * 3 + 1] = (uint8_t) (s->sum_g[x] / pixels);
        out[x * 3 + 2] = (uint8_t) (s->sum_b[x] / pixels);
        s->sum_r[x] = 0; s->sum_g[x] = 0; s->sum_b[x] = 0;
    }
    s->out_y++;
    s->rows_summed = 0;
}

static bool png_scaler_done(const png_row_scaler_t * s) {
    return s->y == s->info->height;
}

/* Takes the next decompressed bytes. False on a bad filter, or on more bytes
 * than the image has rows for. */
static bool png_scaler_feed(png_row_scaler_t * s, const uint8_t * bytes, size_t count) {
    while (count > 0) {
        if (png_scaler_done(s)) return false;
        size_t take = s->row_bytes - s->row_filled;
        if (take > count) take = count;
        memcpy(s->row + s->row_filled, bytes, take);
        s->row_filled += (uint32_t) take;
        bytes += take;
        count -= take;
        if (s->row_filled < s->row_bytes) return true;

        if (!png_unfilter_row(s->row, s->prev_row, s->row_bytes, s->pixel_bytes)) return false;
        png_scaler_sum_row(s);
        /* The last output row waits for the last native row, to absorb the remainder. */
        if (s->y == s->info->height - 1 ||
            (s->rows_summed == 1U << s->scale && s->out_y < s->out_h - 1)) png_scaler_emit_row(s);

        uint8_t * swap = s->prev_row;
        s->prev_row = s->row;
        s->row = swap;
        s->row_filled = 0;
        s->y++;
    }
    return true;
}

/* Decompresses the whole stream into the scaler. It runs until tinfl reports
 * DONE, not just until the rows are full, so a bad checksum or a cut-off end
 * is still an error. An 8192-pixel image takes real time on the device, so
 * cancellation is checked on every window. */
static cover_decode_result_t png_stream_inflate(const uint8_t * idat, uint64_t idat_size, uint8_t * window,
                                                png_row_scaler_t * scaler,
                                                artwork_cancel_fn cancel_cb, void * user_data) {
    tinfl_decompressor decomp;
    tinfl_init(&decomp);
    uint64_t in_pos = 0;
    size_t window_pos = 0;
    for (;;) {
        if (!png_scaler_done(scaler) && cancel_cb && cancel_cb(user_data)) return COVER_DECODE_FAIL_CANCELLED;
        if (png_scaler_done(scaler) && in_pos >= idat_size) return COVER_DECODE_FAIL_UNSUPPORTED;
        size_t in_bytes = (size_t) (idat_size - in_pos);
        size_t out_bytes = TINFL_LZ_DICT_SIZE - window_pos;
        /* All the input is here, so TINFL_FLAG_HAS_MORE_INPUT is never set. */
        int status = tinfl_decompress(&decomp, idat + in_pos, &in_bytes, window, window + window_pos,
                                      &out_bytes, TINFL_FLAG_PARSE_ZLIB_HEADER);
        if (status < 0) return COVER_DECODE_FAIL_UNSUPPORTED;
        if (in_bytes == 0 && out_bytes == 0 && status != TINFL_STATUS_DONE) return COVER_DECODE_FAIL_UNSUPPORTED;
        in_pos += in_bytes;
        if (!png_scaler_feed(scaler, window + window_pos, out_bytes)) return COVER_DECODE_FAIL_UNSUPPORTED;
        if (status == TINFL_STATUS_DONE)
            return png_scaler_done(scaler) ? COVER_DECODE_OK : COVER_DECODE_FAIL_UNSUPPORTED;
        window_pos = (window_pos + out_bytes) % TINFL_LZ_DICT_SIZE;
    }
}

/* Decodes large PNGs a row at a time; lodepng would need the whole native
 * image in memory. Same contract as decode_jpeg_rgb888(): RGB888 at the
 * largest 1/2^n that still covers the target, cropped later by the caller. */
static cover_decode_result_t decode_png_streaming(const uint8_t * data, uint32_t size, size_t max_side,
                                                   int target_w, int target_h,
                                                   artwork_cancel_fn cancel_cb, void * user_data,
                                                   uint8_t ** out_buf, int * out_w, int * out_h) {
    png_stream_info_t info;
    if (!png_stream_parse(data, size, &info)) return COVER_DECODE_FAIL_UNSUPPORTED;

    uint8_t scale = jpeg_scale_for_target(info.width, info.height, target_w, target_h);
    int scaled_w = info.width >> scale;
    int scaled_h = info.height >> scale;
    if (scaled_w < 1) scaled_w = 1;
    if (scaled_h < 1) scaled_h = 1;
    size_t scaled_bytes = 0;
    if (!rgb888_size_ok((size_t) scaled_w, (size_t) scaled_h, max_side, &scaled_bytes))
        return COVER_DECODE_FAIL_OVERSIZED;

    uint8_t * idat = malloc(info.idat_size);
    uint8_t * window = malloc(TINFL_LZ_DICT_SIZE);
    png_row_scaler_t scaler;
    bool allocated = png_scaler_init(&scaler, &info, scale, scaled_w, scaled_h, scaled_bytes) && idat && window;
    cover_decode_result_t result = COVER_DECODE_FAIL_ALLOC;
    if (allocated) {
        png_stream_join_idat(data, size, idat);
        result = png_stream_inflate(idat, info.idat_size, window, &scaler, cancel_cb, user_data);
    }
    png_scaler_free(&scaler);
    free(window);
    free(idat);

    if (result != COVER_DECODE_OK) {
        free(scaler.out);
        return result;
    }
    *out_buf = scaler.out;
    *out_w = scaled_w;
    *out_h = scaled_h;
    return COVER_DECODE_OK;
}

static cover_decode_result_t cover_decode_acquire_result(artwork_acquire_result_t result) {
    if (result == ARTWORK_ACQUIRE_OK) return COVER_DECODE_OK;
    if (result == ARTWORK_ACQUIRE_LOW_MEM) return COVER_DECODE_FAIL_LOW_MEMORY;
    if (result == ARTWORK_ACQUIRE_CANCELLED || result == ARTWORK_ACQUIRE_SUSPENDED)
        return COVER_DECODE_FAIL_CANCELLED;
    return COVER_DECODE_FAIL_BUSY;
}

/* What the header says about an image, before anything is allocated. */
typedef struct {
    artwork_format_t format;
    int w;
    int h;
    uint64_t coeff_bytes; /* JPEG coefficients, always at native resolution */
    uint32_t png_bpp;
    bool png_streamable;
} cover_image_t;

static bool cover_inspect(const uint8_t * data, uint32_t size, cover_image_t * img) {
    memset(img, 0, sizeof(*img));
    if (data[0] == 0xFF && data[1] == 0xD8) {
        jpeg_probe_t probe;
        if (!jpeg_probe(data, size, &probe) || !probe.supported) return false;
        /* tjpgd rejects some valid subsampling: those go straight to libjpeg. */
        img->format = probe.is_progressive ? ARTWORK_FORMAT_JPEG_PROGRESSIVE :
                      probe.tjpgd_incompatible ? ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE : ARTWORK_FORMAT_JPEG;
        img->w = probe.native_w;
        img->h = probe.native_h;
        img->coeff_bytes = probe.coeff_bytes;
    } else if (data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
        unsigned color_type = 0, bit_depth = 0, interlace = 0;
        img->format = ARTWORK_FORMAT_PNG;
        if (!inspect_png(data, size, &img->w, &img->h, &img->png_bpp, &color_type, &bit_depth, &interlace))
            return false;
        img->png_streamable = png_streamable(bit_depth, color_type, interlace);
    } else if (data[0] == 'B' && data[1] == 'M') {
        img->format = ARTWORK_FORMAT_BMP;
        if (!inspect_bmp(data, size, &img->w, &img->h)) return false;
    }
    return img->format != ARTWORK_FORMAT_UNKNOWN && img->w > 0 && img->h > 0;
}

static bool cover_side_within(const cover_image_t * img, size_t limit) {
    return (size_t) img->w <= limit && (size_t) img->h <= limit;
}

/* Checks the size limits of the format. A PNG too big for a full decode
 * becomes a streaming one when its layout allows it. */
static bool cover_size_allowed(cover_image_t * img, int target_w, int target_h, size_t max_side) {
    bool allowed;
    if (img->format == ARTWORK_FORMAT_JPEG) {
        allowed = jpeg_decode_dims_ok(img->w, img->h, target_w, target_h);
    } else if (img->format == ARTWORK_FORMAT_JPEG_PROGRESSIVE || img->format == ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE) {
        allowed = img->coeff_bytes <= MAX_JPEG_PROGRESSIVE_COEFF_BYTES && cover_side_within(img, MAX_JPEG_NATIVE_SIDE);
        if (allowed && img->format == ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE) {
            int w, h;
            jpeg_libjpeg_scaled_dims(img->w, img->h, target_w, target_h, &w, &h);
            allowed = w <= MAX_DECODED_COVER_SIDE && h <= MAX_DECODED_COVER_SIDE;
        }
    } else {
        allowed = cover_side_within(img, max_side);
        if (!allowed && img->png_streamable) {
            img->format = ARTWORK_FORMAT_PNG_STREAMING;
            allowed = cover_side_within(img, MAX_PNG_STREAMING_NATIVE_SIDE);
        }
    }
    if (!allowed) DBG_LOG("cover_decode: format %d rejected by size (%dx%d target %dx%d)\n",
                          (int) img->format, img->w, img->h, target_w, target_h);
    return allowed;
}

/* Memory the decode needs. JPEG output is billed after scaling; its
 * coefficients are not scaled, and are billed apart. */
static size_t cover_decode_cost(const cover_image_t * img, uint32_t size, int target_w, int target_h) {
    int w = img->w, h = img->h;
    if (img->format == ARTWORK_FORMAT_JPEG) {
        uint8_t scale = jpeg_scale_for_target(w, h, target_w, target_h);
        w >>= scale;
        h >>= scale;
    } else if (img->format == ARTWORK_FORMAT_JPEG_PROGRESSIVE || img->format == ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE) {
        jpeg_libjpeg_scaled_dims(img->w, img->h, target_w, target_h, &w, &h);
    }
    return artwork_estimate_decode_bytes(img->format, size, (size_t) w, (size_t) h,
                                         (size_t) target_w, (size_t) target_h, img->coeff_bytes, img->png_bpp);
}

static cover_decode_result_t cover_decode_native(const cover_image_t * img, const uint8_t * data, uint32_t size,
                                                 size_t max_side, int target_w, int target_h,
                                                 artwork_cancel_fn cancel_cb, void * user_data,
                                                 uint8_t ** out, int * out_w, int * out_h) {
    switch (img->format) {
        case ARTWORK_FORMAT_JPEG:
            return decode_jpeg_rgb888(data, size, max_side, target_w, target_h, out, out_w, out_h);
        case ARTWORK_FORMAT_JPEG_PROGRESSIVE:
        case ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE:
            return decode_jpeg_libjpeg_rgb888(data, size, max_side, target_w, target_h, out, out_w, out_h);
        case ARTWORK_FORMAT_PNG_STREAMING:
            return decode_png_streaming(data, size, max_side, target_w, target_h, cancel_cb, user_data,
                                        out, out_w, out_h);
        case ARTWORK_FORMAT_PNG:
            return decode_png_rgb888(data, size, max_side, out, out_w, out_h);
        case ARTWORK_FORMAT_BMP:
            return decode_bmp_rgb888(data, size, max_side, out, out_w, out_h);
        default:
            return COVER_DECODE_FAIL_UNSUPPORTED;
    }
}

/* Takes the coordinator's decode slot; on success the caller releases it. */
static cover_decode_result_t cover_acquire_slot(artwork_priority_t prio, size_t bytes,
                                                artwork_cancel_fn cancel_cb, void * user_data) {
    uint32_t timeout_ms = prio == ARTWORK_PRIO_PLAYER ? 1000 : 300;
    cover_decode_result_t result = cover_decode_acquire_result(
        artwork_coordinator_acquire(prio, bytes, timeout_ms, cancel_cb, user_data));
    if (result == COVER_DECODE_OK && artwork_coordinator_should_yield(prio, cancel_cb, user_data)) {
        artwork_coordinator_release(prio);
        return COVER_DECODE_FAIL_CANCELLED;
    }
    return result;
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
    cover_image_t img;
    if (!cover_inspect(data, size, &img)) return COVER_DECODE_FAIL_UNSUPPORTED;
    if (!cover_size_allowed(&img, target_w, target_h, max_side)) return COVER_DECODE_FAIL_OVERSIZED;

    bool cached_bmp = img.format == ARTWORK_FORMAT_BMP && img.w == img.h &&
                      cache_bmp_layout(data, size, img.w, target_w, target_h);
    size_t cost = cached_bmp ? size + (size_t) target_w * target_h * 2
                             : cover_decode_cost(&img, size, target_w, target_h);
    cover_decode_result_t result = cover_acquire_slot(prio, cost, cancel_cb, user_data);
    if (result == COVER_DECODE_FAIL_LOW_MEMORY && img.format == ARTWORK_FORMAT_PNG && img.png_streamable &&
        cover_side_within(&img, MAX_PNG_STREAMING_NATIVE_SIDE)) {
        /* Streaming needs only about the file size plus the scaled output. */
        img.format = ARTWORK_FORMAT_PNG_STREAMING;
        result = cover_acquire_slot(prio, cover_decode_cost(&img, size, target_w, target_h), cancel_cb, user_data);
    }
    if (result != COVER_DECODE_OK) return result;

    if (cached_bmp) {
        result = cache_bmp_downscale(data, img.w, target_w, prio, cancel_cb, user_data, out_pixels);
        artwork_coordinator_release(prio);
        return result;
    }

    uint8_t * native = NULL;
    int native_w = 0, native_h = 0;
    result = cover_decode_native(&img, data, size, max_side, target_w, target_h, cancel_cb, user_data,
                                 &native, &native_w, &native_h);
    if (result == COVER_DECODE_FAIL_UNSUPPORTED && img.format == ARTWORK_FORMAT_JPEG) {
        /* tjpgd can fail on a JPEG that looked ordinary. libjpeg needs more
         * memory, so the slot is taken again at its cost. */
        artwork_coordinator_release(prio);
        if (img.coeff_bytes > MAX_JPEG_PROGRESSIVE_COEFF_BYTES) return COVER_DECODE_FAIL_OVERSIZED;
        img.format = ARTWORK_FORMAT_JPEG_LIBJPEG_BASELINE;
        result = cover_acquire_slot(prio, cover_decode_cost(&img, size, target_w, target_h), cancel_cb, user_data);
        if (result != COVER_DECODE_OK) return result;
        result = cover_decode_native(&img, data, size, max_side, target_w, target_h, cancel_cb, user_data,
                                     &native, &native_w, &native_h);
    }

    bool decoded = result == COVER_DECODE_OK && native && native_w > 0 && native_h > 0;
    if (decoded && artwork_coordinator_should_yield(prio, cancel_cb, user_data)) {
        decoded = false;
        result = COVER_DECODE_FAIL_CANCELLED;
    }
    if (decoded) {
        *out_pixels = resize_cover_fit(native, native_w, native_h, target_w, target_h);
        if (!*out_pixels) result = COVER_DECODE_FAIL_ALLOC;
    }
    free(native);
    artwork_coordinator_release(prio);
    return result;
}

bool cover_decode_to_rgb565(const uint8_t * data, uint32_t size, int target_w, int target_h,
                            uint16_t ** out_pixels) {
    artwork_priority_t prio = (target_w <= ALBUMART_THUMBNAIL_SIZE && target_h <= ALBUMART_THUMBNAIL_SIZE) ? ARTWORK_PRIO_THUMBNAIL : ARTWORK_PRIO_PLAYER;
    cover_decode_result_t res = cover_decode_to_rgb565_ex(data, size, target_w, target_h,
                                                          prio, NULL, NULL, out_pixels);
    return (res == COVER_DECODE_OK);
}
