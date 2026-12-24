#ifndef APE_DEMUX_H
#define APE_DEMUX_H

#include <stdbool.h>
#include <stdint.h>

/* Monkey's Audio container/index reader for file versions 3.80 through 3.99,
 * modeled after FFmpeg's libavformat/ape.c (LGPL-2.1+). */

typedef struct ape_demux ape_demux_t;

ape_demux_t * ape_demux_open(const char * path);

unsigned int ape_demux_get_channels(const ape_demux_t * d);
unsigned int ape_demux_get_sample_rate(const ape_demux_t * d);
unsigned int ape_demux_get_bits_per_sample(const ape_demux_t * d);
int ape_demux_get_fileversion(const ape_demux_t * d);
int ape_demux_get_compression_level(const ape_demux_t * d);
uint64_t ape_demux_get_total_samples(const ape_demux_t * d);

uint32_t ape_demux_get_frame_count(const ape_demux_t * d);
uint32_t ape_demux_get_blocks_per_frame(const ape_demux_t * d);
/* PCM frames in one frame: only the last can be shorter. */
uint32_t ape_demux_get_frame_blocks(const ape_demux_t * d, uint32_t frame_index);
/* 0 for a frame that is not in the file. */
uint32_t ape_demux_get_frame_size(const ape_demux_t * d, uint32_t frame_index);

/* Reads up to bytes of a frame, from relative_offset. */
bool ape_demux_read_frame_at(ape_demux_t * d, uint32_t frame_index, uint32_t relative_offset,
                             uint8_t * buffer, uint32_t bytes, uint32_t * out_bytes);

/* Reads a whole frame in 32-bit words. False if it does not fit in buf. */
bool ape_demux_read_frame(ape_demux_t * d, uint32_t frame_index, uint8_t * buf, uint32_t buf_size, uint32_t * out_size);

/* Where the coded data starts in the frame's first words: a byte offset, or a
 * bit offset for versions before 3.81. */
uint32_t ape_demux_get_frame_skip(const ape_demux_t * d, uint32_t frame_index);

void ape_demux_close(ape_demux_t * d);

#endif /* APE_DEMUX_H */
