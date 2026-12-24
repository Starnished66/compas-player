#ifndef LIBRARY_PLAYER_ART_H
#define LIBRARY_PLAYER_ART_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../coordinator/artwork_coordinator.h"

/* The default (and smallest) player cover raster, matching the built-in
 * layout's 350px cover card. Layouts with a larger card decode at a larger
 * square edge up to ALBUMART_PLAYER_CACHE_SIZE (player_cover_raster_px() in
 * the player artwork module); every decoded buffer carries its own edge.
 * fit_cover_img_to_card() in gui_player.c reads the real decoded image
 * header, so any edge works on screen. */
#define COVER_ART_WIDTH 350
#define COVER_ART_HEIGHT 350

/* On-demand Playing Now cover fallback when the warmer cache is absent: finds sidecar or isolated embedded art,
 * decodes and writes the player cache, and returns edge x edge RGB565 pixels in *out_pixels.
 * *out_no_art_confirmed (optional) is set true only on a false return when the track has no usable art (safe to cache);
 * left false on transient failures (busy, fork/pipe/timeout, cancel) so callers retry. */
bool gui_library_generate_player_cover(const char * track_path, const char * artist,
                                       const char * album, const char * album_artist, int edge,
                                       artwork_cancel_fn cancel_cb, void * user_data,
                                       uint16_t ** out_pixels, bool * out_no_art_confirmed);

bool gui_library_album_cover_cached(int64_t song_id, int size_px, char * out, size_t out_size);

#endif
