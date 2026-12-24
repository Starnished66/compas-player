#ifndef WMA_DECODER_H
#define WMA_DECODER_H

#include <stdbool.h>
#include <stdint.h>

/* Lossy WMA v1/v2 ("WMA Standard", not Pro or Lossless) decoder paired with
 * src/asf_demux.c, implementing the algorithm referenced in FFmpeg's wmadec.
 * Table constants in wma_tables.h are format-mandated codec tables. */

#include "../../engine/decoder_result.h"

typedef struct wma_decoder wma_decoder_t;

wma_decoder_t * wma_open_file(const char * path);

unsigned int wma_get_channels(const wma_decoder_t * dec);
unsigned int wma_get_sample_rate(const wma_decoder_t * dec);
uint64_t wma_get_total_pcm_frame_count(const wma_decoder_t * dec);

decoder_read_result_t wma_read_pcm_frames_s16(wma_decoder_t * dec, uint64_t frames_to_read, int16_t * buffer_out);
bool wma_seek_to_pcm_frame(wma_decoder_t * dec, uint64_t frame_index);

void wma_close(wma_decoder_t * dec);

#endif /* WMA_DECODER_H */
