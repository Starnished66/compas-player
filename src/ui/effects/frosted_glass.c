#include "frosted_glass.h"
#include "../../core/ui/display/rgb565_dither.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FROSTED_RGB565_WORK_WIDTH 60
#define FROSTED_RGB565_WORK_HEIGHT 100
#define FROSTED_MAX_SOURCE_PIXELS (16u * 1024u * 1024u)
#define FROSTED_MAX_OUTPUT_PIXELS (4u * 1024u * 1024u)
#define FROSTED_MAX_IMAGE_DIMENSION 8192

/* 1D box blur via a sliding running sum -- O(length) regardless of radius,
 * rather than O(length * radius) from re-summing the whole window at every
 * pixel. `stride` is measured in elements, not bytes, so the same function
 * serves both passes of separable 2D blurs: 1 for a horizontal pass along
 * a contiguous row, `width` for a vertical pass down a column. Edges are
 * clamped (repeats the edge pixel) rather than wrapping or zero-padding,
 * so the blur doesn't darken/lighten near the image boundary. */
void box_blur_1d(const uint8_t * src, uint8_t * dst, int length, int stride, int radius) {
    if (length <= 0) return;
    int window = radius * 2 + 1;
    int sum = 0;
    for (int i = -radius; i <= radius; i++) {
        int idx = i < 0 ? 0 : (i >= length ? length - 1 : i);
        sum += src[idx * stride];
    }
    for (int i = 0; i < length; i++) {
        dst[i * stride] = (uint8_t) (sum / window);
        int add_idx = i + radius + 1;
        if (add_idx >= length) add_idx = length - 1;
        int rem_idx = i - radius;
        if (rem_idx < 0) rem_idx = 0;
        sum += src[add_idx * stride] - src[rem_idx * stride];
    }
}

static uint8_t frosted_glass_bilerp_plane(const uint8_t * plane, int width, int height, uint32_t x_fp, uint32_t y_fp) {
    int x0 = (int) (x_fp >> 16), y0 = (int) (y_fp >> 16);
    int x1 = x0 + 1 < width ? x0 + 1 : x0;
    int y1 = y0 + 1 < height ? y0 + 1 : y0;
    uint32_t fx = x_fp & 0xffffu, fy = y_fp & 0xffffu;
    uint32_t top = ((uint32_t) plane[y0 * width + x0] * (65536u - fx) +
                    (uint32_t) plane[y0 * width + x1] * fx) >> 16;
    uint32_t bottom = ((uint32_t) plane[y1 * width + x0] * (65536u - fx) +
                       (uint32_t) plane[y1 * width + x1] * fx) >> 16;
    return (uint8_t) ((top * (65536u - fy) + bottom * fy) >> 16);
}

static bool frosted_glass_cancelled(frosted_glass_cancel_fn cancel_cb, void * user_data) {
    return cancel_cb && cancel_cb(user_data);
}

static bool frosted_glass_blur_passes(uint8_t * plane, uint8_t * tmp, int width, int height,
                                      int radius, int passes,
                                      frosted_glass_cancel_fn cancel_cb, void * user_data) {
    for (int pass = 0; pass < passes; pass++) {
        for (int y = 0; y < height; y++) {
            if (frosted_glass_cancelled(cancel_cb, user_data)) return false;
            box_blur_1d(plane + y * width, tmp + y * width, width, 1, radius);
        }
        memcpy(plane, tmp, (size_t) width * height);
        for (int x = 0; x < width; x++) {
            if (frosted_glass_cancelled(cancel_cb, user_data)) return false;
            box_blur_1d(plane + x, tmp + x, height, width, radius);
        }
        memcpy(plane, tmp, (size_t) width * height);
    }
    return !frosted_glass_cancelled(cancel_cb, user_data);
}

static void frosted_glass_color_tables(int lut[3][256], int overlay_lut[3][256],
                                       int darken_num, int darken_den,
                                       uint32_t tint_rgb, int tint_weight,
                                       uint32_t overlay_rgb, int overlay_weight) {
    const int tint[3] = { (int) (tint_rgb >> 16) & 0xFF, (int) (tint_rgb >> 8) & 0xFF, (int) tint_rgb & 0xFF };
    for (int i = 0; i < 256; i++) {
        int value = (int) ((int64_t) i * darken_num / darken_den);
        if (value > 255) value = 255;
        for (int c = 0; c < 3; c++)
            lut[c][i] = tint_weight ? (value * (256 - tint_weight) + tint[c] * tint_weight) >> 8 : value;
    }
    const int overlay[3] = { (int) (overlay_rgb >> 16) & 0xFF,
                             (int) (overlay_rgb >> 8) & 0xFF, (int) overlay_rgb & 0xFF };
    if (overlay_weight) {
        for (int c = 0; c < 3; c++) {
            for (int i = 0; i < 256; i++)
                overlay_lut[c][i] = (i * (256 - overlay_weight) + overlay[c] * overlay_weight) >> 8;
        }
    }
}

static bool frosted_glass_render_layers(const uint8_t * r, const uint8_t * g, const uint8_t * b,
                                        int w, int h, int out_width, int out_height,
                                        const uint32_t * x_fp_table,
                                        const int lut[3][256], const int overlay_lut[3][256],
                                        bool has_overlay, uint8_t * out_bytes,
                                        frosted_glass_cancel_fn cancel_cb, void * user_data) {
    size_t output_pixels = (size_t) out_width * (size_t) out_height;
    uint16_t * out = (uint16_t *) out_bytes;
    uint16_t * display = has_overlay ? out + output_pixels : NULL;
    for (int y = 0; y < out_height; y++) {
        if (frosted_glass_cancelled(cancel_cb, user_data)) return false;
        if (y > 0 && y % 40 == 0) usleep(1000);
        uint32_t y_fp = out_height > 1
            ? (uint32_t) (((uint64_t) y * (h - 1) << 16) / (out_height - 1)) : 0;
        uint16_t * row = out + (size_t) y * out_width;
        for (int x = 0; x < out_width; x++) {
            uint32_t x_fp = x_fp_table[x];
            int rv = lut[0][frosted_glass_bilerp_plane(r, w, h, x_fp, y_fp)];
            int gv = lut[1][frosted_glass_bilerp_plane(g, w, h, x_fp, y_fp)];
            int bv = lut[2][frosted_glass_bilerp_plane(b, w, h, x_fp, y_fp)];
            row[x] = rgb888_to_565_spatial_dithered(rv, gv, bv, x, y);
            if (display) {
                /* Extreme but valid ratios can narrow to negative int values;
                 * match the dither helper's input clamp before indexing. */
                int ri = rv < 0 ? 0 : rv > 255 ? 255 : rv;
                int gi = gv < 0 ? 0 : gv > 255 ? 255 : gv;
                int bi = bv < 0 ? 0 : bv > 255 ? 255 : bv;
                display[(size_t) y * out_width + x] = rgb888_to_565_spatial_dithered(
                    overlay_lut[0][ri], overlay_lut[1][gi], overlay_lut[2][bi], x, y);
            }
        }
    }
    return !frosted_glass_cancelled(cancel_cb, user_data);
}

static int clamp_int(int value, int low, int high) {
    return value < low ? low : value > high ? high : value;
}

typedef struct {
    int x, y, w, h;
} crop_t;

/* The small picture that gets blurred, one plane per channel. */
typedef struct {
    uint8_t * r;
    uint8_t * g;
    uint8_t * b;
    uint8_t * tmp;
} work_planes_t;

static bool work_planes_alloc(work_planes_t * work) {
    const size_t bytes = (size_t) FROSTED_RGB565_WORK_WIDTH * FROSTED_RGB565_WORK_HEIGHT;
    work->r = malloc(bytes);
    work->g = malloc(bytes);
    work->b = malloc(bytes);
    work->tmp = malloc(bytes);
    return work->r && work->g && work->b && work->tmp;
}

static void work_planes_free(work_planes_t * work) {
    free(work->r);
    free(work->g);
    free(work->b);
    free(work->tmp);
}

/* The centred part of the source with the output's aspect ratio. */
static crop_t center_crop(int source_width, int source_height, int out_width, int out_height) {
    crop_t crop = { 0, 0, source_width, source_height };
    if ((int64_t) source_width * out_height > (int64_t) source_height * out_width) {
        crop.w = (int) ((int64_t) source_height * out_width / out_height);
        if (crop.w < 1) crop.w = 1;
        crop.x = (source_width - crop.w) / 2;
    } else {
        crop.h = (int) ((int64_t) source_width * out_height / out_width);
        if (crop.h < 1) crop.h = 1;
        crop.y = (source_height - crop.h) / 2;
    }
    return crop;
}

/* Averages the source pixels under each work pixel. The crop must be at least
 * the work size. */
static bool shrink_by_average(const uint16_t * source, int source_width, const crop_t * crop, bool mirror_y,
                              const work_planes_t * work, frosted_glass_cancel_fn cancel_cb, void * user_data) {
    const int w = FROSTED_RGB565_WORK_WIDTH;
    const int h = FROSTED_RGB565_WORK_HEIGHT;
    int x_start[FROSTED_RGB565_WORK_WIDTH];
    int x_end[FROSTED_RGB565_WORK_WIDTH];
    for (int x = 0; x < w; x++) {
        x_start[x] = crop->x + (int) (((int64_t) x * crop->w) / w);
        x_end[x] = crop->x + (int) (((int64_t) (x + 1) * crop->w) / w);
    }

    uint32_t acc_r[FROSTED_RGB565_WORK_WIDTH];
    uint32_t acc_g[FROSTED_RGB565_WORK_WIDTH];
    uint32_t acc_b[FROSTED_RGB565_WORK_WIDTH];

    for (int y = 0; y < h; y++) {
        if (frosted_glass_cancelled(cancel_cb, user_data)) return false;
        int dst_y = mirror_y ? (h - 1 - y) : y;
        int y0, y1;
        if (!mirror_y) {
            y0 = crop->y + (int) (((int64_t) dst_y * crop->h) / h);
            y1 = crop->y + (int) (((int64_t) (dst_y + 1) * crop->h) / h);
        } else {
            y0 = crop->y + crop->h - (int) (((int64_t) (dst_y + 1) * crop->h) / h);
            y1 = crop->y + crop->h - (int) (((int64_t) dst_y * crop->h) / h);
        }
        uint32_t cell_h = (uint32_t) (y1 - y0);

        memset(acc_r, 0, sizeof(acc_r));
        memset(acc_g, 0, sizeof(acc_g));
        memset(acc_b, 0, sizeof(acc_b));

        for (int sy = y0; sy < y1; sy++) {
            if (frosted_glass_cancelled(cancel_cb, user_data)) return false;
            const uint16_t * src_row = source + (size_t) sy * source_width;
            for (int x = 0; x < w; x++) {
                uint32_t r_sum = 0, g_sum = 0, b_sum = 0;
                int sx_end = x_end[x];
                for (int sx = x_start[x]; sx < sx_end; sx++) {
                    uint16_t px = src_row[sx];
                    r_sum += (px >> 11) & 0x1fu;
                    g_sum += (px >> 5) & 0x3fu;
                    b_sum += px & 0x1fu;
                }
                acc_r[x] += r_sum;
                acc_g[x] += g_sum;
                acc_b[x] += b_sum;
            }
        }

        size_t dst_row_offset = (size_t) dst_y * w;
        for (int x = 0; x < w; x++) {
            uint32_t cell_w = (uint32_t) (x_end[x] - x_start[x]);
            uint64_t count = (uint64_t) cell_w * cell_h;
            if (count == 0) {
                work->r[dst_row_offset + x] = 0;
                work->g[dst_row_offset + x] = 0;
                work->b[dst_row_offset + x] = 0;
            } else {
                work->r[dst_row_offset + x] = (uint8_t) (((uint64_t) acc_r[x] * 255u) / (count * 31u));
                work->g[dst_row_offset + x] = (uint8_t) (((uint64_t) acc_g[x] * 255u) / (count * 63u));
                work->b[dst_row_offset + x] = (uint8_t) (((uint64_t) acc_b[x] * 255u) / (count * 31u));
            }
        }
    }
    return true;
}

/* Interpolates, for a source smaller than the work size. */
static bool resample_bilinear(const uint16_t * source, int source_width, int source_height, const crop_t * crop,
                              bool mirror_y, const work_planes_t * work,
                              frosted_glass_cancel_fn cancel_cb, void * user_data) {
    const int w = FROSTED_RGB565_WORK_WIDTH;
    const int h = FROSTED_RGB565_WORK_HEIGHT;
    for (int y = 0; y < h; y++) {
        if (frosted_glass_cancelled(cancel_cb, user_data)) return false;
        uint32_t crop_y_fp = h > 1
            ? (uint32_t) (((uint64_t) y * (uint32_t) (crop->h - 1) << 16) / (h - 1)) : 0;
        if (mirror_y) crop_y_fp = ((uint32_t) (crop->h - 1) << 16) - crop_y_fp;
        uint32_t sy_fp = ((uint32_t) crop->y << 16) + crop_y_fp;
        int sy = (int) (sy_fp >> 16);
        int sy1 = sy + 1 < source_height ? sy + 1 : sy;
        uint32_t fy = sy_fp & 0xffffu;
        for (int x = 0; x < w; x++) {
            uint32_t sx_fp = (uint32_t) crop->x << 16;
            if (w > 1) sx_fp += (uint32_t) (((uint64_t) x * (uint32_t) (crop->w - 1) << 16) / (w - 1));
            int sx = (int) (sx_fp >> 16);
            int sx1 = sx + 1 < source_width ? sx + 1 : sx;
            uint32_t fx = sx_fp & 0xffffu;
            uint16_t px[4] = {
                source[(size_t) sy * source_width + sx], source[(size_t) sy * source_width + sx1],
                source[(size_t) sy1 * source_width + sx], source[(size_t) sy1 * source_width + sx1]
            };
            uint8_t * planes[3] = { work->r, work->g, work->b };
            for (int c = 0; c < 3; c++) {
                uint32_t v[4];
                for (int i = 0; i < 4; i++) {
                    if (c == 0) v[i] = ((px[i] >> 11) & 0x1f) * 255u / 31u;
                    else if (c == 1) v[i] = ((px[i] >> 5) & 0x3f) * 255u / 63u;
                    else v[i] = (px[i] & 0x1f) * 255u / 31u;
                }
                uint32_t top = (v[0] * (65536u - fx) + v[1] * fx) >> 16;
                uint32_t bottom = (v[2] * (65536u - fx) + v[3] * fx) >> 16;
                planes[c][y * w + x] = (uint8_t) ((top * (65536u - fy) + bottom * fy) >> 16);
            }
        }
    }
    return true;
}

/* Blurred planes to the output picture and, with an overlay weight, a second
 * one after it with the overlay blended in. */
static uint8_t * render_output(const work_planes_t * work, int out_width, int out_height,
                               int darken_num, int darken_den, uint32_t tint_rgb, int tint_weight,
                               uint32_t overlay_rgb, int overlay_weight,
                               frosted_glass_cancel_fn cancel_cb, void * user_data) {
    const int w = FROSTED_RGB565_WORK_WIDTH;
    size_t output_pixels = (size_t) out_width * (size_t) out_height;
    uint8_t * out_bytes = malloc(output_pixels * (overlay_weight ? 4u : 2u));
    uint32_t * x_fp_table = malloc((size_t) out_width * sizeof(*x_fp_table));
    if (!out_bytes || !x_fp_table) goto fail;

    /* x_fp is identical for every output row. Keep the existing fixed-point
     * mapping exactly, but calculate its 64-bit division once per column. */
    for (int x = 0; x < out_width; x++) {
        if (frosted_glass_cancelled(cancel_cb, user_data)) goto fail;
        x_fp_table[x] = out_width > 1
            ? (uint32_t) (((uint64_t) x * (w - 1) << 16) / (out_width - 1)) : 0;
    }
    /* Keep the existing narrowing and upper clamp semantics in one lookup.
     * In particular, preserve the platform's int conversion for extreme
     * ratios instead of changing overflow behavior as part of this speedup. */
    /* One table per channel: darken, then blend toward the tint before the
     * dither, so a tinted backdrop is quantized once like an untinted one. */
    int lut[3][256];
    int overlay_lut[3][256];
    frosted_glass_color_tables(lut, overlay_lut, darken_num, darken_den,
                               tint_rgb, tint_weight, overlay_rgb, overlay_weight);
    if (!frosted_glass_render_layers(work->r, work->g, work->b, w, FROSTED_RGB565_WORK_HEIGHT,
                                     out_width, out_height, x_fp_table, lut, overlay_lut,
                                     overlay_weight != 0, out_bytes, cancel_cb, user_data)) goto fail;
    free(x_fp_table);
    return out_bytes;

fail:
    free(out_bytes);
    free(x_fp_table);
    return NULL;
}

uint8_t * frosted_glass_blur_rgb565_layers_cancelable(const uint16_t * source,
                                                      int source_width, int source_height,
                                                      int out_width, int out_height,
                                                      int blur_radius, int blur_passes,
                                                      int darken_num, int darken_den,
                                                      uint32_t tint_rgb, int tint_weight,
                                                      uint32_t overlay_rgb, int overlay_weight,
                                                      bool mirror_y,
                                                      frosted_glass_cancel_fn cancel_cb,
                                                      void * user_data) {
    if (!source || source_width <= 0 || source_height <= 0 ||
        out_width <= 0 || out_height <= 0 ||
        source_width > FROSTED_MAX_IMAGE_DIMENSION || source_height > FROSTED_MAX_IMAGE_DIMENSION ||
        out_width > FROSTED_MAX_IMAGE_DIMENSION || out_height > FROSTED_MAX_IMAGE_DIMENSION ||
        (size_t) source_width > FROSTED_MAX_SOURCE_PIXELS / (size_t) source_height ||
        (size_t) out_width > FROSTED_MAX_OUTPUT_PIXELS / (size_t) out_height) {
        return NULL;
    }
    if (frosted_glass_cancelled(cancel_cb, user_data)) return NULL;

    blur_radius = clamp_int(blur_radius, 0, 64);
    blur_passes = clamp_int(blur_passes, 0, 16);
    if (darken_num < 0) darken_num = 0;
    if (darken_den <= 0) darken_den = 1;
    tint_weight = clamp_int(tint_weight, 0, 256);
    overlay_weight = clamp_int(overlay_weight, 0, 256);

    const int w = FROSTED_RGB565_WORK_WIDTH;
    const int h = FROSTED_RGB565_WORK_HEIGHT;
    work_planes_t work;
    uint8_t * out = NULL;
    if (work_planes_alloc(&work)) {
        crop_t crop = center_crop(source_width, source_height, out_width, out_height);
        bool ok = crop.w >= w && crop.h >= h
            ? shrink_by_average(source, source_width, &crop, mirror_y, &work, cancel_cb, user_data)
            : resample_bilinear(source, source_width, source_height, &crop, mirror_y, &work, cancel_cb, user_data);
        uint8_t * planes[3] = { work.r, work.g, work.b };
        for (int c = 0; ok && c < 3; c++)
            ok = frosted_glass_blur_passes(planes[c], work.tmp, w, h, blur_radius, blur_passes, cancel_cb, user_data);
        if (ok) out = render_output(&work, out_width, out_height, darken_num, darken_den, tint_rgb, tint_weight,
                                    overlay_rgb, overlay_weight, cancel_cb, user_data);
    }
    work_planes_free(&work);
    return out;
}

uint8_t * frosted_glass_blur_rgb565_cancelable(const uint16_t * source,
                                              int source_width, int source_height,
                                              int out_width, int out_height,
                                              int blur_radius, int blur_passes,
                                              int darken_num, int darken_den,
                                              bool mirror_y,
                                              frosted_glass_cancel_fn cancel_cb,
                                              void * user_data) {
    return frosted_glass_blur_rgb565_layers_cancelable(source, source_width, source_height,
        out_width, out_height, blur_radius, blur_passes, darken_num, darken_den, 0, 0, 0, 0,
        mirror_y, cancel_cb, user_data);
}

uint8_t * frosted_glass_blur_rgb565(const uint16_t * source,
                                    int source_width, int source_height,
                                    int out_width, int out_height,
                                    int blur_radius, int blur_passes,
                                    int darken_num, int darken_den,
                                    bool mirror_y) {
    return frosted_glass_blur_rgb565_cancelable(source, source_width, source_height,
        out_width, out_height, blur_radius, blur_passes, darken_num, darken_den,
        mirror_y, NULL, NULL);
}

uint8_t * frosted_glass_blur_screen_rgb565(lv_obj_t * source_screen,
                                           int work_width, int work_height,
                                           int blur_radius, int blur_passes,
                                           int darken_num, int darken_den,
                                           int out_width, int out_height) {
    lv_draw_buf_t * snapshot = lv_snapshot_take(source_screen, LV_COLOR_FORMAT_RGB565);
    if (!snapshot) return NULL;

    int w = work_width, h = work_height;
    uint8_t * r = malloc((size_t) w * h);
    uint8_t * g = malloc((size_t) w * h);
    uint8_t * b = malloc((size_t) w * h);
    uint8_t * tmp = malloc((size_t) w * h);
    if (!r || !g || !b || !tmp) {
        free(r); free(g); free(b); free(tmp);
        lv_draw_buf_destroy(snapshot);
        return NULL;
    }

    int src_w = (int) snapshot->header.w;
    int src_h = (int) snapshot->header.h;
    for (int y = 0; y < h; y++) {
        uint32_t sy_fp = h > 1 ? (uint32_t) (((uint64_t) y * (src_h - 1) << 16) / (h - 1)) : 0;
        int sy = (int) (sy_fp >> 16);
        int sy1 = sy + 1 < src_h ? sy + 1 : sy;
        uint32_t fy = sy_fp & 0xffffu;
        const uint16_t * row0 = (const uint16_t *) lv_draw_buf_goto_xy(snapshot, 0, (uint32_t) sy);
        const uint16_t * row1 = (const uint16_t *) lv_draw_buf_goto_xy(snapshot, 0, (uint32_t) sy1);
        for (int x = 0; x < w; x++) {
            uint32_t sx_fp = w > 1 ? (uint32_t) (((uint64_t) x * (src_w - 1) << 16) / (w - 1)) : 0;
            int sx = (int) (sx_fp >> 16);
            int sx1 = sx + 1 < src_w ? sx + 1 : sx;
            uint32_t fx = sx_fp & 0xffffu;
            uint16_t pixels[4] = { row0[sx], row0[sx1], row1[sx], row1[sx1] };
            uint8_t * channels[3] = { r, g, b };
            for (int c = 0; c < 3; c++) {
                uint32_t values[4];
                for (int p = 0; p < 4; p++) {
                    if (c == 0) values[p] = ((pixels[p] >> 11) & 0x1F) * 255 / 31;
                    else if (c == 1) values[p] = ((pixels[p] >> 5) & 0x3F) * 255 / 63;
                    else values[p] = (pixels[p] & 0x1F) * 255 / 31;
                }
                uint32_t top = (values[0] * (65536u - fx) + values[1] * fx) >> 16;
                uint32_t bottom = (values[2] * (65536u - fx) + values[3] * fx) >> 16;
                channels[c][y * w + x] = (uint8_t) ((top * (65536u - fy) + bottom * fy) >> 16);
            }
        }
    }
    lv_draw_buf_destroy(snapshot);

    frosted_glass_blur_passes(r, tmp, w, h, blur_radius, blur_passes, NULL, NULL);
    frosted_glass_blur_passes(g, tmp, w, h, blur_radius, blur_passes, NULL, NULL);
    frosted_glass_blur_passes(b, tmp, w, h, blur_radius, blur_passes, NULL, NULL);

    uint8_t * out_bytes = malloc((size_t) out_width * out_height * 2);
    if (!out_bytes) {
        free(r); free(g); free(b); free(tmp);
        return NULL;
    }
    uint16_t * out = (uint16_t *) out_bytes;
    for (int y = 0; y < out_height; y++) {
        uint32_t y_fp = h > 1 ? (uint32_t) (((uint64_t) y * (h - 1) << 16) / (out_height - 1)) : 0;
        uint16_t * out_row = out + (size_t) y * out_width;
        for (int x = 0; x < out_width; x++) {
            uint32_t x_fp = w > 1 ? (uint32_t) (((uint64_t) x * (w - 1) << 16) / (out_width - 1)) : 0;
            int rv = frosted_glass_bilerp_plane(r, w, h, x_fp, y_fp) * darken_num / darken_den;
            int gv = frosted_glass_bilerp_plane(g, w, h, x_fp, y_fp) * darken_num / darken_den;
            int bv = frosted_glass_bilerp_plane(b, w, h, x_fp, y_fp) * darken_num / darken_den;
            out_row[x] = rgb888_to_565_spatial_dithered(rv, gv, bv, x, y);
        }
    }
    free(r); free(g); free(b); free(tmp);
    return out_bytes;
}
