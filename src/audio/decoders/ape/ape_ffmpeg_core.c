/*
 * Monkey's Audio lossless audio decoder
 * Copyright (c) 2007 Benjamin Zores <ben@geexbox.org>
 *  based upon libdemac from Dave Chapman.
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

// libavcodec/apedec.c from FFmpeg (commit 73a7c790f), outside libavcodec. The
// entropy decoders, predictors and filters are FFmpeg's; where this file
// departs from them, a comment at that spot says how.

#include "ape_ffmpeg_core.h"
#include "src/core/text/zip_reader.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define MAX_CHANNELS 2

#define APE_FRAMECODE_MONO_SILENCE 1
#define APE_FRAMECODE_STEREO_SILENCE 3
#define APE_FRAMECODE_PSEUDO_STEREO 4

#define HISTORY_SIZE 512
#define PREDICTOR_ORDER 8
// Total size of all predictor histories
#define PREDICTOR_SIZE 50

#define YDELAYA (18 + PREDICTOR_ORDER * 4)
#define YDELAYB (18 + PREDICTOR_ORDER * 3)
#define XDELAYA (18 + PREDICTOR_ORDER * 2)
#define XDELAYB (18 + PREDICTOR_ORDER)

#define YADAPTCOEFFSA 18
#define XADAPTCOEFFSA 14
#define YADAPTCOEFFSB 10
#define XADAPTCOEFFSB 5

#define COMPRESSION_LEVEL_FAST 1000
#define COMPRESSION_LEVEL_NORMAL 2000
#define COMPRESSION_LEVEL_HIGH 3000
#define COMPRESSION_LEVEL_EXTRA_HIGH 4000
#define COMPRESSION_LEVEL_INSANE 5000

#define APE_FILTER_LEVELS 3

// The hot loops are written once and built once per rounding, each in a function
// of its own: together in one they run out of registers on the R1.
#define ALWAYS_INLINE inline __attribute__((always_inline))
#define NOINLINE __attribute__((noinline))

#define FFMIN(a, b) ((a) > (b) ? (b) : (a))
#define FFMAX(a, b) ((a) > (b) ? (a) : (b))
#define FFABSU(a) ((a) <= 0 ? -(unsigned)(a) : (unsigned)(a))
#define FFALIGN(x, a) (((x) + (a)-1) & ~((a)-1))

// The bit reader's widest single read.
#define MIN_CACHE_BITS 25

// Filter orders depending on compression level
static const uint16_t ape_filter_orders[5][APE_FILTER_LEVELS] = {
	{0, 0, 0}, {16, 0, 0}, {64, 0, 0}, {32, 256, 0}, {16, 256, 1280}};

// Filter fraction bits depending on compression level
static const uint8_t ape_filter_fracbits[5][APE_FILTER_LEVELS] = {
	{0, 0, 0}, {11, 0, 0}, {11, 0, 0}, {10, 13, 0}, {11, 13, 15}};

// Filters applied to the decoded data
typedef struct APEFilter {
	int16_t *coeffs;		// actual coefficients used in filtering
	int16_t *adaptcoeffs;	// adaptive filter coefficients used for correcting of actual filter coefficients
	int16_t *historybuffer; // filter memory
	int16_t *delay;			// filtered values

	uint32_t avg;
} APEFilter;

typedef struct APERice {
	uint32_t k;
	uint32_t ksum;
} APERice;

typedef struct APERangecoder {
	uint32_t low;		 // low end of interval
	uint32_t range;		 // length of interval
	uint32_t help;		 // bytes_to_follow resp. intermediate value
	unsigned int buffer; // buffer for input/output
} APERangecoder;

// Filter histories
typedef struct APEPredictor {
	int32_t *buf;

	int32_t lastA[2];

	int32_t filterA[2];
	int32_t filterB[2];

	uint32_t coeffsA[2][4]; // adaption coefficients
	uint32_t coeffsB[2][5]; // adaption coefficients
	int32_t historybuffer[HISTORY_SIZE + PREDICTOR_SIZE];

	unsigned int sample_pos;
} APEPredictor;

typedef struct APEPredictor64 {
	int64_t *buf;

	int64_t lastA[2];

	int64_t filterA[2];
	int64_t filterB[2];

	uint64_t coeffsA[2][4]; // adaption coefficients
	uint64_t coeffsB[2][5]; // adaption coefficients
	int64_t historybuffer[HISTORY_SIZE + PREDICTOR_SIZE];
} APEPredictor64;

// What turns entropy-decoded values into samples from version 3.95 on. The
// filters also serve older versions.
typedef struct APESynth {
	int16_t *filterbuf[APE_FILTER_LEVELS];	 // filter memory
	APEFilter filters[APE_FILTER_LEVELS][2]; // filters used for reconstruction
	APEPredictor64 predictor64;				 // 64bit predictor used for final reconstruction
} APESynth;

// How 24-bit files round. Some interim versions of Monkey's Audio did it in 64
// bits, the others wrap around at 32. The file does not say which: only the
// frame CRC tells, and only in a frame loud enough for the two to differ.
enum { ROUND_32, ROUND_64, ROUND_COUNT, ROUND_UNKNOWN = ROUND_COUNT };

// A big-endian bit reader over a whole frame, for files before 3.90. Reads past
// the end return zeros, like libavcodec's padded reader.
typedef struct GetBitContext {
	const uint8_t *buffer;
	int size_in_bits;
	int index;
} GetBitContext;

typedef struct APEContext {
	int channels;
	int samples; // samples left to decode in current frame
	int bps;

	int fileversion;	   // codec version, very important in decoding process
	int compression_level; // compression levels
	int fset;			   // which filter set to use (calculated from compression level)
	int flags;			   // global decoder flags

	uint32_t CRC;	// signalled frame CRC
	int frameflags; // frame flags
	APEPredictor predictor; // predictor used for final reconstruction
	APESynth *synth;		// the one in use, of synths

	int32_t *decoded_buffer;
	int decoded_size;
	int32_t *decoded[MAX_CHANNELS]; // decoded data for each channel

	APERangecoder rc; // rangecoder used to decode actual values
	APERice riceX;	  // rice code parameters for the second channel
	APERice riceY;	  // rice code parameters for the first channel
	GetBitContext gb;

	const uint8_t *data_end; // frame data end
	const uint8_t *ptr;		 // current position in frame data
	ape_refill_fn refill;
	void *refill_arg;

	int error;

	int file_rounding; // ROUND_UNKNOWN until a CRC settles it
	int rounding;	   // the one in use
	bool detect;	   // set diverged where the other rounding would differ
	bool diverged;

	// While the rounding is unknown. After the first difference in a frame, the
	// rest of it is decoded with both, or until one is ruled out.
	APESynth synths[ROUND_COUNT];
	int32_t *second_buffer; // room for the ROUND_64 samples
	int second_size;
	bool split;
	bool ruled_out[ROUND_COUNT];
	uint32_t frame_crc[ROUND_COUNT];
	uint64_t roughness[ROUND_COUNT];

	void (*entropy_decode_mono)(struct APEContext *ctx, int blockstodecode);
	void (*entropy_decode_stereo)(struct APEContext *ctx, int blockstodecode);
	void (*predictor_decode_mono)(struct APEContext *ctx, int count);
	void (*predictor_decode_stereo)(struct APEContext *ctx, int count);
} APEContext;

struct ape_core {
	APEContext s;
};

// ---------------------------------------------------------------------------
// Byte and bit reading
// ---------------------------------------------------------------------------

void ape_core_swap_words(uint8_t *buf, uint32_t bytes) {
	for (uint32_t i = 0; i + 4 <= bytes; i += 4) {
		uint8_t a = buf[i], b = buf[i + 1];
		buf[i] = buf[i + 3];
		buf[i + 1] = buf[i + 2];
		buf[i + 2] = b;
		buf[i + 3] = a;
	}
}

// At least `n` bytes ahead of ptr, asking the refill callback while short.
static int ensure_bytes(APEContext *ctx, int n) {
	while (ctx->data_end - ctx->ptr < n) {
		if (!ctx->refill || !ctx->refill((ape_core_t *)ctx, ctx->refill_arg)) {
			return 0;
		}
	}
	return 1;
}

static inline int next_byte(APEContext *ctx) {
	if (ctx->ptr >= ctx->data_end && !ensure_bytes(ctx, 1)) {
		ctx->error = 1;
		return 0;
	}
	return *ctx->ptr++;
}

static inline uint32_t next_be32(APEContext *ctx) {
	uint32_t v = (uint32_t)ctx->ptr[0] << 24 | (uint32_t)ctx->ptr[1] << 16 | (uint32_t)ctx->ptr[2] << 8 | ctx->ptr[3];
	ctx->ptr += 4;
	return v;
}

static void init_get_bits8(GetBitContext *gb, const uint8_t *buf, int bytes) {
	if (bytes < 0 || bytes > INT_MAX / 8) {
		bytes = 0;
	}
	gb->buffer = buf;
	gb->size_in_bits = bytes * 8;
	gb->index = 0;
}

static inline int get_bits_left(const GetBitContext *gb) { return gb->size_in_bits - gb->index; }

static inline unsigned get_bits1(GetBitContext *gb) {
	int i = gb->index;
	if (i >= gb->size_in_bits) {
		return 0;
	}
	gb->index = i + 1;
	return (gb->buffer[i >> 3] >> (7 - (i & 7))) & 1;
}

static inline unsigned get_bits(GetBitContext *gb, int n) {
	unsigned v = 0;
	while (n-- > 0) {
		v = (v << 1) | get_bits1(gb);
	}
	return v;
}

static inline unsigned get_bits_long(GetBitContext *gb, int n) { return get_bits(gb, n); }

static inline void skip_bits_long(GetBitContext *gb, int n) {
	int64_t i = (int64_t)gb->index + n;
	gb->index = i > gb->size_in_bits ? gb->size_in_bits : (i < 0 ? 0 : (int)i);
}

static inline int get_unary(GetBitContext *gb, int stop, int len) {
	int i;

	for (i = 0; i < len && (int)get_bits1(gb) != stop; i++)
		;
	return i;
}

static inline int ape_log2(unsigned v) {
	int n = 0;
	while (v >>= 1) {
		n++;
	}
	return n;
}

static inline int16_t clip_int16(int a) {
	if ((a + 0x8000U) & ~0xFFFF) {
		return (int16_t)((a >> 31) ^ 0x7FFF);
	}
	return (int16_t)a;
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

static void ape_apply_filters(APEContext *ctx, int32_t *decoded0, int32_t *decoded1, int count);

static void entropy_decode_mono_0000(APEContext *ctx, int blockstodecode);
static void entropy_decode_stereo_0000(APEContext *ctx, int blockstodecode);
static void entropy_decode_mono_3860(APEContext *ctx, int blockstodecode);
static void entropy_decode_stereo_3860(APEContext *ctx, int blockstodecode);
static void entropy_decode_mono_3900(APEContext *ctx, int blockstodecode);
static void entropy_decode_stereo_3900(APEContext *ctx, int blockstodecode);
static void entropy_decode_stereo_3930(APEContext *ctx, int blockstodecode);
static void entropy_decode_mono_3990(APEContext *ctx, int blockstodecode);
static void entropy_decode_stereo_3990(APEContext *ctx, int blockstodecode);

static void predictor_decode_mono_3800(APEContext *ctx, int count);
static void predictor_decode_stereo_3800(APEContext *ctx, int count);
static void predictor_decode_mono_3930(APEContext *ctx, int count);
static void predictor_decode_stereo_3930(APEContext *ctx, int count);
static void predictor_decode_mono_3950(APEContext *ctx, int count);
static void predictor_decode_stereo_3950(APEContext *ctx, int count);
static void predictor_decode_mono_3950_32(APEContext *ctx, int count);
static void predictor_decode_stereo_3950_32(APEContext *ctx, int count);

void ape_core_free(ape_core_t *core) {
	if (!core) {
		return;
	}
	APEContext *s = &core->s;
	for (int r = 0; r < ROUND_COUNT; r++) {
		for (int i = 0; i < APE_FILTER_LEVELS; i++) {
			free(s->synths[r].filterbuf[i]);
		}
	}
	free(s->decoded_buffer);
	free(s->second_buffer);
	free(core);
}

static size_t filterbuf_bytes(const APEContext *s, int level) {
	return ((size_t)ape_filter_orders[s->fset][level] * 3 + HISTORY_SIZE) * 2 * sizeof(int16_t);
}

static bool alloc_filters(const APEContext *s, APESynth *y) {
	for (int i = 0; i < APE_FILTER_LEVELS && ape_filter_orders[s->fset][i]; i++) {
		if (!(y->filterbuf[i] = malloc(filterbuf_bytes(s, i))))
			return false;
	}
	return true;
}

ape_core_t *ape_core_new(int fileversion, int compression, int flags, int bps, int channels) {
	if (fileversion < 3800 || fileversion > 3990 || channels < 1 || channels > MAX_CHANNELS) {
		return NULL;
	}
	if (compression % 1000 || compression > COMPRESSION_LEVEL_INSANE || !compression ||
		(fileversion < 3930 && compression == COMPRESSION_LEVEL_INSANE)) {
		return NULL;
	}

	ape_core_t *core = calloc(1, sizeof(*core));
	if (!core) {
		return NULL;
	}
	APEContext *s = &core->s;

	if (bps != 8 && bps != 16 && bps != 24) {
		free(core);
		return NULL;
	}
	s->bps = bps;
	s->channels = channels;
	s->fileversion = fileversion;
	s->compression_level = compression;
	s->flags = flags;

	s->fset = s->compression_level / 1000 - 1;
	s->synth = &s->synths[ROUND_32];
	s->file_rounding = bps == 24 && fileversion >= 3950 ? ROUND_UNKNOWN : ROUND_32;
	if (!alloc_filters(s, &s->synths[ROUND_32]) ||
		(s->file_rounding == ROUND_UNKNOWN && !alloc_filters(s, &s->synths[ROUND_64]))) {
		ape_core_free(core);
		return NULL;
	}

	if (s->fileversion < 3860) {
		s->entropy_decode_mono = entropy_decode_mono_0000;
		s->entropy_decode_stereo = entropy_decode_stereo_0000;
	} else if (s->fileversion < 3900) {
		s->entropy_decode_mono = entropy_decode_mono_3860;
		s->entropy_decode_stereo = entropy_decode_stereo_3860;
	} else if (s->fileversion < 3930) {
		s->entropy_decode_mono = entropy_decode_mono_3900;
		s->entropy_decode_stereo = entropy_decode_stereo_3900;
	} else if (s->fileversion < 3990) {
		s->entropy_decode_mono = entropy_decode_mono_3900;
		s->entropy_decode_stereo = entropy_decode_stereo_3930;
	} else {
		s->entropy_decode_mono = entropy_decode_mono_3990;
		s->entropy_decode_stereo = entropy_decode_stereo_3990;
	}

	if (s->fileversion < 3930) {
		s->predictor_decode_mono = predictor_decode_mono_3800;
		s->predictor_decode_stereo = predictor_decode_stereo_3800;
	} else if (s->fileversion < 3950) {
		s->predictor_decode_mono = predictor_decode_mono_3930;
		s->predictor_decode_stereo = predictor_decode_stereo_3930;
	} else {
		// 8 and 16 bit streams never need more than 32 bits; 24 bit may
		bool wide = s->bps == 24;
		s->predictor_decode_mono = wide ? predictor_decode_mono_3950 : predictor_decode_mono_3950_32;
		s->predictor_decode_stereo = wide ? predictor_decode_stereo_3950 : predictor_decode_stereo_3950_32;
	}

	return core;
}

bool ape_core_whole_frames(const ape_core_t *core) { return core->s.fileversion < 3930; }

void ape_core_window(const ape_core_t *core, const uint8_t **ptr, const uint8_t **end) {
	*ptr = core->s.ptr;
	*end = core->s.data_end;
}

void ape_core_set_window(ape_core_t *core, const uint8_t *ptr, const uint8_t *end) {
	core->s.ptr = ptr;
	core->s.data_end = end;
}

// ---------------------------------------------------------------------------
// Range decoding
// ---------------------------------------------------------------------------

#define CODE_BITS 32
#define TOP_VALUE ((unsigned int)1 << (CODE_BITS - 1))
#define SHIFT_BITS (CODE_BITS - 9)
#define EXTRA_BITS ((CODE_BITS - 2) % 8 + 1)
#define BOTTOM_VALUE (TOP_VALUE >> 8)

// Start the decoder
static inline void range_start_decoding(APEContext *ctx) {
	ctx->rc.buffer = next_byte(ctx);
	ctx->rc.low = ctx->rc.buffer >> (8 - EXTRA_BITS);
	ctx->rc.range = (uint32_t)1 << EXTRA_BITS;
}

// Perform normalization
static inline void range_dec_normalize(APEContext *ctx) {
	while (ctx->rc.range <= BOTTOM_VALUE) {
		ctx->rc.buffer <<= 8;
		if (ctx->ptr < ctx->data_end || ensure_bytes(ctx, 1)) {
			ctx->rc.buffer += *ctx->ptr;
			ctx->ptr++;
		} else {
			ctx->error = 1;
		}
		ctx->rc.low = (ctx->rc.low << 8) | ((ctx->rc.buffer >> 1) & 0xFF);
		ctx->rc.range <<= 8;
	}
}

// Cumulative frequency for the next symbol, without updating: tot_f is the
// total frequency or (code_value)1 << shift.
static inline int range_decode_culfreq(APEContext *ctx, int tot_f) {
	range_dec_normalize(ctx);
	ctx->rc.help = ctx->rc.range / tot_f;
	return ctx->rc.low / ctx->rc.help;
}

// Decode value with given size in bits
static inline int range_decode_culshift(APEContext *ctx, int shift) {
	range_dec_normalize(ctx);
	ctx->rc.help = ctx->rc.range >> shift;
	return ctx->rc.low / ctx->rc.help;
}

// Update decoding state: sy_f the interval length (frequency of the symbol),
// lt_f the lower end (frequency sum of < symbols)
static inline void range_decode_update(APEContext *ctx, int sy_f, int lt_f) {
	ctx->rc.low -= ctx->rc.help * lt_f;
	ctx->rc.range = ctx->rc.help * sy_f;
}

// Decode n bits (n <= 16) without modelling
static inline int range_decode_bits(APEContext *ctx, int n) {
	int sym = range_decode_culshift(ctx, n);
	range_decode_update(ctx, 1, sym);
	return sym;
}

#define MODEL_ELEMENTS 64

// Fixed probabilities for symbols in Monkey Audio version 3.97
static const uint16_t counts_3970[22] = {
	0,	   14824, 28224, 39348, 47855, 53994, 58171, 60926, 62682, 63786, 64463,
	64878, 65126, 65276, 65365, 65419, 65450, 65469, 65480, 65487, 65491, 65493,
};

// Probability ranges for symbols in Monkey Audio version 3.97
static const uint16_t counts_diff_3970[21] = {
	14824, 13400, 11124, 8507, 6139, 4177, 2755, 1756, 1104, 677, 415, 248, 150, 89, 54, 31, 19, 11, 7, 4, 2,
};

// Fixed probabilities for symbols in Monkey Audio version 3.98
static const uint16_t counts_3980[22] = {
	0,	   19578, 36160, 48417, 56323, 60899, 63265, 64435, 64971, 65232, 65351,
	65416, 65447, 65466, 65476, 65482, 65485, 65488, 65490, 65491, 65492, 65493,
};

// Probability ranges for symbols in Monkey Audio version 3.98
static const uint16_t counts_diff_3980[21] = {
	19578, 16582, 12257, 7906, 4576, 2366, 1170, 536, 261, 119, 65, 31, 19, 10, 6, 3, 3, 2, 1, 1, 1,
};

// Decode symbol: counts is the probability range start position, counts_diff
// the probability range widths.
static inline int range_get_symbol(APEContext *ctx, const uint16_t counts[], const uint16_t counts_diff[]) {
	int symbol, cf;

	cf = range_decode_culshift(ctx, 16);

	if (cf > 65492) {
		symbol = cf - 65535 + 63;
		range_decode_update(ctx, 1, cf);
		if (cf > 65535)
			ctx->error = 1;
		return symbol;
	}
	// figure out the symbol inefficiently; a binary search would be much better
	for (symbol = 0; counts[symbol + 1] <= cf; symbol++)
		;

	range_decode_update(ctx, counts_diff[symbol], counts[symbol]);

	return symbol;
}

static inline void update_rice(APERice *rice, unsigned int x) {
	int lim = rice->k ? (1 << (rice->k + 4)) : 0;
	rice->ksum += ((x + 1) / 2) - ((rice->ksum + 16) >> 5);

	if (rice->ksum < (unsigned)lim)
		rice->k--;
	else if (rice->ksum >= (1u << (rice->k + 5)) && rice->k < 24)
		rice->k++;
}

static inline int get_rice_ook(GetBitContext *gb, int k) {
	unsigned int x;

	x = get_unary(gb, 1, get_bits_left(gb));

	if (k)
		x = (x << k) | get_bits(gb, k);

	return x;
}

static inline int ape_decode_value_3860(APEContext *ctx, GetBitContext *gb, APERice *rice) {
	unsigned int x, overflow;

	overflow = get_unary(gb, 1, get_bits_left(gb));

	if (ctx->fileversion > 3880) {
		while (overflow >= 16) {
			overflow -= 16;
			rice->k += 4;
		}
	}

	if (!rice->k)
		x = overflow;
	else if (rice->k <= MIN_CACHE_BITS) {
		x = (overflow << rice->k) + get_bits(gb, rice->k);
	} else {
		ctx->error = 1;
		return -1;
	}
	rice->ksum += x - ((rice->ksum + 8) >> 4);
	if (rice->ksum < (rice->k ? 1u << (rice->k + 4) : 0))
		rice->k--;
	else if (rice->ksum >= (1u << (rice->k + 5)) && rice->k < 24)
		rice->k++;

	// Convert to signed
	return ((x >> 1) ^ ((x & 1) - 1)) + 1;
}

static inline int ape_decode_value_3900(APEContext *ctx, APERice *rice) {
	unsigned int x, overflow;
	int tmpk;

	overflow = range_get_symbol(ctx, counts_3970, counts_diff_3970);

	if (overflow == (MODEL_ELEMENTS - 1)) {
		tmpk = range_decode_bits(ctx, 5);
		overflow = 0;
	} else
		tmpk = (rice->k < 1) ? 0 : rice->k - 1;

	if (tmpk <= 16 || ctx->fileversion < 3910) {
		if (tmpk > 23) {
			ctx->error = 1; // FFmpeg passes the value on; here it ends the frame
			return -1;
		}
		x = range_decode_bits(ctx, tmpk);
	} else if (tmpk <= 31) {
		x = range_decode_bits(ctx, 16);
		x |= ((unsigned)range_decode_bits(ctx, tmpk - 16) << 16);
	} else {
		ctx->error = 1;
		return -1;
	}
	x += overflow << tmpk;

	update_rice(rice, x);

	// Convert to signed
	return ((x >> 1) ^ ((x & 1) - 1)) + 1;
}

static inline int ape_decode_value_3990(APEContext *ctx, APERice *rice) {
	unsigned int x, overflow, pivot;
	int base;

	pivot = FFMAX(rice->ksum >> 5, 1);

	overflow = range_get_symbol(ctx, counts_3980, counts_diff_3980);

	if (overflow == (MODEL_ELEMENTS - 1)) {
		overflow = (unsigned)range_decode_bits(ctx, 16) << 16;
		overflow |= range_decode_bits(ctx, 16);
	}

	if (pivot < 0x10000) {
		base = range_decode_culfreq(ctx, pivot);
		range_decode_update(ctx, 1, base);
	} else {
		int base_hi = pivot, base_lo;
		int bbits = 0;

		while (base_hi & ~0xFFFF) {
			base_hi >>= 1;
			bbits++;
		}
		base_hi = range_decode_culfreq(ctx, base_hi + 1);
		range_decode_update(ctx, 1, base_hi);
		base_lo = range_decode_culfreq(ctx, 1 << bbits);
		range_decode_update(ctx, 1, base_lo);

		base = (base_hi << bbits) + base_lo;
	}

	x = base + overflow * pivot;

	update_rice(rice, x);

	// Convert to signed
	return ((x >> 1) ^ ((x & 1) - 1)) + 1;
}

static int get_k(int ksum) { return ape_log2(ksum) + !!ksum; }

static void decode_array_0000(APEContext *ctx, GetBitContext *gb, int32_t *out, APERice *rice, int blockstodecode) {
	int i;
	unsigned ksummax, ksummin;

	(void)gb;
	rice->ksum = 0;
	for (i = 0; i < FFMIN(blockstodecode, 5); i++) {
		out[i] = get_rice_ook(&ctx->gb, 10);
		rice->ksum += out[i];
	}

	if (blockstodecode <= 5)
		goto end;

	rice->k = get_k(rice->ksum / 10);
	if (rice->k >= 24) {
		ctx->error = 1;
		return;
	}
	for (; i < FFMIN(blockstodecode, 64); i++) {
		out[i] = get_rice_ook(&ctx->gb, rice->k);
		rice->ksum += out[i];
		rice->k = get_k(rice->ksum / ((i + 1) * 2));
		if (rice->k >= 24) {
			ctx->error = 1;
			return;
		}
	}

	if (blockstodecode <= 64)
		goto end;

	rice->k = get_k(rice->ksum >> 7);
	if (rice->k > 24) {
		ctx->error = 1;
		return;
	}
	ksummax = 1u << (rice->k + 7);
	ksummin = rice->k ? (1u << (rice->k + 6)) : 0;
	for (; i < blockstodecode; i++) {
		if (get_bits_left(&ctx->gb) < 1) {
			ctx->error = 1;
			return;
		}
		out[i] = get_rice_ook(&ctx->gb, rice->k);
		rice->ksum += out[i] - (unsigned)out[i - 64];
		while (rice->ksum < ksummin) {
			rice->k--;
			ksummin = rice->k ? ksummin >> 1 : 0;
			ksummax >>= 1;
		}
		while (rice->ksum >= ksummax) {
			rice->k++;
			if (rice->k > 24) {
				ctx->error = 1;
				return;
			}
			ksummax <<= 1;
			ksummin = ksummin ? ksummin << 1 : 128;
		}
	}

end:
	for (i = 0; i < blockstodecode; i++)
		out[i] = ((out[i] >> 1) ^ ((out[i] & 1) - 1)) + 1;
}

static void entropy_decode_mono_0000(APEContext *ctx, int blockstodecode) {
	decode_array_0000(ctx, &ctx->gb, ctx->decoded[0], &ctx->riceY, blockstodecode);
}

static void entropy_decode_stereo_0000(APEContext *ctx, int blockstodecode) {
	decode_array_0000(ctx, &ctx->gb, ctx->decoded[0], &ctx->riceY, blockstodecode);
	decode_array_0000(ctx, &ctx->gb, ctx->decoded[1], &ctx->riceX, blockstodecode);
}

static void entropy_decode_mono_3860(APEContext *ctx, int blockstodecode) {
	int32_t *decoded0 = ctx->decoded[0];

	while (blockstodecode--)
		*decoded0++ = ape_decode_value_3860(ctx, &ctx->gb, &ctx->riceY);
}

static void entropy_decode_stereo_3860(APEContext *ctx, int blockstodecode) {
	int32_t *decoded0 = ctx->decoded[0];
	int32_t *decoded1 = ctx->decoded[1];
	int blocks = blockstodecode;

	while (blockstodecode--)
		*decoded0++ = ape_decode_value_3860(ctx, &ctx->gb, &ctx->riceY);
	while (blocks--)
		*decoded1++ = ape_decode_value_3860(ctx, &ctx->gb, &ctx->riceX);
}

static void entropy_decode_mono_3900(APEContext *ctx, int blockstodecode) {
	int32_t *decoded0 = ctx->decoded[0];

	while (blockstodecode--)
		*decoded0++ = ape_decode_value_3900(ctx, &ctx->riceY);
}

static void entropy_decode_stereo_3900(APEContext *ctx, int blockstodecode) {
	int32_t *decoded0 = ctx->decoded[0];
	int32_t *decoded1 = ctx->decoded[1];
	int blocks = blockstodecode;

	while (blockstodecode--)
		*decoded0++ = ape_decode_value_3900(ctx, &ctx->riceY);
	range_dec_normalize(ctx);
	// because of some implementation peculiarities we need to backpedal here
	ctx->ptr -= 1;
	range_start_decoding(ctx);
	while (blocks--)
		*decoded1++ = ape_decode_value_3900(ctx, &ctx->riceX);
}

static void entropy_decode_stereo_3930(APEContext *ctx, int blockstodecode) {
	int32_t *decoded0 = ctx->decoded[0];
	int32_t *decoded1 = ctx->decoded[1];

	while (blockstodecode--) {
		*decoded0++ = ape_decode_value_3900(ctx, &ctx->riceY);
		*decoded1++ = ape_decode_value_3900(ctx, &ctx->riceX);
	}
}

static void entropy_decode_mono_3990(APEContext *ctx, int blockstodecode) {
	int32_t *decoded0 = ctx->decoded[0];

	while (blockstodecode--)
		*decoded0++ = ape_decode_value_3990(ctx, &ctx->riceY);
}

static void entropy_decode_stereo_3990(APEContext *ctx, int blockstodecode) {
	int32_t *decoded0 = ctx->decoded[0];
	int32_t *decoded1 = ctx->decoded[1];

	while (blockstodecode--) {
		*decoded0++ = ape_decode_value_3990(ctx, &ctx->riceY);
		*decoded1++ = ape_decode_value_3990(ctx, &ctx->riceX);
	}
}

static int init_entropy_decoder(APEContext *ctx) {
	// Read the CRC
	if (ctx->fileversion >= 3900) {
		if (!ensure_bytes(ctx, 6))
			return -1;
		ctx->CRC = next_be32(ctx);
	} else {
		ctx->CRC = get_bits_long(&ctx->gb, 32);
	}

	// Read the frame flags if they exist
	ctx->frameflags = 0;
	if ((ctx->fileversion > 3820) && (ctx->CRC & 0x80000000)) {
		ctx->CRC &= ~0x80000000;

		// Before 3.90 the flags follow the CRC in the bitstream, which is
		// where Monkey's Audio reads them; FFmpeg reads the byte pointer,
		// still at the start of the frame for these versions.
		if (ctx->fileversion >= 3900) {
			if (!ensure_bytes(ctx, 6))
				return -1;
			ctx->frameflags = (int)next_be32(ctx);
		} else {
			ctx->frameflags = (int)get_bits_long(&ctx->gb, 32);
		}
	}

	// Initialize the rice structs
	ctx->riceX.k = 10;
	ctx->riceX.ksum = (1 << ctx->riceX.k) * 16;
	ctx->riceY.k = 10;
	ctx->riceY.ksum = (1 << ctx->riceY.k) * 16;

	if (ctx->fileversion >= 3900) {
		// The first 8 bits of input are ignored.
		ctx->ptr++;

		range_start_decoding(ctx);
	}

	return ctx->error ? -1 : 0;
}

// ---------------------------------------------------------------------------
// Prediction
// ---------------------------------------------------------------------------

static const int32_t initial_coeffs_fast_3320[1] = {
	375,
};

static const int32_t initial_coeffs_a_3800[3] = {
	64,
	115,
	64,
};

static const int32_t initial_coeffs_b_3800[2] = {740, 0};

static const int32_t initial_coeffs_3930[4] = {360, 317, -109, 98};

static const int64_t initial_coeffs_3930_64bit[4] = {360, 317, -109, 98};

static void init_predictor_decoder(APEContext *ctx) {
	APEPredictor *p = &ctx->predictor;
	APEPredictor64 *p64 = &ctx->synth->predictor64;

	// Zero the history buffers
	memset(p->historybuffer, 0, PREDICTOR_SIZE * sizeof(*p->historybuffer));
	memset(p64->historybuffer, 0, PREDICTOR_SIZE * sizeof(*p64->historybuffer));
	p->buf = p->historybuffer;
	p64->buf = p64->historybuffer;

	// Initialize and zero the coefficients
	if (ctx->fileversion < 3930) {
		if (ctx->compression_level == COMPRESSION_LEVEL_FAST) {
			memcpy(p->coeffsA[0], initial_coeffs_fast_3320, sizeof(initial_coeffs_fast_3320));
			memcpy(p->coeffsA[1], initial_coeffs_fast_3320, sizeof(initial_coeffs_fast_3320));
		} else {
			memcpy(p->coeffsA[0], initial_coeffs_a_3800, sizeof(initial_coeffs_a_3800));
			memcpy(p->coeffsA[1], initial_coeffs_a_3800, sizeof(initial_coeffs_a_3800));
		}
	} else {
		memcpy(p->coeffsA[0], initial_coeffs_3930, sizeof(initial_coeffs_3930));
		memcpy(p->coeffsA[1], initial_coeffs_3930, sizeof(initial_coeffs_3930));
		memcpy(p64->coeffsA[0], initial_coeffs_3930_64bit, sizeof(initial_coeffs_3930_64bit));
		memcpy(p64->coeffsA[1], initial_coeffs_3930_64bit, sizeof(initial_coeffs_3930_64bit));
	}
	memset(p->coeffsB, 0, sizeof(p->coeffsB));
	memset(p64->coeffsB, 0, sizeof(p64->coeffsB));
	if (ctx->fileversion < 3930) {
		memcpy(p->coeffsB[0], initial_coeffs_b_3800, sizeof(initial_coeffs_b_3800));
		memcpy(p->coeffsB[1], initial_coeffs_b_3800, sizeof(initial_coeffs_b_3800));
	}

	p->filterA[0] = p->filterA[1] = 0;
	p->filterB[0] = p->filterB[1] = 0;
	p->lastA[0] = p->lastA[1] = 0;

	p64->filterA[0] = p64->filterA[1] = 0;
	p64->filterB[0] = p64->filterB[1] = 0;
	p64->lastA[0] = p64->lastA[1] = 0;

	p->sample_pos = 0;
}

// Get inverse sign of integer (-1 for positive, 1 for negative and 0 for zero)
static inline int APESIGN(int32_t x) { return (x < 0) - (x > 0); }

static inline int filter_fast_3320(APEPredictor *p, const int decoded, const int filter, const int delayA) {
	int32_t predictionA;

	p->buf[delayA] = p->lastA[filter];
	if (p->sample_pos < 3) {
		p->lastA[filter] = decoded;
		p->filterA[filter] = decoded;
		return decoded;
	}

	predictionA = p->buf[delayA] * 2U - p->buf[delayA - 1];
	p->lastA[filter] = decoded + (unsigned)((int32_t)(predictionA * p->coeffsA[filter][0]) >> 9);

	if ((decoded ^ predictionA) > 0)
		p->coeffsA[filter][0]++;
	else
		p->coeffsA[filter][0]--;

	p->filterA[filter] += (unsigned)p->lastA[filter];

	return p->filterA[filter];
}

static inline int filter_3800(APEPredictor *p, const unsigned decoded, const int filter, const int delayA,
							  const int delayB, const int start, const int shift) {
	int32_t predictionA, predictionB, sign;
	int32_t d0, d1, d2, d3, d4;

	p->buf[delayA] = p->lastA[filter];
	p->buf[delayB] = p->filterB[filter];
	if (p->sample_pos < (unsigned)start) {
		predictionA = decoded + p->filterA[filter];
		p->lastA[filter] = decoded;
		p->filterB[filter] = decoded;
		p->filterA[filter] = predictionA;
		return predictionA;
	}
	d2 = p->buf[delayA];
	d1 = (p->buf[delayA] - (unsigned)p->buf[delayA - 1]) * 2;
	d0 = p->buf[delayA] + ((p->buf[delayA - 2] - (unsigned)p->buf[delayA - 1]) * 8);
	d3 = p->buf[delayB] * 2U - p->buf[delayB - 1];
	d4 = p->buf[delayB];

	predictionA = d0 * p->coeffsA[filter][0] + d1 * p->coeffsA[filter][1] + d2 * p->coeffsA[filter][2];

	sign = APESIGN(decoded);
	p->coeffsA[filter][0] += (((d0 >> 30) & 2) - 1) * sign;
	p->coeffsA[filter][1] += (((d1 >> 28) & 8) - 4) * sign;
	p->coeffsA[filter][2] += (((d2 >> 28) & 8) - 4) * sign;

	predictionB = d3 * p->coeffsB[filter][0] - d4 * p->coeffsB[filter][1];
	p->lastA[filter] = decoded + (predictionA >> 11);
	sign = APESIGN(p->lastA[filter]);
	p->coeffsB[filter][0] += (((d3 >> 29) & 4) - 2) * sign;
	p->coeffsB[filter][1] -= (((d4 >> 30) & 2) - 1) * sign;

	p->filterB[filter] = p->lastA[filter] + (unsigned)(predictionB >> shift);
	p->filterA[filter] = p->filterB[filter] + (unsigned)((int)(p->filterA[filter] * 31U) >> 5);

	return p->filterA[filter];
}

static void long_filter_high_3800(int32_t *buffer, int order, int shift, int length) {
	int i, j;
	int32_t dotprod, sign;
	int32_t coeffs[256], delay[256 + 256], *delayp = delay;

	if (order >= length)
		return;

	memset(coeffs, 0, order * sizeof(*coeffs));
	for (i = 0; i < order; i++)
		delay[i] = buffer[i];
	for (i = order; i < length; i++) {
		dotprod = 0;
		sign = APESIGN(buffer[i]);
		if (sign == 1) {
			for (j = 0; j < order; j++) {
				dotprod += delayp[j] * (unsigned)coeffs[j];
				coeffs[j] += (delayp[j] >> 31) | 1;
			}
		} else if (sign == -1) {
			for (j = 0; j < order; j++) {
				dotprod += delayp[j] * (unsigned)coeffs[j];
				coeffs[j] -= (delayp[j] >> 31) | 1;
			}
		} else {
			for (j = 0; j < order; j++) {
				dotprod += delayp[j] * (unsigned)coeffs[j];
			}
		}
		buffer[i] -= (unsigned)(dotprod >> shift);
		delayp++;
		delayp[order - 1] = buffer[i];
		if (delayp - delay == 256) {
			memcpy(delay, delayp, sizeof(*delay) * 256);
			delayp = delay;
		}
	}
}

static void long_filter_ehigh_3830(int32_t *buffer, int length) {
	int i, j;
	int32_t dotprod, sign;
	int32_t delay[8] = {0};
	uint32_t coeffs[8] = {0};

	for (i = 0; i < length; i++) {
		dotprod = 0;
		sign = APESIGN(buffer[i]);
		for (j = 7; j >= 0; j--) {
			dotprod += delay[j] * coeffs[j];
			coeffs[j] += ((delay[j] >> 31) | 1) * sign;
		}
		for (j = 7; j > 0; j--)
			delay[j] = delay[j - 1];
		delay[0] = buffer[i];
		buffer[i] -= (unsigned)(dotprod >> 9);
	}
}

static void predictor_decode_stereo_3800(APEContext *ctx, int count) {
	APEPredictor *p = &ctx->predictor;
	int32_t *decoded0 = ctx->decoded[0];
	int32_t *decoded1 = ctx->decoded[1];
	int start = 4, shift = 10;

	if (ctx->compression_level == COMPRESSION_LEVEL_HIGH) {
		start = 16;
		long_filter_high_3800(decoded0, 16, 9, count);
		long_filter_high_3800(decoded1, 16, 9, count);
	} else if (ctx->compression_level == COMPRESSION_LEVEL_EXTRA_HIGH) {
		int order = 128, shift2 = 11;

		if (ctx->fileversion >= 3830) {
			order <<= 1;
			shift++;
			shift2++;
			long_filter_ehigh_3830(decoded0 + order, count - order);
			long_filter_ehigh_3830(decoded1 + order, count - order);
		}
		start = order;
		long_filter_high_3800(decoded0, order, shift2, count);
		long_filter_high_3800(decoded1, order, shift2, count);
	}

	while (count--) {
		int X = *decoded0, Y = *decoded1;
		if (ctx->compression_level == COMPRESSION_LEVEL_FAST) {
			*decoded0 = filter_fast_3320(p, Y, 0, YDELAYA);
			decoded0++;
			*decoded1 = filter_fast_3320(p, X, 1, XDELAYA);
			decoded1++;
		} else {
			*decoded0 = filter_3800(p, Y, 0, YDELAYA, YDELAYB, start, shift);
			decoded0++;
			*decoded1 = filter_3800(p, X, 1, XDELAYA, XDELAYB, start, shift);
			decoded1++;
		}

		// Combined
		p->buf++;
		p->sample_pos++;

		// Have we filled the history buffer?
		if (p->buf == p->historybuffer + HISTORY_SIZE) {
			memmove(p->historybuffer, p->buf, PREDICTOR_SIZE * sizeof(*p->historybuffer));
			p->buf = p->historybuffer;
		}
	}
}

static void predictor_decode_mono_3800(APEContext *ctx, int count) {
	APEPredictor *p = &ctx->predictor;
	int32_t *decoded0 = ctx->decoded[0];
	int start = 4, shift = 10;

	if (ctx->compression_level == COMPRESSION_LEVEL_HIGH) {
		start = 16;
		long_filter_high_3800(decoded0, 16, 9, count);
	} else if (ctx->compression_level == COMPRESSION_LEVEL_EXTRA_HIGH) {
		int order = 128, shift2 = 11;

		if (ctx->fileversion >= 3830) {
			order <<= 1;
			shift++;
			shift2++;
			long_filter_ehigh_3830(decoded0 + order, count - order);
		}
		start = order;
		long_filter_high_3800(decoded0, order, shift2, count);
	}

	while (count--) {
		if (ctx->compression_level == COMPRESSION_LEVEL_FAST) {
			*decoded0 = filter_fast_3320(p, *decoded0, 0, YDELAYA);
			decoded0++;
		} else {
			*decoded0 = filter_3800(p, *decoded0, 0, YDELAYA, YDELAYB, start, shift);
			decoded0++;
		}

		// Combined
		p->buf++;
		p->sample_pos++;

		// Have we filled the history buffer?
		if (p->buf == p->historybuffer + HISTORY_SIZE) {
			memmove(p->historybuffer, p->buf, PREDICTOR_SIZE * sizeof(*p->historybuffer));
			p->buf = p->historybuffer;
		}
	}
}

static inline int predictor_update_3930(APEPredictor *p, const int decoded, const int filter, const int delayA) {
	int32_t predictionA, sign;
	uint32_t d0, d1, d2, d3;

	p->buf[delayA] = p->lastA[filter];
	d0 = p->buf[delayA];
	d1 = p->buf[delayA] - (unsigned)p->buf[delayA - 1];
	d2 = p->buf[delayA - 1] - (unsigned)p->buf[delayA - 2];
	d3 = p->buf[delayA - 2] - (unsigned)p->buf[delayA - 3];

	predictionA = d0 * p->coeffsA[filter][0] + d1 * p->coeffsA[filter][1] + d2 * p->coeffsA[filter][2] +
				  d3 * p->coeffsA[filter][3];

	p->lastA[filter] = decoded + (predictionA >> 9);
	p->filterA[filter] = p->lastA[filter] + ((int)(p->filterA[filter] * 31U) >> 5);

	sign = APESIGN(decoded);
	p->coeffsA[filter][0] += (((int32_t)d0 < 0) * 2 - 1) * sign;
	p->coeffsA[filter][1] += (((int32_t)d1 < 0) * 2 - 1) * sign;
	p->coeffsA[filter][2] += (((int32_t)d2 < 0) * 2 - 1) * sign;
	p->coeffsA[filter][3] += (((int32_t)d3 < 0) * 2 - 1) * sign;

	return p->filterA[filter];
}

static void predictor_decode_stereo_3930(APEContext *ctx, int count) {
	APEPredictor *p = &ctx->predictor;
	int32_t *decoded0 = ctx->decoded[0];
	int32_t *decoded1 = ctx->decoded[1];

	ape_apply_filters(ctx, ctx->decoded[0], ctx->decoded[1], count);

	while (count--) {
		// Predictor Y
		int Y = *decoded1, X = *decoded0;
		*decoded0 = predictor_update_3930(p, Y, 0, YDELAYA);
		decoded0++;
		*decoded1 = predictor_update_3930(p, X, 1, XDELAYA);
		decoded1++;

		// Combined
		p->buf++;

		// Have we filled the history buffer?
		if (p->buf == p->historybuffer + HISTORY_SIZE) {
			memmove(p->historybuffer, p->buf, PREDICTOR_SIZE * sizeof(*p->historybuffer));
			p->buf = p->historybuffer;
		}
	}
}

static void predictor_decode_mono_3930(APEContext *ctx, int count) {
	APEPredictor *p = &ctx->predictor;
	int32_t *decoded0 = ctx->decoded[0];

	ape_apply_filters(ctx, ctx->decoded[0], NULL, count);

	while (count--) {
		*decoded0 = predictor_update_3930(p, *decoded0, 0, YDELAYA);
		decoded0++;

		p->buf++;

		// Have we filled the history buffer?
		if (p->buf == p->historybuffer + HISTORY_SIZE) {
			memmove(p->historybuffer, p->buf, PREDICTOR_SIZE * sizeof(*p->historybuffer));
			p->buf = p->historybuffer;
		}
	}
}

static ALWAYS_INLINE int predictor_update_filter(APEPredictor64 *p, const int decoded, const int filter, const int delayA,
										  const int delayB, const int adaptA, const int adaptB, bool wide,
										  bool detect, bool *diverged) {
	int64_t predictionA, predictionB;
	int32_t sign;

	p->buf[delayA] = p->lastA[filter];
	p->buf[adaptA] = APESIGN(p->buf[delayA]);
	p->buf[delayA - 1] = p->buf[delayA] - (uint64_t)p->buf[delayA - 1];
	p->buf[adaptA - 1] = APESIGN(p->buf[delayA - 1]);

	predictionA = p->buf[delayA] * p->coeffsA[filter][0] + p->buf[delayA - 1] * p->coeffsA[filter][1] +
				  p->buf[delayA - 2] * p->coeffsA[filter][2] + p->buf[delayA - 3] * p->coeffsA[filter][3];

	// Apply a scaled first-order filter compression
	p->buf[delayB] = p->filterA[filter ^ 1] - ((int64_t)(p->filterB[filter] * 31ULL) >> 5);
	p->buf[adaptB] = APESIGN(p->buf[delayB]);
	p->buf[delayB - 1] = p->buf[delayB] - (uint64_t)p->buf[delayB - 1];
	p->buf[adaptB - 1] = APESIGN(p->buf[delayB - 1]);
	p->filterB[filter] = p->filterA[filter ^ 1];

	predictionB = p->buf[delayB] * p->coeffsB[filter][0] + p->buf[delayB - 1] * p->coeffsB[filter][1] +
				  p->buf[delayB - 2] * p->coeffsB[filter][2] + p->buf[delayB - 3] * p->coeffsB[filter][3] +
				  p->buf[delayB - 4] * p->coeffsB[filter][4];

	int64_t last64 = decoded + ((int64_t)((uint64_t)predictionA + (predictionB >> 1)) >> 10);
	int32_t last32 =
		(int32_t)(decoded +
				  (unsigned)((int32_t)((int64_t)(int32_t)predictionA + ((int64_t)(int32_t)predictionB >> 1)) >> 10));
	p->lastA[filter] = wide ? last64 : last32;
	if (detect)
		*diverged |= last32 != last64;
	p->filterA[filter] = p->lastA[filter] + ((int64_t)(p->filterA[filter] * 31ULL) >> 5);

	sign = APESIGN(decoded);
	p->coeffsA[filter][0] += p->buf[adaptA] * sign;
	p->coeffsA[filter][1] += p->buf[adaptA - 1] * sign;
	p->coeffsA[filter][2] += p->buf[adaptA - 2] * sign;
	p->coeffsA[filter][3] += p->buf[adaptA - 3] * sign;
	p->coeffsB[filter][0] += p->buf[adaptB] * sign;
	p->coeffsB[filter][1] += p->buf[adaptB - 1] * sign;
	p->coeffsB[filter][2] += p->buf[adaptB - 2] * sign;
	p->coeffsB[filter][3] += p->buf[adaptB - 3] * sign;
	p->coeffsB[filter][4] += p->buf[adaptB - 4] * sign;

	return (int)p->filterA[filter];
}

// The 8 and 16 bit predictor on int32. predictor_update_filter keeps only the low
// 32 bits of both predictions, and a valid stream's filterA stays within 17 bits,
// so every other term fits in int32 and the result is the same.
static inline int predictor_update_filter_32(APEPredictor *p, const int decoded, const int filter, const int delayA,
											 const int delayB, const int adaptA, const int adaptB) {
	int32_t predictionA, predictionB, sign;

	p->buf[delayA] = p->lastA[filter];
	p->buf[adaptA] = APESIGN(p->buf[delayA]);
	p->buf[delayA - 1] = p->buf[delayA] - (unsigned)p->buf[delayA - 1];
	p->buf[adaptA - 1] = APESIGN(p->buf[delayA - 1]);

	predictionA = (uint32_t)p->buf[delayA] * p->coeffsA[filter][0] + (uint32_t)p->buf[delayA - 1] * p->coeffsA[filter][1] +
				  (uint32_t)p->buf[delayA - 2] * p->coeffsA[filter][2] + (uint32_t)p->buf[delayA - 3] * p->coeffsA[filter][3];

	// Apply a scaled first-order filter compression
	p->buf[delayB] = p->filterA[filter ^ 1] - ((int32_t)(p->filterB[filter] * 31U) >> 5);
	p->buf[adaptB] = APESIGN(p->buf[delayB]);
	p->buf[delayB - 1] = p->buf[delayB] - (unsigned)p->buf[delayB - 1];
	p->buf[adaptB - 1] = APESIGN(p->buf[delayB - 1]);
	p->filterB[filter] = p->filterA[filter ^ 1];

	predictionB = (uint32_t)p->buf[delayB] * p->coeffsB[filter][0] + (uint32_t)p->buf[delayB - 1] * p->coeffsB[filter][1] +
				  (uint32_t)p->buf[delayB - 2] * p->coeffsB[filter][2] + (uint32_t)p->buf[delayB - 3] * p->coeffsB[filter][3] +
				  (uint32_t)p->buf[delayB - 4] * p->coeffsB[filter][4];

	p->lastA[filter] = decoded + (unsigned)((int32_t)(predictionA + (unsigned)(predictionB >> 1)) >> 10);
	p->filterA[filter] = p->lastA[filter] + ((int32_t)(p->filterA[filter] * 31U) >> 5);

	sign = APESIGN(decoded);
	p->coeffsA[filter][0] += p->buf[adaptA] * sign;
	p->coeffsA[filter][1] += p->buf[adaptA - 1] * sign;
	p->coeffsA[filter][2] += p->buf[adaptA - 2] * sign;
	p->coeffsA[filter][3] += p->buf[adaptA - 3] * sign;
	p->coeffsB[filter][0] += p->buf[adaptB] * sign;
	p->coeffsB[filter][1] += p->buf[adaptB - 1] * sign;
	p->coeffsB[filter][2] += p->buf[adaptB - 2] * sign;
	p->coeffsB[filter][3] += p->buf[adaptB - 3] * sign;
	p->coeffsB[filter][4] += p->buf[adaptB - 4] * sign;

	return p->filterA[filter];
}

static void predictor_decode_stereo_3950_32(APEContext *ctx, int count) {
	APEPredictor *p = &ctx->predictor;
	int32_t *decoded0 = ctx->decoded[0];
	int32_t *decoded1 = ctx->decoded[1];

	ape_apply_filters(ctx, decoded0, decoded1, count);

	while (count--) {
		// Predictor Y
		int32_t a0 = predictor_update_filter_32(p, *decoded0, 0, YDELAYA, YDELAYB, YADAPTCOEFFSA, YADAPTCOEFFSB);
		int32_t a1 = predictor_update_filter_32(p, *decoded1, 1, XDELAYA, XDELAYB, XADAPTCOEFFSA, XADAPTCOEFFSB);
		*decoded0++ = a0;
		*decoded1++ = a1;

		// Combined
		p->buf++;

		// Have we filled the history buffer?
		if (p->buf == p->historybuffer + HISTORY_SIZE) {
			memmove(p->historybuffer, p->buf, PREDICTOR_SIZE * sizeof(*p->historybuffer));
			p->buf = p->historybuffer;
		}
	}
}

static ALWAYS_INLINE void predictor_stereo_3950(APEContext *ctx, int count, bool wide, bool detect) {
	APEPredictor64 *p = &ctx->synth->predictor64;
	int32_t *decoded0 = ctx->decoded[0];
	int32_t *decoded1 = ctx->decoded[1];
	bool diverged = false;

	while (count--) {
		// Predictor Y
		*decoded0 = predictor_update_filter(p, *decoded0, 0, YDELAYA, YDELAYB, YADAPTCOEFFSA, YADAPTCOEFFSB, wide,
											detect, &diverged);
		*decoded1 = predictor_update_filter(p, *decoded1, 1, XDELAYA, XDELAYB, XADAPTCOEFFSA, XADAPTCOEFFSB, wide,
											detect, &diverged);
		decoded0++;
		decoded1++;

		// Combined
		p->buf++;

		// Have we filled the history buffer?
		if (p->buf == p->historybuffer + HISTORY_SIZE) {
			memmove(p->historybuffer, p->buf, PREDICTOR_SIZE * sizeof(*p->historybuffer));
			p->buf = p->historybuffer;
		}
	}
	ctx->diverged |= diverged;
}

static NOINLINE void predictor_stereo_3950_wrap(APEContext *ctx, int count) {
	predictor_stereo_3950(ctx, count, false, false);
}

static NOINLINE void predictor_stereo_3950_detect(APEContext *ctx, int count) {
	predictor_stereo_3950(ctx, count, false, true);
}

static NOINLINE void predictor_stereo_3950_wide(APEContext *ctx, int count) {
	predictor_stereo_3950(ctx, count, true, false);
}

static void predictor_decode_stereo_3950(APEContext *ctx, int count) {
	ape_apply_filters(ctx, ctx->decoded[0], ctx->decoded[1], count);
	if (ctx->rounding == ROUND_64)
		predictor_stereo_3950_wide(ctx, count);
	else if (ctx->detect)
		predictor_stereo_3950_detect(ctx, count);
	else
		predictor_stereo_3950_wrap(ctx, count);
}

static ALWAYS_INLINE void predictor_mono_3950(APEContext *ctx, int count, bool wide, bool detect) {
	APEPredictor64 *p = &ctx->synth->predictor64;
	int32_t *decoded0 = ctx->decoded[0];
	int32_t currentA, A, sign;
	bool diverged = false;

	currentA = (int32_t)p->lastA[0];

	while (count--) {
		A = *decoded0;

		p->buf[YDELAYA] = currentA;
		p->buf[YDELAYA - 1] = p->buf[YDELAYA] - (uint64_t)p->buf[YDELAYA - 1];

		int64_t predictionA = p->buf[YDELAYA] * p->coeffsA[0][0] + p->buf[YDELAYA - 1] * p->coeffsA[0][1] +
							  p->buf[YDELAYA - 2] * p->coeffsA[0][2] + p->buf[YDELAYA - 3] * p->coeffsA[0][3];

		int32_t current64 = (int32_t)(A + (uint64_t)(predictionA >> 10));
		int32_t current32 = (int32_t)(A + (uint64_t)((int32_t)predictionA >> 10));
		currentA = wide ? current64 : current32;
		if (detect)
			diverged |= current32 != current64;

		p->buf[YADAPTCOEFFSA] = APESIGN(p->buf[YDELAYA]);
		p->buf[YADAPTCOEFFSA - 1] = APESIGN(p->buf[YDELAYA - 1]);

		sign = APESIGN(A);
		p->coeffsA[0][0] += p->buf[YADAPTCOEFFSA] * sign;
		p->coeffsA[0][1] += p->buf[YADAPTCOEFFSA - 1] * sign;
		p->coeffsA[0][2] += p->buf[YADAPTCOEFFSA - 2] * sign;
		p->coeffsA[0][3] += p->buf[YADAPTCOEFFSA - 3] * sign;

		p->buf++;

		// Have we filled the history buffer?
		if (p->buf == p->historybuffer + HISTORY_SIZE) {
			memmove(p->historybuffer, p->buf, PREDICTOR_SIZE * sizeof(*p->historybuffer));
			p->buf = p->historybuffer;
		}

		p->filterA[0] = currentA + (uint64_t)((int64_t)(p->filterA[0] * 31U) >> 5);
		*(decoded0++) = (int32_t)p->filterA[0];
	}

	p->lastA[0] = currentA;
	ctx->diverged |= diverged;
}

static NOINLINE void predictor_mono_3950_wrap(APEContext *ctx, int count) {
	predictor_mono_3950(ctx, count, false, false);
}

static NOINLINE void predictor_mono_3950_detect(APEContext *ctx, int count) {
	predictor_mono_3950(ctx, count, false, true);
}

static NOINLINE void predictor_mono_3950_wide(APEContext *ctx, int count) {
	predictor_mono_3950(ctx, count, true, false);
}

static void predictor_decode_mono_3950(APEContext *ctx, int count) {
	ape_apply_filters(ctx, ctx->decoded[0], NULL, count);
	if (ctx->rounding == ROUND_64)
		predictor_mono_3950_wide(ctx, count);
	else if (ctx->detect)
		predictor_mono_3950_detect(ctx, count);
	else
		predictor_mono_3950_wrap(ctx, count);
}

static void predictor_decode_mono_3950_32(APEContext *ctx, int count) {
	APEPredictor *p = &ctx->predictor;
	int32_t *decoded0 = ctx->decoded[0];
	int32_t predictionA, currentA, A, sign;

	ape_apply_filters(ctx, ctx->decoded[0], NULL, count);

	currentA = p->lastA[0];

	while (count--) {
		A = *decoded0;

		p->buf[YDELAYA] = currentA;
		p->buf[YDELAYA - 1] = p->buf[YDELAYA] - (unsigned)p->buf[YDELAYA - 1];

		predictionA = (uint32_t)p->buf[YDELAYA] * p->coeffsA[0][0] + (uint32_t)p->buf[YDELAYA - 1] * p->coeffsA[0][1] +
					  (uint32_t)p->buf[YDELAYA - 2] * p->coeffsA[0][2] + (uint32_t)p->buf[YDELAYA - 3] * p->coeffsA[0][3];

		currentA = A + (unsigned)(predictionA >> 10);

		p->buf[YADAPTCOEFFSA] = APESIGN(p->buf[YDELAYA]);
		p->buf[YADAPTCOEFFSA - 1] = APESIGN(p->buf[YDELAYA - 1]);

		sign = APESIGN(A);
		p->coeffsA[0][0] += p->buf[YADAPTCOEFFSA] * sign;
		p->coeffsA[0][1] += p->buf[YADAPTCOEFFSA - 1] * sign;
		p->coeffsA[0][2] += p->buf[YADAPTCOEFFSA - 2] * sign;
		p->coeffsA[0][3] += p->buf[YADAPTCOEFFSA - 3] * sign;

		p->buf++;

		// Have we filled the history buffer?
		if (p->buf == p->historybuffer + HISTORY_SIZE) {
			memmove(p->historybuffer, p->buf, PREDICTOR_SIZE * sizeof(*p->historybuffer));
			p->buf = p->historybuffer;
		}

		p->filterA[0] = currentA + (unsigned)((int32_t)(p->filterA[0] * 31U) >> 5);
		*(decoded0++) = p->filterA[0];
	}

	p->lastA[0] = currentA;
}

// ---------------------------------------------------------------------------
// Filters
// ---------------------------------------------------------------------------

// The dot product of v1 and v2, then v1 += mul * v3, with mul -1, 0 or 1. The
// sum wraps at 32 bits; it is kept in 64 so that MIPS32 accumulates it with
// madd, and only its low 32 bits are returned. v1 takes the sum in int16, which
// wraps the same way the store does.
static ALWAYS_INLINE int32_t scalarproduct_and_madd_int16(int16_t *v1, const int16_t *v2, const int16_t *v3, int order, int mul) {
	int64_t res = 0;

	if (mul > 0) {
		for (int i = 0; i < order; i += 4) {
			int c0 = v1[i], c1 = v1[i + 1], c2 = v1[i + 2], c3 = v1[i + 3];
			res += (int64_t)c0 * v2[i];
			res += (int64_t)c1 * v2[i + 1];
			res += (int64_t)c2 * v2[i + 2];
			res += (int64_t)c3 * v2[i + 3];
			v1[i] = (int16_t)(c0 + v3[i]);
			v1[i + 1] = (int16_t)(c1 + v3[i + 1]);
			v1[i + 2] = (int16_t)(c2 + v3[i + 2]);
			v1[i + 3] = (int16_t)(c3 + v3[i + 3]);
		}
	} else if (mul < 0) {
		for (int i = 0; i < order; i += 4) {
			int c0 = v1[i], c1 = v1[i + 1], c2 = v1[i + 2], c3 = v1[i + 3];
			res += (int64_t)c0 * v2[i];
			res += (int64_t)c1 * v2[i + 1];
			res += (int64_t)c2 * v2[i + 2];
			res += (int64_t)c3 * v2[i + 3];
			v1[i] = (int16_t)(c0 - v3[i]);
			v1[i + 1] = (int16_t)(c1 - v3[i + 1]);
			v1[i + 2] = (int16_t)(c2 - v3[i + 2]);
			v1[i + 3] = (int16_t)(c3 - v3[i + 3]);
		}
	} else {
		for (int i = 0; i < order; i += 4) {
			res += (int64_t)v1[i] * v2[i];
			res += (int64_t)v1[i + 1] * v2[i + 1];
			res += (int64_t)v1[i + 2] * v2[i + 2];
			res += (int64_t)v1[i + 3] * v2[i + 3];
		}
	}
	return (int32_t)(uint32_t)res;
}

static void do_init_filter(APEFilter *f, int16_t *buf, int order) {
	f->coeffs = buf;
	f->historybuffer = buf + order;
	f->delay = f->historybuffer + order * 2;
	f->adaptcoeffs = f->historybuffer + order;

	memset(f->historybuffer, 0, (order * 2) * sizeof(*f->historybuffer));
	memset(f->coeffs, 0, order * sizeof(*f->coeffs));
	f->avg = 0;
}

static void init_filter(APEFilter *f, int16_t *buf, int order) {
	do_init_filter(&f[0], buf, order);
	do_init_filter(&f[1], buf + order * 3 + HISTORY_SIZE, order);
}

static ALWAYS_INLINE void do_apply_filter(APEContext *ctx, APEFilter *f, int32_t *data, int count, int order,
										  int fracbits, bool wide, bool detect) {
	const int version = ctx->fileversion;
	const int half = 1 << (fracbits - 1);
	int res;
	unsigned absres;
	bool diverged = false;

	while (count--) {
		// Round the fixed-point scalar product.
		res = scalarproduct_and_madd_int16(f->coeffs, f->delay - order, f->adaptcoeffs - order, order,
										   APESIGN(*data));
		if (detect)
			diverged |= res > INT_MAX - half;
		if (wide)
			res = (int)(((int64_t)res + half) >> fracbits);
		else
			res = (int)((unsigned)res + (unsigned)half) >> fracbits;
		res += (unsigned)*data;
		*data++ = res;

		// Update the output history
		*f->delay++ = clip_int16(res);

		if (version < 3980) {
			// Version ??? to < 3.98 files (untested)
			f->adaptcoeffs[0] = (res == 0) ? 0 : ((res >> 28) & 8) - 4;
			f->adaptcoeffs[-4] >>= 1;
			f->adaptcoeffs[-8] >>= 1;
		} else {
			// Version 3.98 and later files

			// Update the adaption coefficients
			absres = FFABSU(res);
			if (absres)
				*f->adaptcoeffs = APESIGN(res) * (8 << ((absres > f->avg * 3LL) + (absres > (f->avg + f->avg / 3))));
			else
				*f->adaptcoeffs = 0;

			f->avg += (int)(absres - (unsigned)f->avg) / 16;

			f->adaptcoeffs[-1] >>= 1;
			f->adaptcoeffs[-2] >>= 1;
			f->adaptcoeffs[-8] >>= 1;
		}

		f->adaptcoeffs++;

		// Have we filled the history buffer?
		if (f->delay == f->historybuffer + HISTORY_SIZE + (order * 2)) {
			memmove(f->historybuffer, f->delay - (order * 2), (order * 2) * sizeof(*f->historybuffer));
			f->delay = f->historybuffer + order * 2;
			f->adaptcoeffs = f->historybuffer + order;
		}
	}
	ctx->diverged |= diverged;
}

static NOINLINE void apply_filter_wrap(APEContext *ctx, APEFilter *f, int32_t *data, int count, int order, int fracbits) {
	do_apply_filter(ctx, f, data, count, order, fracbits, false, false);
}

static NOINLINE void apply_filter_detect(APEContext *ctx, APEFilter *f, int32_t *data, int count, int order,
										 int fracbits) {
	do_apply_filter(ctx, f, data, count, order, fracbits, false, true);
}

static NOINLINE void apply_filter_wide(APEContext *ctx, APEFilter *f, int32_t *data, int count, int order, int fracbits) {
	do_apply_filter(ctx, f, data, count, order, fracbits, true, false);
}

static void apply_filter(APEContext *ctx, APEFilter *f, int32_t *data, int count, int order, int fracbits) {
	if (ctx->rounding == ROUND_64)
		apply_filter_wide(ctx, f, data, count, order, fracbits);
	else if (ctx->detect)
		apply_filter_detect(ctx, f, data, count, order, fracbits);
	else
		apply_filter_wrap(ctx, f, data, count, order, fracbits);
}

static void ape_apply_filters(APEContext *ctx, int32_t *decoded0, int32_t *decoded1, int count) {
	int i;

	for (i = 0; i < APE_FILTER_LEVELS; i++) {
		if (!ape_filter_orders[ctx->fset][i])
			break;
		int order = ape_filter_orders[ctx->fset][i], fracbits = ape_filter_fracbits[ctx->fset][i];
		apply_filter(ctx, &ctx->synth->filters[i][0], decoded0, count, order, fracbits);
		if (decoded1)
			apply_filter(ctx, &ctx->synth->filters[i][1], decoded1, count, order, fracbits);
	}
}

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

static int init_frame_decoder(APEContext *ctx) {
	int i, ret;
	if ((ret = init_entropy_decoder(ctx)) < 0)
		return ret;
	init_predictor_decoder(ctx);

	for (i = 0; i < APE_FILTER_LEVELS; i++) {
		if (!ape_filter_orders[ctx->fset][i])
			break;
		init_filter(ctx->synth->filters[i], ctx->synth->filterbuf[i], ape_filter_orders[ctx->fset][i]);
	}
	return 0;
}

static bool is_mono(const APEContext *ctx) {
	return ctx->channels == 1 || (ctx->frameflags & APE_FRAMECODE_PSEUDO_STEREO);
}

static bool is_silent(const APEContext *ctx) {
	int silence = ctx->frameflags & APE_FRAMECODE_STEREO_SILENCE;
	return is_mono(ctx) ? silence != 0 : silence == APE_FRAMECODE_STEREO_SILENCE;
}

// From entropy-decoded values to samples, in place.
static void ape_synthesize(APEContext *ctx, int count) {
	int32_t *decoded0 = ctx->decoded[0];
	int32_t *decoded1 = ctx->decoded[1];

	if (is_mono(ctx)) {
		ctx->predictor_decode_mono(ctx, count);
		// Pseudo-stereo - just copy left channel to right channel
		if (ctx->channels == 2)
			memcpy(decoded1, decoded0, count * sizeof(*decoded1));
		return;
	}

	ctx->predictor_decode_stereo(ctx, count);

	// Decorrelate and scale to output depth
	while (count--) {
		unsigned left = *decoded1 - (unsigned)(*decoded0 / 2);
		unsigned right = left + *decoded0;

		*(decoded0++) = (int32_t)left;
		*(decoded1++) = (int32_t)right;
	}
}

// ---------------------------------------------------------------------------
// Finding the rounding of a 24-bit file
//
// FFmpeg stops at the first difference and decodes the rest of the frame, up to
// six seconds of it, with one rounding and then the other. A player cannot wait
// that long. Here both go on side by side, the smoother one is heard, and the
// CRC settles the file when the frame ends.
// ---------------------------------------------------------------------------

static void copy_synth(const APEContext *ctx, APESynth *to, const APESynth *from) {
	to->predictor64 = from->predictor64;
	to->predictor64.buf = to->predictor64.historybuffer + (from->predictor64.buf - from->predictor64.historybuffer);
	for (int i = 0; i < APE_FILTER_LEVELS && ape_filter_orders[ctx->fset][i]; i++) {
		const int16_t *base = from->filterbuf[i];
		memcpy(to->filterbuf[i], base, filterbuf_bytes(ctx, i));
		for (int ch = 0; ch < MAX_CHANNELS; ch++) {
			const APEFilter *f = &from->filters[i][ch];
			to->filters[i][ch] = (APEFilter){.coeffs = to->filterbuf[i] + (f->coeffs - base),
											 .adaptcoeffs = to->filterbuf[i] + (f->adaptcoeffs - base),
											 .historybuffer = to->filterbuf[i] + (f->historybuffer - base),
											 .delay = to->filterbuf[i] + (f->delay - base),
											 .avg = f->avg};
		}
	}
}

static uint32_t crc_samples(const APEContext *ctx, uint32_t crc, int count) {
	uint8_t bytes[256 * 3 * MAX_CHANNELS];
	for (int i = 0; i < count;) {
		uint8_t *p = bytes;
		for (int end = FFMIN(count, i + 256); i < end; i++) {
			for (int ch = 0; ch < ctx->channels; ch++) {
				uint32_t v = (uint32_t)ctx->decoded[ch][i];
				*p++ = (uint8_t)v;
				*p++ = (uint8_t)(v >> 8);
				*p++ = (uint8_t)(v >> 16);
			}
		}
		crc = zip_crc32(crc, bytes, (size_t)(p - bytes));
	}
	return crc;
}

// The wrong rounding makes the signal jump, by a quarter of full scale or more.
static uint64_t measure_roughness(const APEContext *ctx, int count) {
	uint64_t sum = 0;
	for (int ch = 0; ch < ctx->channels; ch++) {
		const int32_t *x = ctx->decoded[ch];
		for (int i = 1; i < count; i++) {
			int64_t step = (int64_t)x[i] - x[i - 1];
			sum += (uint64_t)(step < 0 ? -step : step);
		}
	}
	return sum;
}

// The right rounding never leaves the 24-bit range.
static bool leaves_range(const APEContext *ctx, int count) {
	for (int ch = 0; ch < ctx->channels; ch++) {
		for (int i = 0; i < count; i++) {
			if (ctx->decoded[ch][i] < -(1 << 23) || ctx->decoded[ch][i] >= 1 << 23)
				return true;
		}
	}
	return false;
}

static void synthesize_rounded(APEContext *s, int count, int rounding, int32_t *const out[MAX_CHANNELS]) {
	s->rounding = rounding;
	s->synth = &s->synths[rounding];
	s->decoded[0] = out[0];
	s->decoded[1] = out[1];
	ape_synthesize(s, count);
}

static void synthesize_unknown(APEContext *s, int count) {
	int stride = FFALIGN(count, 8);
	int32_t *const out[ROUND_COUNT][MAX_CHANNELS] = {{s->decoded[0], s->decoded[1]},
													 {s->second_buffer, s->second_buffer + stride}};
	memcpy(out[ROUND_64][0], out[ROUND_32][0], 2 * (size_t)stride * sizeof(int32_t));

	if (!s->split) {
		copy_synth(s, &s->synths[ROUND_64], &s->synths[ROUND_32]);
		s->detect = true;
		s->diverged = false;
		synthesize_rounded(s, count, ROUND_32, out[ROUND_32]);
		s->detect = false;
		if (!s->diverged) {
			s->frame_crc[ROUND_32] = crc_samples(s, s->frame_crc[ROUND_32], count);
			return;
		}
		s->split = true;
		s->frame_crc[ROUND_64] = s->frame_crc[ROUND_32];
	} else if (!s->ruled_out[ROUND_32]) {
		synthesize_rounded(s, count, ROUND_32, out[ROUND_32]);
	}

	bool outside[ROUND_COUNT] = {false, false};
	for (int r = 0; r < ROUND_COUNT; r++) {
		if (s->ruled_out[r])
			continue;
		if (r == ROUND_64)
			synthesize_rounded(s, count, ROUND_64, out[ROUND_64]);
		s->frame_crc[r] = crc_samples(s, s->frame_crc[r], count);
		s->roughness[r] += measure_roughness(s, count);
		outside[r] = leaves_range(s, count);
	}
	if (!s->ruled_out[ROUND_32] && !s->ruled_out[ROUND_64] && outside[ROUND_32] != outside[ROUND_64])
		s->ruled_out[outside[ROUND_32] ? ROUND_32 : ROUND_64] = true;

	bool use64 = s->ruled_out[ROUND_32] ||
				 (!s->ruled_out[ROUND_64] && s->roughness[ROUND_64] < s->roughness[ROUND_32]);
	if (count == s->samples) {
		bool match32 = !s->ruled_out[ROUND_32] && s->frame_crc[ROUND_32] >> 1 == s->CRC;
		bool match64 = !s->ruled_out[ROUND_64] && s->frame_crc[ROUND_64] >> 1 == s->CRC;
		if (match32 != match64) {
			use64 = match64;
			s->file_rounding = match64 ? ROUND_64 : ROUND_32;
		}
	}
	s->decoded[0] = out[use64][0];
	s->decoded[1] = out[use64][1];
}

// ---------------------------------------------------------------------------

int ape_core_start_frame(ape_core_t *core, const uint8_t *data, const uint8_t *end, uint32_t skip, uint32_t nblocks,
						 ape_refill_fn refill, void *arg) {
	APEContext *s = &core->s;

	s->samples = 0;
	s->error = 0;
	s->rounding = s->file_rounding == ROUND_64 ? ROUND_64 : ROUND_32;
	s->synth = &s->synths[ROUND_32];
	s->split = false;
	memset(s->frame_crc, 0, sizeof(s->frame_crc));
	memset(s->ruled_out, 0, sizeof(s->ruled_out));
	memset(s->roughness, 0, sizeof(s->roughness));
	s->ptr = data;
	s->data_end = end;
	s->refill = refill;
	s->refill_arg = arg;

	if (s->fileversion >= 3900) {
		if (skip > 3) {
			return -1;
		}
		if (!ensure_bytes(s, (int)skip)) {
			return -1;
		}
		s->ptr += skip;
	} else {
		init_get_bits8(&s->gb, s->ptr, (int)(s->data_end - s->ptr));
		if (s->fileversion > 3800)
			skip_bits_long(&s->gb, (int)skip * 8);
		else
			skip_bits_long(&s->gb, (int)skip);
	}

	if (!nblocks || nblocks > INT_MAX / 2 / sizeof(*s->decoded_buffer) - 8 ||
		(s->fileversion < 3930 && nblocks > 73728)) {
		return -1;
	}

	if (init_frame_decoder(s) < 0) {
		return -1;
	}
	s->samples = (int)nblocks;
	return 0;
}

static bool grow_buffer(int32_t **buffer, int *size, int need) {
	if (need > *size) {
		int32_t *grown = realloc(*buffer, (size_t)need * sizeof(*grown));
		if (!grown) {
			return false;
		}
		*buffer = grown;
		*size = need;
	}
	return true;
}

int ape_core_decode(ape_core_t *core, int count, const int32_t **left, const int32_t **right) {
	APEContext *s = &core->s;

	if (count <= 0 || count > s->samples) {
		return -1;
	}
	int stride = FFALIGN(count, 8);
	bool unknown = s->file_rounding == ROUND_UNKNOWN;
	if (!grow_buffer(&s->decoded_buffer, &s->decoded_size, 2 * stride) ||
		(unknown && !grow_buffer(&s->second_buffer, &s->second_size, 2 * stride))) {
		return -1;
	}
	memset(s->decoded_buffer, 0, 2 * (size_t)stride * sizeof(*s->decoded_buffer));
	s->decoded[0] = s->decoded_buffer;
	s->decoded[1] = s->decoded_buffer + stride;

	s->error = 0;
	if (!is_silent(s)) {
		if (is_mono(s))
			s->entropy_decode_mono(s, count);
		else
			s->entropy_decode_stereo(s, count);
		if (s->error) {
			s->samples = 0;
			return -1;
		}
		if (unknown)
			synthesize_unknown(s, count);
		else
			ape_synthesize(s, count);
	}

	s->samples -= count;
	*left = s->decoded[0];
	*right = s->channels == 2 ? s->decoded[1] : s->decoded[0];
	return 0;
}
