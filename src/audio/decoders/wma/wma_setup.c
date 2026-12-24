/* What follows from the stream header: frame and band layout, windows and
 * code tables. The rules are the format's own, known through FFmpeg's decoder. */
#include "wma_internal.h"
#include "wma_tables.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static int huff_new_node(huff_tree_t * t) {
    t->nodes[t->count].child[0] = -1;
    t->nodes[t->count].child[1] = -1;
    t->nodes[t->count].symbol = -1;
    return t->count++;
}

static bool huff_init(huff_tree_t * t, int symbols) {
    t->nodes = malloc(sizeof(huff_node_t) * (size_t) (2 * symbols + 1));
    if (!t->nodes) return false;
    t->count = 0;
    huff_new_node(t); /* root */
    return true;
}

static void huff_insert(huff_tree_t * t, uint32_t code, int bits, int symbol) {
    int node = 0;
    for (int b = bits - 1; b >= 0; b--) {
        int bit = (code >> b) & 1;
        if (t->nodes[node].child[bit] < 0) t->nodes[node].child[bit] = huff_new_node(t);
        node = t->nodes[node].child[bit];
    }
    t->nodes[node].symbol = symbol;
}

static bool huff_build(huff_tree_t * t, const uint32_t * codes, const uint8_t * bits, int n) {
    if (!huff_init(t, n)) return false;
    for (int i = 0; i < n; i++) huff_insert(t, codes[i], bits[i], i);
    return true;
}

/* Codes are assigned in order from {symbol, length} pairs. */
static bool huff_build_from_table(huff_tree_t * t, const uint8_t (*tab)[2], int n) {
    if (!huff_init(t, n)) return false;
    uint32_t code = 0;
    for (int i = 0; i < n; i++) {
        int len = tab[i][1];
        uint32_t bits = code >> (32 - len);
        huff_insert(t, bits, len, tab[i][0]);
        code += 1u << (32 - len);
    }
    return true;
}

static bool coef_vlc_build(coef_vlc_ctx_t * ctx, const wma_coef_vlc_table_t * src) {
    if (!huff_build(&ctx->tree, src->huffcodes, src->huffbits, src->n)) return false;
    ctx->run_table = calloc((size_t) src->n, sizeof(uint16_t));
    ctx->level_table = calloc((size_t) src->n, sizeof(float));
    if (!ctx->run_table || !ctx->level_table) return false;
    int i = 2, level = 1, k = 0;
    while (i < src->n && k < src->max_level) {
        int l = src->levels[k++];
        for (int j = 0; j < l && i < src->n; j++) {
            ctx->run_table[i] = (uint16_t) j;
            ctx->level_table[i] = (float) level;
            i++;
        }
        level++;
    }
    return true;
}

static int ilog2_floor(unsigned int v) {
    int r = 0;
    while (v >>= 1) r++;
    return r;
}

static void set_block_sizes(wma_decoder_t * s, uint16_t flags, double bit_rate) {
    if (s->sample_rate <= 16000) s->frame_len_bits = 9;
    else if (s->sample_rate <= 22050 || (s->sample_rate <= 32000 && s->version == 1)) s->frame_len_bits = 10;
    else s->frame_len_bits = 11;
    s->frame_len = 1 << s->frame_len_bits;
    s->next_block_len_bits = s->prev_block_len_bits = s->block_len_bits = s->frame_len_bits;

    s->nb_block_sizes = 1;
    if (s->use_variable_block_len) {
        int halvings = ((flags >> 3) & 3) + 1;
        if (bit_rate / s->channels >= 32000) halvings += 2;
        int most = s->frame_len_bits - BLOCK_MIN_BITS;
        s->nb_block_sizes = (halvings < most ? halvings : most) + 1;
    }
}

/* Version 2 picks its parameters by the nearest standard rate below. */
static int nominal_sample_rate(const wma_decoder_t * s) {
    static const int rates[] = { 44100, 22050, 16000, 11025, 8000 };
    if (s->version == 2)
        for (size_t i = 0; i < sizeof(rates) / sizeof(rates[0]); i++)
            if ((int) s->sample_rate >= rates[i]) return rates[i];
    return (int) s->sample_rate;
}

/* Whether the stream replaces high bands by noise, and from which frequency.
 * bps is bits per sample; stereo_bps weighs it for stereo. */
static double choose_noise_coding(wma_decoder_t * s, double bps, double stereo_bps) {
    double share; /* of the spectrum below the noise */
    s->use_noise_coding = true;
    switch (nominal_sample_rate(s)) {
        case 44100:
            s->use_noise_coding = stereo_bps < 0.61;
            share = s->use_noise_coding ? 0.4 : 1.0;
            break;
        case 22050:
            s->use_noise_coding = stereo_bps < 1.16;
            share = !s->use_noise_coding ? 1.0 : stereo_bps >= 0.72 ? 0.7 : 0.6;
            break;
        case 16000: share = bps > 0.5 ? 0.5 : 0.3; break;
        case 11025: share = 0.7; break;
        case 8000:
            s->use_noise_coding = bps <= 0.75;
            share = bps <= 0.625 ? 0.5 : s->use_noise_coding ? 0.65 : 1.0;
            break;
        default: share = bps >= 0.8 ? 0.75 : bps >= 0.6 ? 0.6 : 0.5; break;
    }
    return s->sample_rate * 0.5 * share;
}

/* Bands from the critical frequencies, each edge rounded to the coefficient. */
static int exponent_bands_v1(const wma_decoder_t * s, int block_len, uint16_t * bands) {
    int rate = (int) s->sample_rate, last = 0, count = 0;
    while (count < EXPONENT_BANDS_MAX && last < block_len) {
        int pos = (block_len * 2 * wma_critical_freqs[count] + (rate >> 1)) / rate;
        if (pos > block_len) pos = block_len;
        bands[count++] = (uint16_t) (pos - last);
        last = pos;
    }
    return count;
}

/* The format lists the bands of some sizes. The rest round to 4 coefficients,
 * leaving out empty bands. */
static int exponent_bands_v2(const wma_decoder_t * s, int block_len_bits, uint16_t * bands) {
    int size = block_len_bits - BLOCK_MIN_BITS;
    const uint8_t * const * table = NULL;
    if (size < 3) {
        if (s->sample_rate >= 44100) table = exponent_band_44100;
        else if (s->sample_rate >= 32000) table = exponent_band_32000;
        else if (s->sample_rate >= 22050) table = exponent_band_22050;
    }
    if (table) {
        int count = table[size][0];
        for (int i = 0; i < count; i++) bands[i] = table[size][1 + i];
        return count;
    }
    int rate = (int) s->sample_rate, block_len = 1 << block_len_bits, last = 0, count = 0;
    for (int i = 0; i < EXPONENT_BANDS_MAX && last < block_len; i++) {
        int pos = (block_len * 2 * wma_critical_freqs[i] + (rate << 1)) / (4 * rate) * 4;
        if (pos > block_len) pos = block_len;
        if (pos > last) {
            bands[count++] = (uint16_t) (pos - last);
            last = pos;
        }
    }
    return count;
}

static void set_bands(wma_decoder_t * s, int bsize, double high_freq) {
    int block_len = s->frame_len >> bsize;
    const uint16_t * bands = s->exponent_bands[bsize];
    int count = s->version == 1 ? exponent_bands_v1(s, block_len, s->exponent_bands[bsize])
                                : exponent_bands_v2(s, s->frame_len_bits - bsize, s->exponent_bands[bsize]);

    int coefs_end = (s->frame_len - (s->frame_len * 9) / 100) >> bsize;
    int high_start = (int) ((block_len * 2 * high_freq) / s->sample_rate + 0.5);
    s->coefs_end[bsize] = coefs_end;
    s->high_band_start[bsize] = high_start;

    /* The parts of the bands that may be coded as noise. */
    int high_count = 0, pos = 0;
    for (int i = 0; i < count; i++) {
        int start = pos > high_start ? pos : high_start;
        pos += bands[i];
        int end = pos < coefs_end ? pos : coefs_end;
        if (end > start) s->exponent_high_bands[bsize][high_count++] = end - start;
    }
    s->exponent_high_sizes[bsize] = high_count;
}

static bool build_windows(wma_decoder_t * s) {
    for (int k = 0; k < s->nb_block_sizes; k++) {
        int n = s->frame_len >> k;
        s->windows[k] = malloc(sizeof(float) * (size_t) n);
        if (!s->windows[k] || !wma_imdct_init(&s->imdct[k], n)) return false;
        for (int i = 0; i < n; i++) s->windows[k][i] = sinf(((float) i + 0.5f) * (float) (M_PI / (2.0 * n)));
    }
    return true;
}

static bool build_noise(wma_decoder_t * s) {
    s->noise_mult = s->use_exp_vlc ? 0.02f : 0.04f;
    s->noise_table = malloc(sizeof(float) * NOISE_TAB_SIZE);
    if (!s->noise_table) return false;
    uint32_t seed = 1;
    double norm = (1.0 / (double) (1LL << 31)) * sqrt(3.0) * s->noise_mult;
    for (int i = 0; i < NOISE_TAB_SIZE; i++) {
        seed = seed * 314159u + 1u;
        s->noise_table[i] = (float) ((double) (int32_t) seed * norm);
    }
    return true;
}

static bool build_codes(wma_decoder_t * s, double stereo_bps) {
    int pair = 2;
    if (s->sample_rate >= 32000) pair = stereo_bps < 0.72 ? 0 : stereo_bps < 1.16 ? 1 : 2;
    return coef_vlc_build(&s->coef_vlc[0], &wma_coef_vlc_tables[pair * 2]) &&
           coef_vlc_build(&s->coef_vlc[1], &wma_coef_vlc_tables[pair * 2 + 1]) &&
           (!s->use_noise_coding || huff_build_from_table(&s->hgain_vlc, wma_hgain_hufftab, 37)) &&
           (!s->use_exp_vlc || huff_build(&s->exp_vlc, wma_exp_huffcodes, wma_exp_huffbits, 121));
}

bool wma_setup(wma_decoder_t * s, uint16_t flags, double bit_rate) {
    s->use_exp_vlc = flags & 0x0001;
    s->use_bit_reservoir = flags & 0x0002;
    s->use_variable_block_len = flags & 0x0004;
    set_block_sizes(s, flags, bit_rate);

    double bps = bit_rate / (s->channels * (double) s->sample_rate);
    double stereo_bps = s->channels == 2 ? bps * 1.6 : bps;
    s->byte_offset_bits = ilog2_floor((unsigned) (bps * s->frame_len / 8.0 + 0.5)) + 2;

    double high_freq = choose_noise_coding(s, bps, stereo_bps);
    s->coefs_start = s->version == 1 ? 3 : 0;
    for (int k = 0; k < s->nb_block_sizes; k++) set_bands(s, k, high_freq);

    s->reset_block_lengths = true;
    for (int ch = 0; ch < MAX_CHANNELS; ch++) s->max_exponent[ch] = 1.0f;
    wma_exponents_init(s);
    return build_windows(s) && (!s->use_noise_coding || build_noise(s)) && build_codes(s, stereo_bps);
}

void wma_free_tables(wma_decoder_t * s) {
    free(s->exp_vlc.nodes);
    free(s->hgain_vlc.nodes);
    for (int i = 0; i < 2; i++) {
        free(s->coef_vlc[i].tree.nodes);
        free(s->coef_vlc[i].run_table);
        free(s->coef_vlc[i].level_table);
    }
    for (int i = 0; i < BLOCK_NB_SIZES; i++) {
        free(s->windows[i]);
        wma_imdct_free(&s->imdct[i]);
    }
    free(s->noise_table);
}
