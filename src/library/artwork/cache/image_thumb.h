#ifndef IMAGE_THUMB_H
#define IMAGE_THUMB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../coordinator/artwork_coordinator.h"

/* Scales a JPEG, PNG, or BMP to fit within max_w x max_h (preserving aspect ratio, never cropped or enlarged)
 * through the artwork coordinator at `prio` and atomically writes an LVGL RGB565 binary image (via .tmp + rename).
 * Returns false on failure, leaves nothing at `dest_path`, and sets optional `*reason` ("unsupported image",
 * "could not decode image", "could not write image", "cancelled", or "busy" when transient contention occurred). */
bool image_thumb_write_bin(const uint8_t * data, size_t size, int max_w, int max_h,
                           const char * dest_path, artwork_priority_t prio,
                           artwork_cancel_fn cancel_cb, void * cancel_user,
                           const char ** reason);

/* Center-cover image to exact dimensions and write the same atomic LVGL
 * RGB565 binary format. */
bool image_wallpaper_write_bin(const uint8_t * data, size_t size, int width, int height,
                              const char * dest_path, artwork_priority_t prio,
                              artwork_cancel_fn cancel_cb, void * cancel_user,
                              const char ** reason);

/* Decodes a JPEG, PNG or BMP fitted inside max_w x max_h like
 * image_thumb_write_bin() (aspect kept, never enlarged). On success the caller
 * owns *out_pixels (RGB565, *out_w x *out_h, free()). Failure reasons are the
 * ones listed above. */
bool image_thumb_decode(const uint8_t * data, size_t size, int max_w, int max_h,
                        artwork_priority_t prio, artwork_cancel_fn cancel_cb, void * cancel_user,
                        uint16_t ** out_pixels, int * out_w, int * out_h, const char ** reason);

/* Native size of a JPEG, PNG or BMP from its header, without decoding. */
bool image_thumb_native_size(const uint8_t * data, size_t size, int * out_w, int * out_h);

/* Largest size with the image's aspect ratio that fits max_w x max_h,
 * no larger than the native size, at least 1x1. */
void image_thumb_fit(int native_w, int native_h, int max_w, int max_h, int * out_w, int * out_h);

/* EXIF Orientation (1-8) of a JPEG; 1 when absent, invalid or not a JPEG. */
int image_exif_orientation(const uint8_t * data, size_t size);

/* New buffer (free()) with RGB565 pixels turned upright for EXIF orientation
 * 2-8 (out dims swap for 5-8); NULL when out of memory. */
uint16_t * image_rgb565_orient(const uint16_t * src, int w, int h, int orientation, int * out_w, int * out_h);

#endif /* IMAGE_THUMB_H */
