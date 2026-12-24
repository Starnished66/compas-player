/* One frame: a run of blocks, each read from the bitstream as exponents (the
 * spectral envelope) and coefficients, scaled, transformed and overlap-added. */
#include "wma_internal.h"
#include "wma_tables.h"

#include <math.h>
#include <pthread.h>
#include <string.h>

#define NB_LSP_COEFS 10
#define EXPONENT_MIN (-60)
#define EXPONENT_COUNT 156

/* ---- Exponents ---- */

/* 10^(i/16) for i from EXPONENT_MIN. */
static float exponent_scale[EXPONENT_COUNT];
static pthread_once_t exponent_scale_once = PTHREAD_ONCE_INIT;

static void exponent_scale_init(void) {
    for (int i = 0; i < EXPONENT_COUNT; i++) exponent_scale[i] = powf(10.0f, (float) (i + EXPONENT_MIN) * 0.0625f);
}

static void lsp_tables_init(wma_decoder_t * s) {
    for (int i = 0; i < 256; i++) {
        int e = i - 126;
        s->lsp_pow_e_table[i] = exp2f((float) e * -0.25f);
    }
    float b = 1.0f;
    for (int i = (1 << LSP_POW_BITS) - 1; i >= 0; i--) {
        int m = (1 << LSP_POW_BITS) + i;
        float a = (float) m * (0.5f / (1 << LSP_POW_BITS));
        a = 1.0f / sqrtf(sqrtf(a));
        s->lsp_pow_m_table1[i] = 2 * a - b;
        s->lsp_pow_m_table2[i] = b - a;
        b = a;
    }
    double wdel = M_PI / s->frame_len;
    for (int i = 0; i < s->frame_len; i++) s->lsp_cos_table[i] = (float) (2.0 * cos(wdel * i));
}

void wma_exponents_init(wma_decoder_t * s) {
    /* Playback and background song-list probing may open WMA concurrently. */
    if (s->use_exp_vlc) pthread_once(&exponent_scale_once, exponent_scale_init);
    else lsp_tables_init(s);
}

/* x^-0.25 from two tables, one by exponent and one interpolated by mantissa. */
static float lsp_pow_m1_4(wma_decoder_t * s, float x) {
    union {
        float f;
        unsigned int v;
    } u, t;
    u.f = x;
    unsigned int e = u.v >> 23;
    unsigned int m = (u.v >> (23 - LSP_POW_BITS)) & ((1 << LSP_POW_BITS) - 1);
    t.v = ((u.v << LSP_POW_BITS) & ((1 << 23) - 1)) | (127u << 23);
    float a = s->lsp_pow_m_table1[m];
    float b = s->lsp_pow_m_table2[m];
    return s->lsp_pow_e_table[e & 0xFF] * (a + b * t.f);
}

static void lsp_to_curve(wma_decoder_t * s, float * out, float * val_max_ptr, int n, const float * lsp) {
    const int shift = wma_bsize(s, s->block_len_bits); /* the table has frame_len entries */
    float val_max = 0;
    for (int i = 0; i < n; i++) {
        float p = 0.5f, q = 0.5f;
        float w = s->lsp_cos_table[i << shift];
        for (int j = 1; j < NB_LSP_COEFS; j += 2) {
            q *= w - lsp[j - 1];
            p *= w - lsp[j];
        }
        p *= p * (2.0f - w);
        q *= q * (2.0f + w);
        float v = lsp_pow_m1_4(s, p + q);
        if (v > val_max) val_max = v;
        out[i] = v;
    }
    *val_max_ptr = val_max;
}

static void read_exponents_lsp(wma_decoder_t * s, int ch) {
    float lsp_coefs[NB_LSP_COEFS];
    for (int i = 0; i < NB_LSP_COEFS; i++) {
        int val = (i == 0 || i >= 8) ? (int) br_get_bits(&s->gb, 3) : (int) br_get_bits(&s->gb, 4);
        lsp_coefs[i] = wma_lsp_codebook[i][val];
    }
    lsp_to_curve(s, s->exponents[ch], &s->max_exponent[ch], s->block_len, lsp_coefs);
}

/* One value per band, each coded as a step from the one before. Version 1 sends
 * the first as is. */
static bool read_exponents_vlc(wma_decoder_t * s, int ch) {
    const uint16_t * band = s->exponent_bands[wma_bsize(s, s->block_len_bits)];
    const uint16_t * band_end = band + EXPONENT_BANDS_MAX;
    float * q = s->exponents[ch];
    float * q_end = q + s->block_len;
    float max_scale = 0;
    int exponent = 36;
    bool absolute = s->version == 1;

    while (q < q_end) {
        if (band == band_end) return false;
        if (absolute) {
            exponent = (int) br_get_bits(&s->gb, 5) + 10;
            absolute = false;
        } else {
            int code = huff_decode(&s->exp_vlc, &s->gb);
            if (code < 0) return false;
            exponent += code + EXPONENT_MIN;
        }
        if ((unsigned) (exponent - EXPONENT_MIN) >= EXPONENT_COUNT) return false;
        float v = exponent_scale[exponent - EXPONENT_MIN];
        if (v > max_scale) max_scale = v;
        int n = *band++;
        for (int i = 0; i < n && q < q_end; i++) *q++ = v;
    }
    s->max_exponent[ch] = max_scale;
    return true;
}

/* A block shorter than the frame may keep the exponents of an earlier one. */
static bool read_exponents(wma_decoder_t * s) {
    bool sent = s->block_len_bits == s->frame_len_bits || br_get_bits1(&s->gb);
    for (int ch = 0; ch < s->channels; ch++) {
        if (!s->channel_coded[ch]) continue;
        if (sent) {
            if (!s->use_exp_vlc) read_exponents_lsp(s, ch);
            else if (!read_exponents_vlc(s, ch)) return false;
            s->exponents_bsize[ch] = wma_bsize(s, s->block_len_bits);
            s->exponents_initialized[ch] = true;
        } else if (!s->exponents_initialized[ch]) {
            return false;
        }
    }
    return true;
}

/* ---- Rest of the block header, and coefficients ---- */

static bool read_block_len_bits(wma_decoder_t * s, int field_bits, int * out) {
    int halvings = (int) br_get_bits(&s->gb, field_bits);
    if (halvings >= s->nb_block_sizes) return false;
    *out = s->frame_len_bits - halvings;
    return true;
}

/* Moves on to the next block's length. Each block announces the one after it.
 * The first after a reset also sends its own length and the one before. */
static bool read_block_lengths(wma_decoder_t * s) {
    if (s->use_variable_block_len) {
        int field_bits = 1;
        while ((s->nb_block_sizes - 1) >> field_bits) field_bits++;
        if (s->reset_block_lengths) {
            s->reset_block_lengths = false;
            if (!read_block_len_bits(s, field_bits, &s->prev_block_len_bits) ||
                !read_block_len_bits(s, field_bits, &s->block_len_bits)) return false;
        } else {
            s->prev_block_len_bits = s->block_len_bits;
            s->block_len_bits = s->next_block_len_bits;
        }
        if (!read_block_len_bits(s, field_bits, &s->next_block_len_bits)) return false;
    }
    s->block_len = 1 << s->block_len_bits;
    return s->block_pos + s->block_len <= s->frame_len;
}

static bool read_total_gain(wma_decoder_t * s, int * total_gain) {
    int part;
    *total_gain = 1;
    do {
        if (br_bits_left(&s->gb) < 7) return false;
        part = (int) br_get_bits(&s->gb, 7);
        *total_gain += part;
    } while (part == 127);
    return true;
}

/* Bits of a coefficient sent in full. */
static int escape_bits_for_gain(int total_gain) {
    if (total_gain < 15) return 13;
    if (total_gain < 32) return 12;
    if (total_gain < 40) return 11;
    if (total_gain < 45) return 10;
    return 9;
}

/* Which high bands are noise, and how loud. Their coefficients are not sent. */
static bool read_noise_bands(wma_decoder_t * s, int bsize, int nb_coefs[MAX_CHANNELS]) {
    int bands = s->exponent_high_sizes[bsize];
    for (int ch = 0; ch < s->channels; ch++) {
        if (!s->channel_coded[ch]) continue;
        for (int i = 0; i < bands; i++) {
            s->high_band_coded[ch][i] = br_get_bits1(&s->gb);
            if (s->high_band_coded[ch][i]) nb_coefs[ch] -= s->exponent_high_bands[bsize][i];
        }
    }
    for (int ch = 0; ch < s->channels; ch++) {
        if (!s->channel_coded[ch]) continue;
        bool first = true;
        int gain = 0;
        for (int i = 0; i < bands; i++) {
            if (!s->high_band_coded[ch][i]) continue;
            if (first) {
                gain = (int) br_get_bits(&s->gb, 7) - 19;
                first = false;
            } else {
                int code = huff_decode(&s->hgain_vlc, &s->gb);
                if (code < 0) return false;
                gain += code - HGAIN_CODE_BIAS;
            }
            s->high_band_values[ch][i] = gain;
        }
    }
    return true;
}

/* Reads the coefficients of one channel. The end-of-block code may be left out
 * when they fill the block. */
static bool read_coefs(wma_decoder_t * s, const coef_vlc_ctx_t * vlc, float * ptr, int num_coefs, int escape_bits) {
    bitreader_t * gb = &s->gb;
    memset(ptr, 0, (size_t) s->block_len * sizeof(float));
    const unsigned int coef_mask = (unsigned int) s->block_len - 1;
    int offset = 0;
    for (; offset < num_coefs; offset++) {
        int code = huff_decode(&vlc->tree, gb);
        if (code < 0) return false;
        if (code > 1) {
            offset += vlc->run_table[code];
            int sign_bit = br_get_bits1(gb);
            float level = vlc->level_table[code];
            ptr[(unsigned) offset & coef_mask] = sign_bit ? level : -level;
        } else if (code == 1) {
            break; /* end of block */
        } else {
            int level = (int) br_get_bits(gb, escape_bits);
            offset += (int) br_get_bits(gb, s->frame_len_bits);
            int sign_bit = br_get_bits1(gb);
            ptr[(unsigned) offset & coef_mask] = sign_bit ? (float) level : -(float) level;
        }
    }
    return offset <= num_coefs;
}

/* ---- Scaling ---- */

static float next_noise(wma_decoder_t * s) {
    float noise = s->noise_table[s->noise_index];
    s->noise_index = (s->noise_index + 1) & (NOISE_TAB_SIZE - 1);
    return noise;
}

/* Exponents may come from a block of another size: coefficient i of a block of
 * size index bsize uses exponent (i << bsize) >> esize. */
static void scale_plain(wma_decoder_t * s, int ch, int bsize, int nb_coefs, float mult) {
    const float * exponents = s->exponents[ch];
    const float * in = s->coefs1[ch];
    float * out = s->coefs[ch];
    int esize = s->exponents_bsize[ch];
    int start = s->coefs_start;
    memset(out, 0, (size_t) s->block_len * sizeof(float));
    for (int i = 0; i < nb_coefs; i++)
        out[start + i] = in[i] * exponents[((start + i) << bsize) >> esize] * mult;
}

/* As above, with noise under the coefficients and in place of missing bands. */
static void scale_with_noise(wma_decoder_t * s, int ch, int bsize, float mult, float mdct_norm) {
    const float * exponents = s->exponents[ch];
    const float * in = s->coefs1[ch];
    float * out = s->coefs[ch];
    int esize = s->exponents_bsize[ch];
    int bands = s->exponent_high_sizes[bsize];
    const int * band_len = s->exponent_high_bands[bsize];

    /* Below the first coefficient. */
    for (int i = 0; i < s->coefs_start; i++) *out++ = next_noise(s) * exponents[(i << bsize) >> esize] * mult;

    /* Envelope power of each noise band. */
    float power[HIGH_BAND_MAX_SIZE];
    int last_noise_band = 0;
    const float * envelope = exponents + ((s->high_band_start[bsize] << bsize) >> esize);
    for (int j = 0; j < bands; j++) {
        int n = band_len[j];
        if (s->high_band_coded[ch][j]) {
            float sum = 0;
            for (int i = 0; i < n; i++) {
                float v = envelope[(i << bsize) >> esize];
                sum += v * v;
            }
            power[j] = sum / (float) n;
            last_noise_band = j;
        }
        envelope += (n << bsize) >> esize;
    }

    /* The low band (j = -1), then the high bands. */
    envelope = exponents + ((s->coefs_start << bsize) >> esize);
    for (int j = -1; j < bands; j++) {
        int n = j < 0 ? s->high_band_start[bsize] - s->coefs_start : band_len[j];
        if (j >= 0 && s->high_band_coded[ch][j]) {
            float noise_mult = sqrtf(power[j] / power[last_noise_band]);
            noise_mult *= powf(10.0f, (float) s->high_band_values[ch][j] * 0.05f);
            noise_mult /= (s->max_exponent[ch] * s->noise_mult);
            noise_mult *= mdct_norm;
            for (int i = 0; i < n; i++) *out++ = next_noise(s) * envelope[(i << bsize) >> esize] * noise_mult;
        } else {
            for (int i = 0; i < n; i++) *out++ = (*in++ + next_noise(s)) * envelope[(i << bsize) >> esize] * mult;
        }
        envelope += (n << bsize) >> esize;
    }

    /* Above the last coefficient, at the level of the last exponent. */
    mult *= envelope[(-(1 << bsize)) >> esize];
    for (int i = s->coefs_end[bsize]; i < s->block_len; i++) *out++ = next_noise(s) * mult;
}

/* Left and right from their sum and difference. */
static void undo_ms_stereo(wma_decoder_t * s) {
    if (!s->channel_coded[0]) {
        memset(s->coefs[0], 0, (size_t) s->block_len * sizeof(float));
        s->channel_coded[0] = true;
    }
    for (int i = 0; i < s->block_len; i++) {
        float a = s->coefs[0][i], b = s->coefs[1][i];
        s->coefs[0][i] = a + b;
        s->coefs[1][i] = a - b;
    }
}

/* ---- Synthesis ---- */

static void vec_fmul_add(float * dst, const float * a, const float * b, const float * c, int n) {
    for (int i = 0; i < n; i++) dst[i] = a[i] * b[i] + c[i];
}

static void vec_fmul_reverse(float * dst, const float * a, const float * b, int n) {
    for (int i = 0; i < n; i++) dst[i] = a[i] * b[n - 1 - i];
}

/* Adds the block to the overlap at out. Its slopes match the shorter of itself
 * and the neighbour on each side. */
static void window_overlap_add(const wma_decoder_t * s, float * out) {
    const float * in = s->output;
    int block_len, bsize, n;

    if (s->block_len_bits <= s->prev_block_len_bits) {
        block_len = s->block_len;
        bsize = wma_bsize(s, s->block_len_bits);
        vec_fmul_add(out, in, s->windows[bsize], out, block_len);
    } else {
        block_len = 1 << s->prev_block_len_bits;
        n = (s->block_len - block_len) / 2;
        bsize = wma_bsize(s, s->prev_block_len_bits);
        vec_fmul_add(out + n, in + n, s->windows[bsize], out + n, block_len);
        memcpy(out + n + block_len, in + n + block_len, (size_t) n * sizeof(float));
    }

    out += s->block_len;
    in += s->block_len;

    if (s->block_len_bits <= s->next_block_len_bits) {
        block_len = s->block_len;
        bsize = wma_bsize(s, s->block_len_bits);
        vec_fmul_reverse(out, in, s->windows[bsize], block_len);
    } else {
        block_len = 1 << s->next_block_len_bits;
        n = (s->block_len - block_len) / 2;
        bsize = wma_bsize(s, s->next_block_len_bits);
        memcpy(out, in, (size_t) n * sizeof(float));
        vec_fmul_reverse(out + n, in + n, s->windows[bsize], block_len);
        memset(out + n + block_len, 0, (size_t) n * sizeof(float));
    }
}

static void synthesize_block(wma_decoder_t * s) {
    const imdct_tab_t * imdct = &s->imdct[wma_bsize(s, s->block_len_bits)];
    int index = s->frame_len / 2 + s->block_pos - s->block_len / 2;
    for (int ch = 0; ch < s->channels; ch++) {
        /* An uncoded second channel in sum/difference stereo equals the first. */
        if (s->channel_coded[ch]) wma_imdct(imdct, s->coefs[ch], s->output);
        else if (!(s->ms_stereo && ch == 1)) memset(s->output, 0, sizeof(s->output));
        window_overlap_add(s, &s->frame_out[ch][index]);
    }
}

/* Everything between the coded flags and synthesis. */
static bool read_spectrum(wma_decoder_t * s) {
    int bsize = wma_bsize(s, s->block_len_bits);
    int total_gain;
    if (!read_total_gain(s, &total_gain)) return false;

    int nb_coefs[MAX_CHANNELS];
    for (int ch = 0; ch < MAX_CHANNELS; ch++) nb_coefs[ch] = s->coefs_end[bsize] - s->coefs_start;
    if (s->use_noise_coding && !read_noise_bands(s, bsize, nb_coefs)) return false;
    if (!read_exponents(s)) return false;

    for (int ch = 0; ch < s->channels; ch++) {
        /* The difference channel has less energy, and codes of its own. */
        const coef_vlc_ctx_t * vlc = &s->coef_vlc[ch == 1 && s->ms_stereo];
        if (s->channel_coded[ch] &&
            !read_coefs(s, vlc, s->coefs1[ch], nb_coefs[ch], escape_bits_for_gain(total_gain))) return false;
        if (s->version == 1 && s->channels >= 2) br_align(&s->gb);
    }

    int half = s->block_len / 2;
    float mdct_norm = 1.0f / (float) half;
    if (s->version == 1) mdct_norm *= sqrtf((float) half);
    for (int ch = 0; ch < s->channels; ch++) {
        if (!s->channel_coded[ch]) continue;
        float mult = powf(10.0f, (float) total_gain * 0.05f) / s->max_exponent[ch];
        mult *= mdct_norm;
        if (s->use_noise_coding) scale_with_noise(s, ch, bsize, mult, mdct_norm);
        else scale_plain(s, ch, bsize, nb_coefs[ch], mult);
    }
    if (s->ms_stereo && s->channel_coded[1]) undo_ms_stereo(s);
    return true;
}

static bool decode_block(wma_decoder_t * s) {
    if (!read_block_lengths(s)) return false;
    if (s->channels == 2) s->ms_stereo = br_get_bits1(&s->gb);
    bool any_coded = false;
    for (int ch = 0; ch < s->channels; ch++) {
        s->channel_coded[ch] = br_get_bits1(&s->gb);
        any_coded |= s->channel_coded[ch];
    }
    if (any_coded && !read_spectrum(s)) return false;
    synthesize_block(s);
    s->block_pos += s->block_len;
    return true;
}

void wma_output_frame(const wma_decoder_t * s, int16_t * pcm_out) {
    for (int ch = 0; ch < s->channels; ch++) {
        for (int i = 0; i < s->frame_len; i++) {
            long v = lrintf(s->frame_out[ch][i]);
            if (v > INT16_MAX) v = INT16_MAX;
            else if (v < INT16_MIN) v = INT16_MIN;
            pcm_out[i * s->channels + ch] = (int16_t) v;
        }
    }
}

bool wma_decode_frame(wma_decoder_t * s, int16_t * pcm_out) {
    s->block_pos = 0;
    while (s->block_pos < s->frame_len)
        if (!decode_block(s)) return false;
    wma_output_frame(s, pcm_out);
    for (int ch = 0; ch < s->channels; ch++)
        memmove(s->frame_out[ch], s->frame_out[ch] + s->frame_len, (size_t) s->frame_len * sizeof(float));
    return true;
}
