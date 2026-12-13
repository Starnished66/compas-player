#ifndef RGB565_IMAGE_H
#define RGB565_IMAGE_H

#include <stdint.h>
#include <string.h>
#include <lvgl/lvgl.h>

/* Describe a packed RGB565 buffer (stride width * 2) as an LVGL image.
 * The caller keeps ownership of the pixels. */
static inline void rgb565_image_descriptor_init(lv_image_dsc_t * dsc, const void * pixels,
                                                uint16_t width, uint16_t height) {
    memset(dsc, 0, sizeof(*dsc));
    dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc->header.cf = LV_COLOR_FORMAT_RGB565;
    dsc->header.w = width;
    dsc->header.h = height;
    dsc->header.stride = (uint32_t) width * 2U;
    dsc->data = pixels;
    dsc->data_size = (uint32_t) width * height * 2U;
}

#endif /* RGB565_IMAGE_H */
