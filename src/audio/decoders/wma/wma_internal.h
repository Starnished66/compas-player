#ifndef WMA_INTERNAL_H
#define WMA_INTERNAL_H

/* Shared by the parts of the WMA decoder: wma_decoder.c (files, packets and
 * reading), wma_setup.c (what follows from the stream header) and wma_block.c
 * (bits to samples). */

#include "wma_decoder.h"
#include "wma_bits.h"
#include "wma_imdct.h"
#include "../asf/asf_demux.h"

#include <stdbool.h>
#include <stdint.h>

#define BLOCK_MIN_BITS 7
#define BLOCK_MAX_BITS 11
#define BLOCK_MAX_SIZE (1 << BLOCK_MAX_BITS)
#define BLOCK_NB_SIZES (BLOCK_MAX_BITS - BLOCK_MIN_BITS + 1)
#define EXPONENT_BANDS_MAX 25
#define HIGH_BAND_MAX_SIZE 16
#define MAX_CHANNELS 2
#define NOISE_TAB_SIZE 8192
#define LSP_POW_BITS 7
#define HGAIN_CODE_BIAS 18 /* the high-band gain code holds steps plus this */

/* Coefficients as runs of zeros and levels. */
typedef struct {
    huff_tree_t tree;
    uint16_t * run_table;
    float * level_table;
} coef_vlc_ctx_t;

struct wma_decoder {
    asf_demux_t * demux;

    int channels;
    unsigned int sample_rate;
    uint16_t block_align;
    int version; /* 1 or 2 */

    /* Coding tools the encoder chose. */
    bool use_exp_vlc; /* exponents as coded steps, otherwise as an LSP curve */
    bool use_bit_reservoir;
    bool use_variable_block_len;
    bool use_noise_coding;

    int byte_offset_bits;

    int frame_len_bits;
    int frame_len;
    int nb_block_sizes;

    /* Band layout. The [bsize] index is 0 for a block of frame_len and one
     * more for each halving. */
    int coefs_start;
    int coefs_end[BLOCK_NB_SIZES];
    uint16_t exponent_bands[BLOCK_NB_SIZES][EXPONENT_BANDS_MAX];
    int high_band_start[BLOCK_NB_SIZES];
    int exponent_high_sizes[BLOCK_NB_SIZES];
    int exponent_high_bands[BLOCK_NB_SIZES][HIGH_BAND_MAX_SIZE];

    float noise_mult;
    float * noise_table; /* NOISE_TAB_SIZE entries */
    int noise_index;

    float lsp_cos_table[BLOCK_MAX_SIZE];
    float lsp_pow_e_table[256];
    float lsp_pow_m_table1[1 << LSP_POW_BITS];
    float lsp_pow_m_table2[1 << LSP_POW_BITS];

    huff_tree_t exp_vlc;
    huff_tree_t hgain_vlc;
    coef_vlc_ctx_t coef_vlc[2];

    float * windows[BLOCK_NB_SIZES]; /* frame_len>>bsize long */
    imdct_tab_t imdct[BLOCK_NB_SIZES];

    /* Block state. It lives across blocks: a short block can reuse the
     * exponents of an earlier one, at that block's size. */
    bool reset_block_lengths;
    int block_len_bits;
    int next_block_len_bits;
    int prev_block_len_bits;
    int block_len;
    int block_pos;

    bool ms_stereo;
    bool channel_coded[MAX_CHANNELS];
    int exponents_bsize[MAX_CHANNELS];
    bool exponents_initialized[MAX_CHANNELS];
    float exponents[MAX_CHANNELS][BLOCK_MAX_SIZE];
    float max_exponent[MAX_CHANNELS];

    bool high_band_coded[MAX_CHANNELS][HIGH_BAND_MAX_SIZE];
    int high_band_values[MAX_CHANNELS][HIGH_BAND_MAX_SIZE];

    float coefs1[MAX_CHANNELS][BLOCK_MAX_SIZE]; /* as read, before scaling */
    float coefs[MAX_CHANNELS][BLOCK_MAX_SIZE];

    float output[BLOCK_MAX_SIZE * 2];
    float * frame_out[MAX_CHANNELS]; /* size 2*frame_len, persists for overlap-add */

    bitreader_t gb;

    /* bit-reservoir carry-over between ASF payloads */
    uint8_t * reservoir;
    uint32_t reservoir_capacity;
    uint32_t reservoir_len;
    int last_bitoffset; /* bits of reservoir[0] that belong to earlier frames */

    uint8_t * frame_buf; /* raw ASF payload staging, with read-ahead padding */
    uint32_t frame_buf_capacity;

    int16_t * pcm_buf; /* interleaved, MAX_FRAMES_PER_SUPERFRAME*frame_len*channels capacity */
    uint32_t pcm_buf_count;
    uint32_t pcm_buf_pos;

    uint64_t total_pcm_frames;
    uint64_t skip_frames_remaining; /* startup decoder delay (frame_len*2), still to drop */
    unsigned int consecutive_errors;
    bool flush_done;
};

/* Block size index of a block of 1 << block_len_bits samples. */
static inline int wma_bsize(const wma_decoder_t * s, int block_len_bits) {
    return s->frame_len_bits - block_len_bits;
}

/* Derives the frame layout and builds the tables from the stream header
 * fields already in s. False without memory; wma_close() frees the rest. */
bool wma_setup(wma_decoder_t * s, uint16_t flags, double bit_rate);
void wma_free_tables(wma_decoder_t * s);

/* Tables for the exponents of the current stream. */
void wma_exponents_init(wma_decoder_t * s);

/* Decodes one frame from s->gb to interleaved PCM. False for damaged data. */
bool wma_decode_frame(wma_decoder_t * s, int16_t * pcm_out);
/* The first frame_len samples of the overlap buffer, as interleaved PCM. */
void wma_output_frame(const wma_decoder_t * s, int16_t * pcm_out);

#endif
