#include "artwork_scrim.h"

#include "../../core/ui/display/rgb565_dither.h"
#include "../../core/ui/display/rgb565_sample.h"
#include <lvgl/src/draw/sw/lv_draw_sw_grad.h>
#include <stdlib.h>

#define ARTWORK_SCRIM_MAX_DIMENSION 1024
#define ARTWORK_SCRIM_MAX_SOURCE_DIMENSION 4096
#define ARTWORK_SCRIM_MAX_SCALE256 (ARTWORK_SCRIM_MAX_DIMENSION * 256)

static bool artwork_scrim_valid_band(const artwork_scrim_band_t *band, int height) {
    if(!band || !band->gradient) return true;
    const lv_grad_dsc_t *gradient = band->gradient;
    if(band->height <= 0 || band->y < 0 || band->y >= height ||
       band->height > height - band->y || gradient->dir != LV_GRAD_DIR_VER ||
       gradient->stops_count < 2 || gradient->stops_count > LV_GRADIENT_MAX_STOPS) return false;
    for(uint8_t i = 1; i < gradient->stops_count; i++) {
        if(gradient->stops[i].frac < gradient->stops[i - 1].frac) return false;
    }
    return true;
}

/* Match LVGL's scale-only mapper and integer center pivots. Negative
 * coordinates need floor division, rather than C's truncation toward zero. */
static int32_t artwork_scrim_source_coordinate(int dest, int output_size,
                                               int source_size, int scale256) {
    int64_t numerator = ((int64_t)dest - output_size / 2) * 65536 + 32768;
    int64_t coordinate = numerator / scale256;
    if(numerator % scale256 < 0) coordinate--;
    return (int32_t)(coordinate + (int64_t)(source_size / 2) * 256);
}

static void artwork_scrim_blend(int rgb, lv_opa_t opa, int *red, int *green, int *blue) {
    int fg_r=(rgb >> 16) & 0xFF, fg_g=(rgb >> 8) & 0xFF, fg_b=rgb & 0xFF;
    *red=(*red * (255-opa) + fg_r * opa + 127) / 255;
    *green=(*green * (255-opa) + fg_g * opa + 127) / 255;
    *blue=(*blue * (255-opa) + fg_b * opa + 127) / 255;
}

static void artwork_scrim_compose_row(const uint16_t *source,
                                      int source_width,
                                      int source_height,
                                      int scale256,
                                      const uint16_t *backdrop,
                                      int out_width,
                                      int out_height,
                                      uint32_t background_rgb,
                                      const artwork_scrim_band_t *top,
                                      const artwork_scrim_band_t *bottom,
                                      int y,
                                      uint16_t *output) {
    int bg_r=(background_rgb >> 16) & 0xFF;
    int bg_g=(background_rgb >> 8) & 0xFF;
    int bg_b=background_rgb & 0xFF;
    lv_color_t top_color, bottom_color;
    lv_opa_t top_opa = LV_OPA_TRANSP, bottom_opa = LV_OPA_TRANSP;
    bool has_top = top && top->gradient && y >= top->y && y < top->y + top->height;
    bool has_bottom = bottom && bottom->gradient && y >= bottom->y && y < bottom->y + bottom->height;
    if(has_top) lv_draw_sw_grad_color_calculate(top->gradient, top->height, y - top->y, &top_color, &top_opa);
    if(has_bottom) lv_draw_sw_grad_color_calculate(bottom->gradient, bottom->height, y - bottom->y, &bottom_color, &bottom_opa);
    int top_rgb = has_top ? (int)lv_color_to_u32(top_color) : 0;
    int bottom_rgb = has_bottom ? (int)lv_color_to_u32(bottom_color) : 0;
    int32_t sy256=source ? artwork_scrim_source_coordinate(y,out_height,source_height,scale256) : 0;
    const uint16_t *row0=NULL, *row1=NULL;
    int32_t iy, fy=0;
    if(source) {
        rgb565_sample_tap(sy256-128, source_height, &iy, &fy);
        row0=source + (size_t)iy * source_width;
        row1=fy ? row0 + source_width : row0;
    }
    for(int x=0; x<out_width; x++) {
        int red=bg_r, green=bg_g, blue=bg_b;
        size_t index=(size_t)y * out_width + x;
        if(backdrop) rgb565_unpack(backdrop[index], &red,&green,&blue);
        if(source) {
            int32_t sx256=artwork_scrim_source_coordinate(x,out_width,source_width,scale256);
            if(sx256 >= 0 && sy256 >= 0 && sx256 < source_width * 256 && sy256 < source_height * 256) {
                rgb565_sample_bilinear(row0,row1,sx256-128,source_width,fy,&red,&green,&blue);
            }
        }
        if(has_top) artwork_scrim_blend(top_rgb,top_opa,&red,&green,&blue);
        if(has_bottom) artwork_scrim_blend(bottom_rgb,bottom_opa,&red,&green,&blue);
        output[index]=rgb888_to_565_spatial_dithered(red,green,blue,x,y);
    }
}

uint16_t *artwork_scrim_compose_rgb565(const uint16_t *source,
                                       int source_width,
                                       int source_height,
                                       int scale256,
                                       const uint16_t *backdrop,
                                       int out_width,
                                       int out_height,
                                       uint32_t background_rgb,
                                       const artwork_scrim_band_t *top,
                                       const artwork_scrim_band_t *bottom,
                                       artwork_scrim_cancel_fn cancel_cb,
                                       void *user_data) {
    if(out_width <= 0 || out_height <= 0 || out_width > ARTWORK_SCRIM_MAX_DIMENSION ||
       out_height > ARTWORK_SCRIM_MAX_DIMENSION ||
       !artwork_scrim_valid_band(top, out_height) ||
       !artwork_scrim_valid_band(bottom, out_height)) return NULL;
    if(source && (source_width <= 0 || source_height <= 0 ||
                  source_width > ARTWORK_SCRIM_MAX_SOURCE_DIMENSION ||
                  source_height > ARTWORK_SCRIM_MAX_SOURCE_DIMENSION || scale256 <= 0 ||
                  scale256 > ARTWORK_SCRIM_MAX_SCALE256)) return NULL;

    size_t count=(size_t)out_width * (size_t)out_height;
    if(count > SIZE_MAX / sizeof(uint16_t)) return NULL;
    uint16_t *output=malloc(count * sizeof(*output));
    if(!output) return NULL;

    for(int y=0; y<out_height; y++) {
        if(cancel_cb && cancel_cb(user_data)) { free(output); return NULL; }
        artwork_scrim_compose_row(source, source_width, source_height, scale256, backdrop,
                                  out_width, out_height, background_rgb, top, bottom, y, output);
    }
    return output;
}
