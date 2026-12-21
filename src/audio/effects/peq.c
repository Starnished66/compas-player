#include "peq.h"
#include "mseb.h"
#include "soundstage.h"
#include "biquad_cookbook.h"
#include "dsp_float.h"
#include "../../library/artwork/support/library_endian.h"
#include "../../core/persistence/storage_paths.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PEQ_MAX_CHANNELS 2

/* Direct Form I biquad: y[n] = b0*x[n] + b1*x[n-1] + b2*x[n-2]
 *                              - a1*y[n-1] - a2*y[n-2]
 * (a0 already normalized to 1). float, not double -- this is the actual
 * per-sample hot path (peq_process()'s inner loop below, up to
 * PEQ_NUM_BANDS cascaded biquads per sample per channel, continuously for
 * the whole track whenever the user has any band enabled), and single-
 * precision float's ~144dB dynamic range is already far beyond 16-bit
 * audio's own ~96dB -- standard practice for audio biquad EQs (e.g. JUCE's
 * dsp module defaults to float for exactly this filter family), not a real
 * quality tradeoff on this content. compute_band_coeffs_for_band() below still does
 * its own setup math in double (pow/cos/sin, once per band per change, not
 * per sample) and only narrows to float in the one assignment into this
 * struct. */
typedef struct {
    float b0, b1, b2, a1, a2;
} biquad_coeffs_t;

typedef struct {
    float x1, x2, y1, y2;
} biquad_state_t;

static peq_band_t bands[PEQ_NUM_BANDS];
static biquad_coeffs_t coeffs[PEQ_NUM_BANDS];
static biquad_state_t state[PEQ_NUM_BANDS][PEQ_MAX_CHANNELS];
static bool last_call_was_s32 = false;
static int last_processed_channels;
static atomic_bool bypass = false;
static atomic_bool locked_off = false;
static atomic_bool mono_enabled = false;
static double preamp_db = 0.0;
/* UI/plugin writes are atomic; the smoothed value belongs to the PCM owner. */
static _Atomic float stereo_width_target = 1.0f;
static float stereo_width_current = 1.0f;
#define STEREO_WIDTH_RAMP_SEC 0.020f
static _Atomic float balance_target = 0.0f;
static float balance_current = 0.0f;
#define BALANCE_RAMP_SEC 0.020f
/* Crossfeed target is shared with the UI. Mix and low-pass memory stay on
 * the audio thread: writers never touch them. */
static _Atomic float crossfeed_target = 0.0f;
static float crossfeed_mix = 0.0f;
static float crossfeed_lp[PEQ_MAX_CHANNELS];
#define CROSSFEED_DELAY_RING_SIZE 512u
#define CROSSFEED_DELAY_RING_MASK (CROSSFEED_DELAY_RING_SIZE - 1u)
/* Two channels of float low-pass history: 4 KiB total. The ring is logically
 * invalidated on reset and filled from the next input when processing resumes. */
static float crossfeed_delay_ring[PEQ_MAX_CHANNELS][CROSSFEED_DELAY_RING_SIZE];
static unsigned int crossfeed_delay_write = 0;
static bool crossfeed_delay_primed = false;
static _Atomic int crossfeed_angle_target = 0;
/* These tap and blend fields are audio-thread owned. A new angle waits for an
 * in-progress 20 ms blend to finish; the latest requested angle is then used. */
static unsigned int crossfeed_tap_old = 0;
static unsigned int crossfeed_tap_target = 0;
static float crossfeed_tap_blend = 1.0f;
static unsigned int crossfeed_tap_rate = 0;
static float crossfeed_alpha = 0.0f;
static unsigned int crossfeed_coeff_rate = 0;
/* Set when the rate, PCM format, or a noted discontinuity changes. The next
 * active sample copies the current input into the low-pass memory so the
 * mix does not ring out the previous stream and does not step a steady
 * signal. */
static bool crossfeed_prime = false;
/* Audio thread sets this at a transport break. Only peq_process consumes
 * it, so UI/control threads never write the low-pass. */
static atomic_bool crossfeed_discontinuity = false;
static unsigned int coeffs_sample_rate = 0;

/* The UI edits bands[] and preamp_db; peq_publish() hands a consistent copy to
 * the audio thread, which reads only live (taken at the start of a block).
 * Without it a block could see a half-written band, and a change made while
 * the audio thread was recomputing could be lost. */
typedef struct {
    peq_band_t bands[PEQ_NUM_BANDS];
    double preamp_db;
} peq_params_t;
static pthread_mutex_t published_mutex = PTHREAD_MUTEX_INITIALIZER;
static peq_params_t published; /* guarded by published_mutex */
static atomic_uint published_gen;
/* Audio thread only from here on. */
static unsigned int live_gen;
static peq_params_t live;
static bool live_coeffs_stale = true;
/* 10^(live.preamp_db / 20), so pow() never runs per sample. */
static float cached_preamp_linear = 1.0f;

static void peq_publish(void) {
    pthread_mutex_lock(&published_mutex);
    memcpy(published.bands, bands, sizeof(bands));
    published.preamp_db = preamp_db;
    atomic_fetch_add_explicit(&published_gen, 1, memory_order_release);
    pthread_mutex_unlock(&published_mutex);
}

static void take_published(void) {
    if (atomic_load_explicit(&published_gen, memory_order_acquire) == live_gen) return;
    pthread_mutex_lock(&published_mutex);
    live = published;
    live_gen = atomic_load_explicit(&published_gen, memory_order_relaxed);
    pthread_mutex_unlock(&published_mutex);
    cached_preamp_linear = (float) pow(10.0, live.preamp_db / 20.0);
    live_coeffs_stale = true;
}

/* Peak limiter -- stereo-linked (one shared gain-reduction envelope across
 * channels) so a loud transient does not shift the stereo image. Engages only
 * when the preamp/EQ stage's output would exceed full scale, leaving unboosted
 * audio unaffected. */
static float limiter_gain = 1.0f; /* current linear gain reduction, 1.0 = none */

/* One-pole envelope-follower time constants -- attack fast enough to catch
 * a sustained loud passage within a few samples (avoiding an audible "over"
 * before the limiter reacts), release slow enough that gain recovers
 * smoothly after the loud passage ends instead of audibly "pumping" on
 * every transient. Standard limiter defaults; protects manual EQ band
 * boosts too, not just the preamp slider a plugin might drive. Ceiling sits
 * a hair under true full scale (32767) so the envelope's own smoothing lag
 * has a small margin before the belt-and-suspenders clamp would ever need
 * to actually bite in normal operation. */
#define LIMITER_ATTACK_SEC 0.001
#define LIMITER_RELEASE_SEC 0.050
#define LIMITER_CEILING 32760.0f
/* Scaled ceiling for 24-bit range (2^23 = 8388608 full-scale).
 * Maintains exact same headroom ratio (32760/32768 = 8386560/8388608 = 0.999755859375,
 * i.e. 32760 * 256 = 8386560.0f). */
#define LIMITER_CEILING_S32 8386560.0f

/* Attack and release coefficients recomputed alongside biquad coefficients in
 * recompute_all_coeffs() whenever sample_rate changes to avoid redundant exp()
 * calls during audio processing. */
static float cached_attack_coeff = 0.0f;
static float cached_release_coeff = 0.0f;
/* Gain above which the soundstage snaps the limiter to exactly 1, see
 * limiter_next(). */
static float cached_limiter_snap = 1.0f;

/* ISO-standard 10-band graphic EQ center frequencies -- matches the layout
 * of typical hardware DAP PEQ screens (band 0 a low shelf, band 9 a high
 * shelf, the rest peaking bells). */
static const double default_freqs[PEQ_NUM_BANDS] = {
    31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000
};

static void set_defaults(bool reset_crossfeed) {
    for (int i = 0; i < PEQ_NUM_BANDS; i++) {
        bands[i].freq_hz = default_freqs[i];
        bands[i].gain_db = 0.0;
        bands[i].q = (i == 0 || i == PEQ_NUM_BANDS - 1) ? 0.2 : 0.7;
        bands[i].type = (i == 0) ? PEQ_TYPE_LOW_SHELF
                       : (i == PEQ_NUM_BANDS - 1) ? PEQ_TYPE_HIGH_SHELF
                       : PEQ_TYPE_PEAKING;
        bands[i].enabled = false;
    }
    bypass = false;
    preamp_db = 0.0;
    peq_set_stereo_width(1.0);
    if (reset_crossfeed) {
        peq_set_crossfeed(0.0);
        peq_set_crossfeed_angle(0);
    }
}

static void compute_band_coeffs_for_band(const peq_band_t * band,
                                         unsigned int sample_rate,
                                         biquad_coeffs_t * output) {
    double freq = band->freq_hz;
    /* Clamp so w0 stays comfortably inside (0, pi) regardless of what the
     * current track's sample rate is (e.g. a 352.8kHz PCM file, where a
     * 16kHz band is nowhere near Nyquist, vs a hypothetical very
     * low sample rate where it could be). */
    double nyquist = (double) sample_rate / 2.0;
    if (freq > nyquist * 0.99) freq = nyquist * 0.99;
    if (freq < 1.0) freq = 1.0;

    double w0 = 2.0 * M_PI * freq / (double) sample_rate;
    double q = band->q > 0.01 ? band->q : 0.01;
    /* Shelf bandwidth is Q, as in Squiglink/AutoEQ LSQ and HSQ filters.
     * The cookbook's alternate shelf slope S is not Q. */
    biquad_cookbook_type_t type = band->type == PEQ_TYPE_LOW_SHELF ? BIQUAD_COOKBOOK_LOW_SHELF
                                : band->type == PEQ_TYPE_HIGH_SHELF ? BIQUAD_COOKBOOK_HIGH_SHELF
                                : BIQUAD_COOKBOOK_PEAK;
    biquad_cookbook_t k = biquad_cookbook(type, w0, band->gain_db, q);

    output->b0 = (float) k.b0;
    output->b1 = (float) k.b1;
    output->b2 = (float) k.b2;
    output->a1 = (float) k.a1;
    output->a2 = (float) k.a2;
}


static void get_response_db(const double * frequencies_hz, double * response_db,
                             size_t count, unsigned int sample_rate, bool include_preamp) {
    if (!frequencies_hz || !response_db || count == 0) return;
    if (sample_rate == 0) sample_rate = 48000;

    biquad_coeffs_t local_coeffs[PEQ_NUM_BANDS];
    bool active[PEQ_NUM_BANDS];
    for (int band = 0; band < PEQ_NUM_BANDS; band++) {
        active[band] = bands[band].enabled;
        if (active[band]) {
            /* Invalid persisted/user parameters should not poison the whole
             * curve. Treat that band as neutral for this read-only query. */
            const peq_band_t * p = &bands[band];
            if (!isfinite(p->freq_hz) || !isfinite(p->gain_db) || !isfinite(p->q)) {
                active[band] = false;
                continue;
            }
            compute_band_coeffs_for_band(p, sample_rate, &local_coeffs[band]);
            if (!isfinite(local_coeffs[band].b0) || !isfinite(local_coeffs[band].b1) ||
                !isfinite(local_coeffs[band].b2) || !isfinite(local_coeffs[band].a1) ||
                !isfinite(local_coeffs[band].a2)) active[band] = false;
        }
    }

    double preamp = include_preamp && isfinite(preamp_db) ? preamp_db : 0.0;
    if (preamp > 30.0) preamp = 30.0;
    if (preamp < -30.0) preamp = -30.0;
    const double nyquist = (double) sample_rate / 2.0;
    for (size_t i = 0; i < count; i++) {
        double f = frequencies_hz[i];
        if (!isfinite(f) || f <= 0.0) {
            response_db[i] = preamp;
            continue;
        }
        if (nyquist > 0.0 && f > nyquist * 0.99) f = nyquist * 0.99;
        double w = 2.0 * M_PI * f / (double) sample_rate;
        double c1 = cos(w), s1 = -sin(w), c2 = cos(2.0 * w), s2 = -sin(2.0 * w);
        double total = preamp;
        for (int band = 0; band < PEQ_NUM_BANDS; band++) {
            if (!active[band]) continue;
            const biquad_coeffs_t * c = &local_coeffs[band];
            double nr = c->b0 + c->b1 * c1 + c->b2 * c2;
            double ni = c->b1 * s1 + c->b2 * s2;
            double dr = 1.0 + c->a1 * c1 + c->a2 * c2;
            double di = c->a1 * s1 + c->a2 * s2;
            double numerator = nr * nr + ni * ni;
            double denominator = dr * dr + di * di;
            if (!isfinite(numerator) || !isfinite(denominator)) continue;
            double ratio = numerator / fmax(denominator, 1e-30);
            if (!isfinite(ratio) || ratio > 1e30) ratio = 1e30;
            if (ratio < 1e-30) ratio = 1e-30;
            total += 10.0 * log10(ratio);
        }
        if (!isfinite(total)) total = preamp;
        if (total > 300.0) total = 300.0;
        if (total < -300.0) total = -300.0;
        response_db[i] = total;
    }
}


void peq_get_response_db(const double * frequencies_hz, double * response_db,
                         size_t count, unsigned int sample_rate) {
    get_response_db(frequencies_hz, response_db, count, sample_rate, true);
}

void peq_get_filter_response_db(const double * frequencies_hz, double * response_db,
                                size_t count, unsigned int sample_rate) {
    get_response_db(frequencies_hz, response_db, count, sample_rate, false);
}

static void recompute_all_coeffs(unsigned int sample_rate) {
    for (int i = 0; i < PEQ_NUM_BANDS; i++) compute_band_coeffs_for_band(&live.bands[i], sample_rate, &coeffs[i]);
    cached_attack_coeff = (float) exp(-1.0 / (LIMITER_ATTACK_SEC * (double) sample_rate));
    cached_release_coeff = (float) exp(-1.0 / (LIMITER_RELEASE_SEC * (double) sample_rate));
    cached_limiter_snap = 1.0f - 1.5e-7f / (1.0f - cached_release_coeff);
    coeffs_sample_rate = sample_rate;
    live_coeffs_stale = false;
}

void peq_init(void) {
    set_defaults(true);
    memset(state, 0, sizeof(state));
    peq_load();
    peq_publish();
}

void peq_reset_to_defaults(void) {
    set_defaults(true);
    peq_publish();
}

void peq_reset_equalizer(void) {
    set_defaults(false);
    peq_publish();
}

bool peq_get_bypass(void) { return bypass; }
void peq_set_bypass(bool b) { bypass = b; }
bool peq_get_locked(void) { return locked_off; }
void peq_set_locked(bool l) { locked_off = l; }

static double clamp_gain(double db) {
    return db < -30.0 ? -30.0 : db > 30.0 ? 30.0 : db;
}

static bool band_params_valid(double f, double g, double q) {
    return isfinite(f) && f >= 1.0 && f <= 24000.0 && isfinite(g) &&
           isfinite(q) && q >= 0.01 && q <= 100.0;
}

static bool parse_finite(const char *s, double *out) {
    char *end;
    double value = strtod(s, &end);
    if (end == s) return false;
    while (*end == ' ' || *end == '\t' || *end == '\r') end++;
    if (*end || !isfinite(value)) return false;
    *out = value;
    return true;
}

double peq_get_preamp_db(void) { return preamp_db; }
void peq_set_preamp_db(double db) {
    if (!isfinite(db)) return;
    preamp_db = clamp_gain(db);
    peq_publish();
}

bool peq_get_mono(void) {
    return atomic_load_explicit(&mono_enabled, memory_order_relaxed);
}

void peq_set_mono(bool enabled) {
    atomic_store_explicit(&mono_enabled, enabled, memory_order_relaxed);
}

double peq_get_balance(void) {
    return atomic_load_explicit(&balance_target, memory_order_relaxed);
}

void peq_set_balance(double balance) {
    if (!isfinite(balance)) balance = 0.0;
    if (balance < -1.0) balance = -1.0;
    if (balance > 1.0) balance = 1.0;
    atomic_store_explicit(&balance_target, (float) balance, memory_order_relaxed);
}

static float effective_width(bool eq_off) {
    return peq_get_mono() ? 0.0f : eq_off ? 1.0f : (float) peq_get_stereo_width();
}

double peq_get_stereo_width(void) {
    return atomic_load_explicit(&stereo_width_target, memory_order_relaxed);
}

void peq_set_stereo_width(double width) {
    if (!isfinite(width)) width = 1.0;
    if (width < 0.0) width = 0.0;
    if (width > 2.0) width = 2.0;
    atomic_store_explicit(&stereo_width_target, (float) width, memory_order_relaxed);
}

double peq_get_crossfeed(void) {
    return atomic_load_explicit(&crossfeed_target, memory_order_relaxed);
}

void peq_set_crossfeed(double strength) {
    if (!isfinite(strength)) strength = 0.0;
    if (strength < 0.0) strength = 0.0;
    if (strength > 1.0) strength = 1.0;
    atomic_store_explicit(&crossfeed_target, (float) strength, memory_order_relaxed);
}

int peq_get_crossfeed_angle(void) {
    return atomic_load_explicit(&crossfeed_angle_target, memory_order_relaxed);
}

void peq_set_crossfeed_angle(int degrees) {
    if (degrees != 0 && degrees != 30 && degrees != 45 && degrees != 60 && degrees != 90)
        degrees = 0;
    atomic_store_explicit(&crossfeed_angle_target, degrees, memory_order_relaxed);
}

void peq_note_pcm_discontinuity(void) {
    mseb_note_pcm_discontinuity();
    soundstage_note_pcm_discontinuity();
    atomic_store_explicit(&crossfeed_discontinuity, true, memory_order_relaxed);
}

/* Drop crossfeed memory. Safe only on the audio thread (or before playback). */
static void crossfeed_clear_audio_state(void) {
    crossfeed_mix = 0.0f;
    crossfeed_lp[0] = 0.0f;
    crossfeed_lp[1] = 0.0f;
    crossfeed_prime = false;
    crossfeed_delay_primed = false;
    crossfeed_delay_write = 0;
    crossfeed_tap_old = 0;
    crossfeed_tap_target = 0;
    crossfeed_tap_blend = 1.0f;
    crossfeed_tap_rate = 0;
}

/* One-pole coefficient for y += alpha * (x - y), alpha = 1 - exp(-2π fc / sr).
 * exp() runs only when the sample rate changes, not per sample. A rate change
 * drops filter memory so the new coefficient cannot ring out old samples. */
static void crossfeed_update_alpha(unsigned int sample_rate) {
    if (sample_rate == 0) sample_rate = 48000;
    if (crossfeed_coeff_rate == sample_rate && crossfeed_alpha > 0.0f) return;
    if (crossfeed_coeff_rate != 0 && crossfeed_coeff_rate != sample_rate) {
        crossfeed_lp[0] = 0.0f;
        crossfeed_lp[1] = 0.0f;
        crossfeed_prime = true;
        crossfeed_delay_primed = false;
        crossfeed_tap_rate = 0;
    }
    double decay = exp(-2.0 * M_PI * PEQ_CROSSFEED_FC_HZ / (double) sample_rate);
    crossfeed_alpha = (float) (1.0 - decay);
    crossfeed_coeff_rate = sample_rate;
}

static unsigned int crossfeed_angle_delay_us(int angle) {
    switch (angle) {
        case 30: return 261;
        case 45: return 381;
        case 60: return 488;
        case 90: return 655;
        default: return 0;
    }
}

/* Set a nearest-sample delay for the selected ITD. While a blend is underway,
 * keep its endpoints; the latest requested angle is picked up once it ends. */
static void crossfeed_update_tap(unsigned int sample_rate) {
    if (sample_rate == 0) sample_rate = 48000;
    int angle = peq_get_crossfeed_angle();
    double delay = (double) crossfeed_angle_delay_us(angle) * (double) sample_rate / 1000000.0;
    unsigned int wanted = (unsigned int) floor(delay + 0.5);
    if (wanted > CROSSFEED_DELAY_RING_MASK) wanted = CROSSFEED_DELAY_RING_MASK;
    if (crossfeed_tap_rate != sample_rate) {
        /* The history is re-primed on a rate change, so adopt the matching
         * sample-rate tap immediately instead of blending against old units. */
        crossfeed_tap_rate = sample_rate;
        crossfeed_tap_old = wanted;
        crossfeed_tap_target = wanted;
        crossfeed_tap_blend = 1.0f;
        return;
    }
    if (crossfeed_tap_blend < 1.0f || wanted == crossfeed_tap_target) return;
    crossfeed_tap_old = crossfeed_tap_target;
    crossfeed_tap_target = wanted;
    crossfeed_tap_blend = 0.0f;
}

static float crossfeed_read_delay(int channel, unsigned int tap) {
    unsigned int index = (crossfeed_delay_write - tap) & CROSSFEED_DELAY_RING_MASK;
    return crossfeed_delay_ring[channel][index];
}

/* Drop a pending break without arming a prime. Bypass and an idle buffer
 * already zero the low-pass; leaving the flag set would prime later. */
static void crossfeed_drop_discontinuity(void) {
    atomic_store_explicit(&crossfeed_discontinuity, false, memory_order_relaxed);
}

/* Consume a break noted by the audio thread. Armed only while crossfeed
 * will run, so the next sample adopts the new stream instead of the old
 * low-pass. */
static void crossfeed_consume_discontinuity(bool cross_active) {
    if (!atomic_exchange_explicit(&crossfeed_discontinuity, false, memory_order_relaxed))
        return;
    crossfeed_lp[0] = 0.0f;
    crossfeed_lp[1] = 0.0f;
    crossfeed_delay_primed = false;
    if (cross_active) crossfeed_prime = true;
}

/* Peak limit of one finite crossfeed output frame (see crossfeed_frame). */
static inline void crossfeed_limit(float x0, float x1, float * y0, float * y1, float ceiling) {
    float in_peak = fabsf(x0);
    float in_other = fabsf(x1);
    if (in_other > in_peak) in_peak = in_other;
    float out_peak = fabsf(*y0);
    float out_other = fabsf(*y1);
    if (out_other > out_peak) out_peak = out_other;
    if (out_peak > ceiling && out_peak > in_peak) {
        float allowed = in_peak > ceiling ? in_peak : ceiling;
        if (out_peak > allowed) {
            float gain = allowed / out_peak;
            *y0 *= gain;
            *y1 *= gain;
        }
    }
}

/* Strength s maps to k = s * PEQ_CROSSFEED_MAX_BLEND.
 * yL = xL + k * (lpR - lpL), with lp the one-pole low-pass of that channel
 * including the current sample. With a non-zero angle the opposite low-pass
 * is delayed before mixing. No-delay mono remains exact; delayed mono can
 * change phase/response, while steady DC stays at unity. k == 0 skips it.
 *
 * ceiling is the immediate stereo-linked peak limit used only while this
 * mix is active. A reversal can reach about 1+2k times the input before
 * the 1 ms limiter moves. Gain is ceiling/peak, or the pre-crossfeed peak
 * when that peak is already over the ceiling, so preamp headroom still
 * belongs to the existing limiter. Signals that do not exceed the ceiling
 * are left unchanged. */
/* The two formulas shared by the per-frame and per-chunk paths, so they cannot
 * drift apart: one low-pass step, and a sample plus k times the opposite
 * channel's (delayed) low-pass minus its own. */
static inline float crossfeed_lp_step(float lp, float x, float alpha) {
    return lp + alpha * (x - lp);
}
static inline float crossfeed_mix_sample(float x, float k, float opposite, float own) {
    return x + k * (opposite - own);
}

static void crossfeed_frame(float * samples, float target, float step, float ceiling) {
    if (crossfeed_mix != target) {
        if (crossfeed_mix < target)
            crossfeed_mix = fminf(target, crossfeed_mix + step);
        else
            crossfeed_mix = fmaxf(target, crossfeed_mix - step);
    }
    float k = crossfeed_mix * (float) PEQ_CROSSFEED_MAX_BLEND;
    if (k == 0.0f) {
        crossfeed_lp[0] = 0.0f;
        crossfeed_lp[1] = 0.0f;
        crossfeed_delay_primed = false;
        return;
    }
    float x0 = samples[0];
    float x1 = samples[1];
    if (crossfeed_prime) {
        crossfeed_lp[0] = x0;
        crossfeed_lp[1] = x1;
        crossfeed_prime = false;
    } else {
        crossfeed_lp[0] = crossfeed_lp_step(crossfeed_lp[0], x0, crossfeed_alpha);
        crossfeed_lp[1] = crossfeed_lp_step(crossfeed_lp[1], x1, crossfeed_alpha);
    }
    if (!crossfeed_delay_primed) {
        for (unsigned int i = 0; i < CROSSFEED_DELAY_RING_SIZE; i++) {
            crossfeed_delay_ring[0][i] = crossfeed_lp[0];
            crossfeed_delay_ring[1][i] = crossfeed_lp[1];
        }
        crossfeed_delay_write = 0;
        crossfeed_delay_primed = true;
    }
    crossfeed_delay_ring[0][crossfeed_delay_write] = crossfeed_lp[0];
    crossfeed_delay_ring[1][crossfeed_delay_write] = crossfeed_lp[1];
    if (crossfeed_tap_blend < 1.0f) {
        crossfeed_tap_blend = fminf(1.0f, crossfeed_tap_blend + step);
        if (crossfeed_tap_blend >= 1.0f)
            crossfeed_tap_old = crossfeed_tap_target;
    }
    float lp_right = crossfeed_read_delay(1, crossfeed_tap_target);
    float lp_left = crossfeed_read_delay(0, crossfeed_tap_target);
    if (crossfeed_tap_blend < 1.0f) {
        float old_right = crossfeed_read_delay(1, crossfeed_tap_old);
        float old_left = crossfeed_read_delay(0, crossfeed_tap_old);
        lp_right = old_right + crossfeed_tap_blend * (lp_right - old_right);
        lp_left = old_left + crossfeed_tap_blend * (lp_left - old_left);
    }
    float y0 = crossfeed_mix_sample(x0, k, lp_right, crossfeed_lp[0]);
    float y1 = crossfeed_mix_sample(x1, k, lp_left, crossfeed_lp[1]);
    crossfeed_delay_write = (crossfeed_delay_write + 1u) & CROSSFEED_DELAY_RING_MASK;
    if (!isfinite(y0) || !isfinite(y1)) {
        crossfeed_lp[0] = 0.0f;
        crossfeed_lp[1] = 0.0f;
        crossfeed_delay_primed = false;
        return;
    }
    crossfeed_limit(x0, x1, &y0, &y1, ceiling);
    samples[0] = y0;
    samples[1] = y1;
}

/* A chunk can take the steady path when nothing in crossfeed_frame would
 * change state before the filter: no mix or tap ramp, no priming, a live
 * delay line, and room for the chunk's writes not to reach a tap read. */
static bool crossfeed_steady(float target, size_t frames) {
    return crossfeed_mix == target && crossfeed_mix * (float) PEQ_CROSSFEED_MAX_BLEND != 0.0f &&
           !crossfeed_prime && crossfeed_delay_primed && crossfeed_tap_blend >= 1.0f &&
           crossfeed_tap_target + frames <= CROSSFEED_DELAY_RING_SIZE;
}

/* Left-over frames from j on go through the per-frame code. The filter and
 * ring are put back to what they were before frame j (later ring slots are
 * rewritten before any read). */
static void crossfeed_resume(float * f, size_t j, size_t frames, unsigned int write, float target,
                             float step, float ceiling) {
    if (j > 0) {
        unsigned int last = (write + (unsigned int) j - 1u) & CROSSFEED_DELAY_RING_MASK;
        crossfeed_lp[0] = crossfeed_delay_ring[0][last];
        crossfeed_lp[1] = crossfeed_delay_ring[1][last];
    }
    crossfeed_delay_write = (write + (unsigned int) j) & CROSSFEED_DELAY_RING_MASK;
    for (; j < frames; j++) crossfeed_frame(f + j * 2, target, step, ceiling);
}

/* Output of frame i: x plus k times the delayed opposite low-pass minus its own. */
static inline void crossfeed_out(const float * x, unsigned int slot, unsigned int tap, float k,
                                 float * y0, float * y1) {
    const float * r0 = crossfeed_delay_ring[0];
    const float * r1 = crossfeed_delay_ring[1];
    unsigned int old = (slot - tap) & CROSSFEED_DELAY_RING_MASK;
    *y0 = crossfeed_mix_sample(x[0], k, r1[old], r0[slot]);
    *y1 = crossfeed_mix_sample(x[1], k, r0[old], r1[slot]);
}

/* One frame with the full checks. False when it was not finite and the rest
 * of the chunk has already gone through crossfeed_frame. */
static bool crossfeed_finish(float * f, size_t j, size_t frames, unsigned int write, unsigned int tap,
                             float k, float target, float step, float ceiling) {
    float y0, y1;
    crossfeed_out(f + j * 2, (write + (unsigned int) j) & CROSSFEED_DELAY_RING_MASK, tap, k, &y0, &y1);
    if (!isfinite(y0) || !isfinite(y1)) {
        crossfeed_resume(f, j, frames, write, target, step, ceiling);
        return false;
    }
    crossfeed_limit(f[j * 2], f[j * 2 + 1], &y0, &y1, ceiling);
    f[j * 2] = y0;
    f[j * 2 + 1] = y1;
    return true;
}

/* crossfeed_frame over a stereo chunk, same results. Steady chunks run as
 * two passes: the low-pass recurrence into the delay line, then the mix as
 * independent frames two at a time. Frames past the ceiling or non-finite
 * take the exact per-frame handling; a non-finite frame hands the rest of
 * the chunk to crossfeed_frame. Stereo only, as crossfeed always is. */
__attribute__((noinline)) static void crossfeed_chunk(float * f, size_t frames, float target,
                                                      float step, float ceiling) {
    if (!crossfeed_steady(target, frames)) {
        for (size_t i = 0; i < frames; i++) crossfeed_frame(f + i * 2, target, step, ceiling);
        return;
    }
    const float k = crossfeed_mix * (float) PEQ_CROSSFEED_MAX_BLEND;
    const float alpha = crossfeed_alpha;
    /* Sum of squares under this means every output is well inside the ceiling
     * (a NaN or overflow fails it too). Anything else is checked exactly. */
    const float safe = ceiling * ceiling * 0.99f;
    const unsigned int write = crossfeed_delay_write, tap = crossfeed_tap_target;
    float * r0 = crossfeed_delay_ring[0];
    float * r1 = crossfeed_delay_ring[1];
    float lp0 = crossfeed_lp[0], lp1 = crossfeed_lp[1];
    for (size_t i = 0; i < frames; i++) {
        unsigned int slot = (write + (unsigned int) i) & CROSSFEED_DELAY_RING_MASK;
        lp0 = crossfeed_lp_step(lp0, f[i * 2], alpha);
        lp1 = crossfeed_lp_step(lp1, f[i * 2 + 1], alpha);
        r0[slot] = lp0;
        r1[slot] = lp1;
    }
    size_t i = 0;
    for (; i + 2 <= frames; i += 2) {
        unsigned int slot = (write + (unsigned int) i) & CROSSFEED_DELAY_RING_MASK;
        float ya0, ya1, yb0, yb1;
        crossfeed_out(f + i * 2, slot, tap, k, &ya0, &ya1);
        crossfeed_out(f + i * 2 + 2, (slot + 1u) & CROSSFEED_DELAY_RING_MASK, tap, k, &yb0, &yb1);
        if ((ya0 * ya0 + ya1 * ya1) + (yb0 * yb0 + yb1 * yb1) <= safe) {
            f[i * 2] = ya0; f[i * 2 + 1] = ya1; f[i * 2 + 2] = yb0; f[i * 2 + 3] = yb1;
            continue;
        }
        for (size_t j = i; j < i + 2; j++)
            if (!crossfeed_finish(f, j, frames, write, tap, k, target, step, ceiling)) return;
    }
    if (i < frames && !crossfeed_finish(f, i, frames, write, tap, k, target, step, ceiling)) return;
    crossfeed_lp[0] = lp0;
    crossfeed_lp[1] = lp1;
    crossfeed_delay_write = (write + (unsigned int) frames) & CROSSFEED_DELAY_RING_MASK;
}

/* Normalized mid/side matrix. For width > 1 the reciprocal provides
 * headroom: the absolute coefficients sum to one, so widening cannot
 * increase a frame's peak. The center becomes quieter when widened.
 * Unity is an exact no-op; mono buffers never enter this matrix. */
static void stereo_width_coeffs(float width, float * direct, float * cross) {
    if (width > 1.0f) {
        float inverse = 1.0f / width;
        *direct = (1.0f + inverse) * 0.5f;
        *cross = (inverse - 1.0f) * 0.5f;
    } else {
        *direct = (1.0f + width) * 0.5f;
        *cross = (1.0f - width) * 0.5f;
    }
}

/* One output channel of the width matrix; shared by both width paths. */
static inline float stereo_width_mix(float own, float other, float direct, float cross) {
    return own * direct + other * cross;
}

static void stereo_width_frame(float * samples, float target, float step,
                                float * direct, float * cross) {
    if (stereo_width_current != target) {
        if (stereo_width_current < target)
            stereo_width_current = fminf(target, stereo_width_current + step);
        else
            stereo_width_current = fmaxf(target, stereo_width_current - step);
        stereo_width_coeffs(stereo_width_current, direct, cross);
    }
    if (stereo_width_current == 1.0f) return;
    float left = samples[0], right = samples[1];
    samples[0] = stereo_width_mix(left, right, *direct, *cross);
    samples[1] = stereo_width_mix(right, left, *direct, *cross);
}

/* stereo_width_frame over a stereo chunk, same results. Frames still ramping
 * go one by one; once the width has settled the matrix is the same for every
 * frame, two at a time (and nothing at all at exactly 1). */
__attribute__((noinline)) static void stereo_width_chunk(float * f, size_t frames, float target,
                                                         float step, float * direct, float * cross) {
    size_t i = 0;
    for (; i < frames && stereo_width_current != target; i++)
        stereo_width_frame(f + i * 2, target, step, direct, cross);
    if (stereo_width_current == 1.0f) return;
    const float d = *direct, c = *cross;
    for (; i + 2 <= frames; i += 2) {
        float l0 = f[i * 2], r0 = f[i * 2 + 1], l1 = f[i * 2 + 2], r1 = f[i * 2 + 3];
        f[i * 2] = stereo_width_mix(l0, r0, d, c);
        f[i * 2 + 1] = stereo_width_mix(r0, l0, d, c);
        f[i * 2 + 2] = stereo_width_mix(l1, r1, d, c);
        f[i * 2 + 3] = stereo_width_mix(r1, l1, d, c);
    }
    if (i < frames) {
        float l = f[i * 2], r = f[i * 2 + 1];
        f[i * 2] = stereo_width_mix(l, r, d, c);
        f[i * 2 + 1] = stereo_width_mix(r, l, d, c);
    }
}

/* Attenuates the opposite channel off center; never boosts either channel. */
static void balance_gains(float balance, float * left, float * right) {
    *left = balance > 0.0f ? 1.0f - balance : 1.0f;
    *right = balance < 0.0f ? 1.0f + balance : 1.0f;
}

static void balance_frame(float * samples, float target, float step,
                          float * left, float * right) {
    if (balance_current != target) {
        if (balance_current < target)
            balance_current = fminf(target, balance_current + step);
        else
            balance_current = fmaxf(target, balance_current - step);
        balance_gains(balance_current, left, right);
    }
    if (balance_current == 0.0f) return;
    samples[0] *= *left;
    samples[1] *= *right;
}

/* balance_frame over a stereo chunk. Frames still ramping run one by one; once
 * settled, both gains stay constant across the rest of the chunk. */
__attribute__((noinline)) static void balance_chunk(float * f, size_t frames, float target,
                                                    float step, float * left, float * right) {
    size_t i = 0;
    for (; i < frames && balance_current != target; i++)
        balance_frame(f + i * 2, target, step, left, right);
    if (balance_current == 0.0f) return;
    const float gl = *left, gr = *right;
    for (; i + 2 <= frames; i += 2) {
        f[i * 2] *= gl;
        f[i * 2 + 1] *= gr;
        f[i * 2 + 2] *= gl;
        f[i * 2 + 3] *= gr;
    }
    if (i < frames) {
        f[i * 2] *= gl;
        f[i * 2 + 1] *= gr;
    }
}

const peq_band_t * peq_get_band(int index) {
    if (index < 0 || index >= PEQ_NUM_BANDS) return NULL;
    return &bands[index];
}

void peq_set_band(int index, double freq_hz, double gain_db, double q) {
    if (index < 0 || index >= PEQ_NUM_BANDS) return;
    if (!band_params_valid(freq_hz, gain_db, q)) return;
    bands[index].freq_hz = freq_hz;
    bands[index].gain_db = clamp_gain(gain_db);
    bands[index].q = q;
    peq_publish();
}

void peq_set_band_type(int index, peq_band_type_t type) {
    if (index < 0 || index >= PEQ_NUM_BANDS) return;
    bands[index].type = type;
    peq_publish();
}

void peq_set_band_enabled(int index, bool enabled) {
    if (index < 0 || index >= PEQ_NUM_BANDS) return;
    bands[index].enabled = enabled;
    peq_publish();
}

/* The manual filters must not resume with histories from before MSEB took
 * ownership of tone processing. Crossfeed remains independent, but primes
 * its history against the new signal at this processing boundary. */
static void sync_mseb_ownership(bool active) {
    static bool previous;
    if (active != previous) {
        memset(state, 0, sizeof(state));
        limiter_gain = 1.0f;
        atomic_store_explicit(&crossfeed_discontinuity, true, memory_order_relaxed);
    }
    previous = active;
}

/* Stereo-linked limiter step for one frame; returns the gain to apply. The
 * float release stalls once (1 - gain) * (1 - release) drops under half an ulp
 * of 1, i.e. at about 3e-8 / (1 - release): 0.99993 at 44.1 kHz, 0.99971 at
 * 192 kHz and lower still above that. With the soundstage on, snap = true
 * lands it on exactly 1 from within 1.5e-7 / (1 - release) of it, which is
 * under 0.03 dB at 384 kHz; that lets the stage skip the limiter. EQ-only
 * output keeps the plain envelope. */
static inline float limiter_step(float gain, float peak, float ceiling, float attack, float release,
                                 bool snap) {
    float desired = peak > ceiling ? ceiling / peak : 1.0f;
    float coeff = desired < gain ? attack : release;
    gain = coeff * gain + (1.0f - coeff) * desired;
    if (snap && desired == 1.0f && gain > cached_limiter_snap) gain = 1.0f;
    return gain;
}

static inline float limiter_next(float peak, float ceiling, float attack, float release, bool snap) {
    limiter_gain = limiter_step(limiter_gain, peak, ceiling, attack, release, snap);
    return limiter_gain;
}

#define STAGE_CHUNK 256

/* Sample conversion in groups of 8 with distinct temporaries. Written as one
 * statement per element the compiler reuses a single FPU register and every
 * conversion waits for the previous one; this form overlaps them. */
#define CONVERT_GROUP(NAME, FROM, TO, CAST_IN, CAST_OUT)                              \
    static void NAME(TO * dst, const FROM * src, size_t count) {                      \
        size_t k = 0;                                                                 \
        for (; k + 8 <= count; k += 8) {                                              \
            FROM a0 = src[k], a1 = src[k + 1], a2 = src[k + 2], a3 = src[k + 3];      \
            FROM a4 = src[k + 4], a5 = src[k + 5], a6 = src[k + 6], a7 = src[k + 7];  \
            TO t0 = CAST_OUT CAST_IN a0, t1 = CAST_OUT CAST_IN a1;                    \
            TO t2 = CAST_OUT CAST_IN a2, t3 = CAST_OUT CAST_IN a3;                    \
            TO t4 = CAST_OUT CAST_IN a4, t5 = CAST_OUT CAST_IN a5;                    \
            TO t6 = CAST_OUT CAST_IN a6, t7 = CAST_OUT CAST_IN a7;                    \
            dst[k] = t0; dst[k + 1] = t1; dst[k + 2] = t2; dst[k + 3] = t3;           \
            dst[k + 4] = t4; dst[k + 5] = t5; dst[k + 6] = t6; dst[k + 7] = t7;       \
        }                                                                             \
        for (; k < count; k++) dst[k] = CAST_OUT CAST_IN src[k];                      \
    }
CONVERT_GROUP(s16_to_float, int16_t, float, , (float))
CONVERT_GROUP(s32_to_float, int32_t, float, , (float))
/* Float to integer in groups of 8, the same overlap as the conversions in. */
#define ROUND_GROUP(NAME, TO)                                                         \
    static void NAME(TO * dst, const float * src, size_t count) {                     \
        size_t k = 0;                                                                 \
        for (; k + 8 <= count; k += 8) {                                              \
            long t[8];                                                                \
            float_round8(src + k, t);                                                 \
            dst[k] = (TO) t[0]; dst[k + 1] = (TO) t[1]; dst[k + 2] = (TO) t[2];       \
            dst[k + 3] = (TO) t[3]; dst[k + 4] = (TO) t[4]; dst[k + 5] = (TO) t[5];   \
            dst[k + 6] = (TO) t[6]; dst[k + 7] = (TO) t[7];                           \
        }                                                                             \
        for (; k < count; k++) dst[k] = (TO) float_round(src[k]);                     \
    }
ROUND_GROUP(float_to_s16, int16_t)
ROUND_GROUP(float_to_s32, int32_t)

/* Per-block settings for EQ, crossfeed, final width and balance. */
typedef struct {
    int channels;
    bool eq_off, cross_active, width_active, balance_active;
    float preamp, cross_target, cross_step, width, width_step, width_direct, width_cross;
    float balance, balance_step, balance_left, balance_right;
    float ceiling;
} chain_t;

static void chain_begin(chain_t * c, int channels, bool eq_off, bool cross_active,
                        bool width_active, float width, bool balance_active, float balance,
                        float cross_target, unsigned int sample_rate, float ceiling) {
    unsigned int rate_for_ramp = sample_rate ? sample_rate : 48000;
    c->channels = channels;
    c->eq_off = eq_off;
    c->cross_active = cross_active;
    c->width_active = width_active;
    c->balance_active = balance_active;
    c->preamp = eq_off ? 1.0f : cached_preamp_linear;
    c->cross_target = cross_target;
    c->width = width;
    c->balance = balance;
    c->ceiling = ceiling;
    stereo_width_coeffs(stereo_width_current, &c->width_direct, &c->width_cross);
    balance_gains(balance_current, &c->balance_left, &c->balance_right);
    c->width_step = 2.0f / (STEREO_WIDTH_RAMP_SEC * (float) rate_for_ramp);
    c->balance_step = 2.0f / (BALANCE_RAMP_SEC * (float) rate_for_ramp);
    c->cross_step = 1.0f / ((float) PEQ_CROSSFEED_RAMP_SEC * (float) rate_for_ramp);
    if (cross_active) {
        crossfeed_update_alpha(sample_rate);
        crossfeed_update_tap(sample_rate);
    }
}

/* One band over a whole chunk, one channel at a time (stride = channel count).
 * Coefficients and state stay in registers for the whole run instead of being
 * reloaded per sample; the maths and its order per sample are unchanged. */
static void band_run(const biquad_coeffs_t * k, biquad_state_t * s, float * f, size_t frames,
                     size_t stride) {
    const float b0 = k->b0, b1 = k->b1, b2 = k->b2, a1 = k->a1, a2 = k->a2;
    float x1 = s->x1, x2 = s->x2, y1 = s->y1, y2 = s->y2;
    for (size_t i = 0; i < frames; i++, f += stride) {
        float x0 = *f;
        float y0 = b0 * x0 + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1;
        x1 = x0;
        y2 = y1;
        y1 = y0;
        *f = y0;
    }
    s->x1 = x1;
    s->x2 = x2;
    s->y1 = y1;
    s->y2 = y2;
}

/* Stereo, in two passes over the chunk. The feed-forward part of every frame
 * needs only inputs, so it runs first with nothing waiting on anything; the
 * recurrence then does just two products and two subtractions per sample,
 * both channels side by side. Each pass takes two frames per step to avoid
 * register shuffles. Per-sample maths and order are unchanged. Kept out of
 * line: inlined, the compiler spills through integer registers and loses
 * a third of the gain. */
__attribute__((noinline)) static void band_run_stereo(const biquad_coeffs_t * k, biquad_state_t * l,
                                                      biquad_state_t * r, float * f, size_t frames) {
    float ff[2 * STAGE_CHUNK];
    const float b0 = k->b0, b1 = k->b1, b2 = k->b2;
    float lx1 = l->x1, lx2 = l->x2, rx1 = r->x1, rx2 = r->x2;
    size_t i = 0;
    for (; i + 2 <= frames; i += 2) {
        float la = f[2 * i], ra = f[2 * i + 1], lb = f[2 * i + 2], rb = f[2 * i + 3];
        ff[2 * i] = (b0 * la + b1 * lx1) + b2 * lx2;
        ff[2 * i + 1] = (b0 * ra + b1 * rx1) + b2 * rx2;
        ff[2 * i + 2] = (b0 * lb + b1 * la) + b2 * lx1;
        ff[2 * i + 3] = (b0 * rb + b1 * ra) + b2 * rx1;
        lx2 = la; lx1 = lb; rx2 = ra; rx1 = rb;
    }
    for (; i < frames; i++) {
        float lx0 = f[2 * i], rx0 = f[2 * i + 1];
        ff[2 * i] = (b0 * lx0 + b1 * lx1) + b2 * lx2;
        ff[2 * i + 1] = (b0 * rx0 + b1 * rx1) + b2 * rx2;
        lx2 = lx1; lx1 = lx0; rx2 = rx1; rx1 = rx0;
    }
    /* Declared here so the first pass does not hold these registers. */
    const float a1 = k->a1, a2 = k->a2;
    float ly1 = l->y1, ly2 = l->y2, ry1 = r->y1, ry2 = r->y2;
    for (i = 0; i + 2 <= frames; i += 2) {
        float la = (ff[2 * i] - a1 * ly1) - a2 * ly2;
        float ra = (ff[2 * i + 1] - a1 * ry1) - a2 * ry2;
        float lb = (ff[2 * i + 2] - a1 * la) - a2 * ly1;
        float rb = (ff[2 * i + 3] - a1 * ra) - a2 * ry1;
        f[2 * i] = la; f[2 * i + 1] = ra; f[2 * i + 2] = lb; f[2 * i + 3] = rb;
        ly2 = la; ly1 = lb; ry2 = ra; ry1 = rb;
    }
    for (; i < frames; i++) {
        float ly0 = (ff[2 * i] - a1 * ly1) - a2 * ly2;
        float ry0 = (ff[2 * i + 1] - a1 * ry1) - a2 * ry2;
        ly2 = ly1; ly1 = ly0; ry2 = ry1; ry1 = ry0;
        f[2 * i] = ly0; f[2 * i + 1] = ry0;
    }
    l->x1 = lx1; l->x2 = lx2; l->y1 = ly1; l->y2 = ly2;
    r->x1 = rx1; r->x2 = rx2; r->y1 = ry1; r->y2 = ry2;
}

/* Preamp -> bands -> crossfeed over interleaved float frames, in place, one
 * band at a time over the whole chunk. Crossfeed is a frequency-dependent
 * opposite-channel mix; width is a broadband mid/side matrix applied after the
 * soundstage. */
static void chain_chunk(chain_t * c, float * f, size_t frames) {
    const size_t ch = (size_t) c->channels;
    const size_t samples = frames * ch;
    for (size_t i = 0; i < samples; i++) f[i] *= c->preamp;
    for (int band = 0; band < PEQ_NUM_BANDS && !c->eq_off; band++) {
        if (!live.bands[band].enabled) continue;
        if (ch == 2) {
            band_run_stereo(&coeffs[band], &state[band][0], &state[band][1], f, frames);
            continue;
        }
        for (size_t k = 0; k < ch; k++) band_run(&coeffs[band], &state[band][k], f + k, frames, ch);
    }
    /* Discard non-finite samples to prevent NaN or Inf from poisoning the
     * limiter gain or cascading through biquad filters. */
    bool reset = false;
    for (size_t i = 0; i < samples; i++) {
        if (!isfinite(f[i])) { f[i] = 0.0f; reset = true; }
    }
    if (reset) memset(state, 0, sizeof(state));
    if (c->cross_active) {
        crossfeed_chunk(f, frames, c->cross_target, c->cross_step, c->ceiling);
    }
}

/* Stereo-linked gain reduction: both channels of a frame share one envelope,
 * driven by whichever is louder, so a hard-panned transient does not tug the
 * stereo image. The hard clamp catches single-sample transients before the
 * envelope reacts. Leaves the clamped floats in place. */
static void limit_chunk(float * f, size_t frames, int channels, float ceiling, float lo, float hi,
                        bool snap) {
    if (limiter_gain == 1.0f && float_top_bits(f, frames * (size_t) channels) <= float_abs_bits(ceiling) &&
        limiter_step(1.0f, 0.0f, ceiling, cached_attack_coeff, cached_release_coeff, snap) == 1.0f) {
        /* Every sample is inside the ceiling and the envelope sits at 1 and
         * stays there, so the loop below would multiply by exactly 1 and
         * clamp nothing. */
        return;
    }
    for (size_t i = 0; i < frames; i++) {
        float * frame = f + i * (size_t) channels;
        float peak = 0.0f;
        for (int ch = 0; ch < channels; ch++) {
            float a = fabsf(frame[ch]);
            if (a > peak) peak = a;
        }
        float gain = limiter_next(peak, ceiling, cached_attack_coeff, cached_release_coeff, snap);
        for (int ch = 0; ch < channels; ch++) {
            float v = frame[ch] * gain;
            frame[ch] = v > hi ? hi : v < lo ? lo : v;
        }
    }
}

static void chunk_in(const void * buf, bool s32, size_t first, size_t count, float * f) {
    if (s32) s32_to_float(f, (const int32_t *) buf + first, count);
    else s16_to_float(f, (const int16_t *) buf + first, count);
}

static void chunk_out(void * buf, bool s32, size_t first, size_t count, const float * f) {
    if (s32) float_to_s32((int32_t *) buf + first, f, count);
    else float_to_s16((int16_t *) buf + first, f, count);
}

/* The whole block in chunks of floats: chain (when anything in it is on),
 * then the soundstage, then the limiter. With the stage on and every output
 * within the ceiling while the limiter idles, the limiter would apply a gain
 * of exactly 1, so the chunk is only converted. */
static void process_chunks(void * buf, bool s32, size_t frames, chain_t * c, bool use_chain,
                           bool stage) {
    const size_t ch = (size_t) c->channels;
    const float ceiling = s32 ? LIMITER_CEILING_S32 : LIMITER_CEILING;
    float f[PEQ_MAX_CHANNELS * STAGE_CHUNK];
    for (size_t off = 0; off < frames; off += STAGE_CHUNK) {
        size_t n = frames - off < STAGE_CHUNK ? frames - off : STAGE_CHUNK;
        chunk_in(buf, s32, off * ch, n * ch, f);
        if (use_chain) chain_chunk(c, f, n);
        bool stage_changed = stage && soundstage_frames(f, n, ceiling);
        /* Fold after spatial effects so both output channels stay equal. */
        if (c->width_active)
            stereo_width_chunk(f, n, c->width, c->width_step, &c->width_direct, &c->width_cross);
        if (c->balance_active)
            balance_chunk(f, n, c->balance, c->balance_step, &c->balance_left, &c->balance_right);
        if (stage && !stage_changed && limiter_gain == 1.0f) {
            chunk_out(buf, s32, off * ch, n * ch, f);
            continue;
        }
        limit_chunk(f, n, c->channels, ceiling, s32 ? -8388608.0f : -32768.0f,
                    s32 ? 8388607.0f : 32767.0f, stage);
        chunk_out(buf, s32, off * ch, n * ch, f);
    }
}

/* What a block needs, decided before any sample is touched. */
typedef struct {
    bool eq_off, cross_active, width_active, balance_active, use_chain, stage;
    float cross_target, width, balance;
} plan_t;

/* Fills the plan and settles the idle state. Returns false when the block
 * must pass untouched, bit-perfect. */
static bool plan_block(plan_t * p, size_t frame_count, int channels, unsigned int sample_rate,
                       bool s32, bool mseb_active) {
    /* The soundstage is independent of bypass and of MSEB ownership. */
    p->stage = soundstage_begin_block(sample_rate, channels, s32, frame_count);
    p->eq_off = mseb_active || atomic_load_explicit(&bypass, memory_order_relaxed) ||
                atomic_load_explicit(&locked_off, memory_order_relaxed);
    p->width = effective_width(p->eq_off);
    p->width_active = channels == 2 && (p->width != 1.0f || stereo_width_current != 1.0f);
    p->balance = (float) peq_get_balance();
    p->balance_active = channels == 2 && (p->balance != 0.0f || balance_current != 0.0f);
    p->cross_target = (float) peq_get_crossfeed();
    p->cross_active = channels == 2 && (p->cross_target != 0.0f || crossfeed_mix != 0.0f);
    if (!p->cross_active) {
        crossfeed_clear_audio_state();
        crossfeed_drop_discontinuity();
    } else crossfeed_consume_discontinuity(true);
    bool any_enabled = false;
    for (int i = 0; i < PEQ_NUM_BANDS; i++) {
        if (!p->eq_off && live.bands[i].enabled) { any_enabled = true; break; }
    }
    p->use_chain = any_enabled || (!p->eq_off && live.preamp_db != 0.0) || p->width_active ||
                   p->balance_active || p->cross_active;
    if (!p->use_chain && !p->stage) {
        limiter_gain = 1.0f;
        return false;
    }
    return true;
}

/* Shared body of peq_process and peq_process_s32; MSEB has already run. */
static void process_block(void * buf, bool s32, size_t frame_count, int channels,
                          unsigned int sample_rate, bool mseb_active) {
    if (channels < 1 || channels > PEQ_MAX_CHANNELS) return;
    take_published();
    sync_mseb_ownership(mseb_active);
    plan_t plan;
    if (!plan_block(&plan, frame_count, channels, sample_rate, s32, mseb_active)) return;

    if (last_call_was_s32 != s32 || channels != last_processed_channels) {
        last_processed_channels = channels;
        limiter_gain = 1.0f;
        memset(state, 0, sizeof(state));
        crossfeed_lp[0] = 0.0f;
        crossfeed_lp[1] = 0.0f;
        crossfeed_delay_primed = false;
        if (plan.cross_active) crossfeed_prime = true;
        last_call_was_s32 = s32;
    }

    if (live_coeffs_stale || sample_rate != coeffs_sample_rate) recompute_all_coeffs(sample_rate);

    chain_t chain;
    chain_begin(&chain, channels, plan.eq_off, plan.cross_active, plan.width_active,
                plan.width, plan.balance_active, plan.balance, plan.cross_target, sample_rate,
                s32 ? LIMITER_CEILING_S32 : LIMITER_CEILING);
    process_chunks(buf, s32, frame_count, &chain, plan.use_chain, plan.stage);
}

void peq_process(int16_t * buf, size_t frame_count, int channels, unsigned int sample_rate) {
    const bool mseb_active = mseb_process(buf, frame_count, channels, sample_rate);
    process_block(buf, false, frame_count, channels, sample_rate, mseb_active);
}

void peq_process_s32(int32_t * buf, size_t frame_count, int channels, unsigned int sample_rate) {
    const bool mseb_active = mseb_process_s32(buf, frame_count, channels, sample_rate);
    process_block(buf, true, frame_count, channels, sample_rate, mseb_active);
}

bool peq_load_from_path(const char * path) {
    FILE * f = fopen(path, "r");
    if (!f) return false;

    double loaded_width = 1.0; /* Older profiles are neutral, never inherit width. */
    double loaded_crossfeed = 0.0; /* Older profiles are off, never inherit crossfeed. */
    int loaded_crossfeed_angle = 0; /* Older profiles keep legacy zero delay. */
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';

        char * eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char * key = line;
        const char * value = eq + 1;

        if (strcmp(key, "bypass") == 0) {
            bypass = (strcmp(value, "1") == 0);
            continue;
        }
        if (strcmp(key, "preamp") == 0) {
            double parsed;
            if (parse_finite(value, &parsed)) preamp_db = clamp_gain(parsed);
            continue;
        }

        if (strcmp(key, "stereo_width") == 0) {
            double parsed;
            if (parse_finite(value, &parsed)) loaded_width = parsed;
            continue;
        }

        if (strcmp(key, "crossfeed") == 0) {
            double parsed;
            if (parse_finite(value, &parsed)) loaded_crossfeed = parsed;
            continue;
        }

        if (strcmp(key, "crossfeed_angle") == 0) {
            char * end;
            errno = 0;
            long parsed = strtol(value, &end, 10);
            bool parsed_number = end != value && errno != ERANGE;
            while (*end == ' ' || *end == '\t' || *end == '\r') end++;
            if (parsed_number && *end == '\0' &&
                (parsed == 0 || parsed == 30 || parsed == 45 || parsed == 60 || parsed == 90))
                loaded_crossfeed_angle = (int) parsed;
            else
                loaded_crossfeed_angle = 0;
            continue;
        }

        int index;
        char field[16];
        if (sscanf(key, "band%d_%15s", &index, field) == 2 && index >= 0 && index < PEQ_NUM_BANDS) {
            double parsed;
            if (!parse_finite(value, &parsed)) continue;
            peq_band_t band = bands[index];
            if (strcmp(field, "freq") == 0) band.freq_hz = parsed;
            else if (strcmp(field, "gain") == 0) band.gain_db = clamp_gain(parsed);
            else if (strcmp(field, "q") == 0) band.q = parsed;
            else if (strcmp(field, "type") == 0) band.type = (peq_band_type_t) atoi(value);
            else if (strcmp(field, "enabled") == 0) band.enabled = (strcmp(value, "1") == 0);
            if (band_params_valid(band.freq_hz, band.gain_db, band.q)) bands[index] = band;
        }
    }

    fclose(f);
    peq_set_stereo_width(loaded_width);
    peq_set_crossfeed(loaded_crossfeed);
    peq_set_crossfeed_angle(loaded_crossfeed_angle);
    peq_publish();
    return true;
}

/* rename() alone is not durable against an unclean shutdown/crash -- the
 * directory entry update needs its own fsync, same requirement every other
 * atomic-write path in this codebase already handles (settings.c's
 * fsync_settings_dir(), library_fsync_dir()'s other callers). Generic over
 * the parent directory rather than a fixed path since peq_save_to_path()
 * writes both the always-current autosave file (/usr/data) and named
 * profiles (wherever the caller's directory lives). Best-effort: a failure
 * here does not fail the save the caller already completed and reported. */
static void peq_fsync_parent_dir(const char * path) {
    char dir[520];
    snprintf(dir, sizeof(dir), "%s", path);
    char * slash = strrchr(dir, '/');
    if (!slash) return;
    if (slash == dir) slash[1] = '\0'; /* "/name" -> "/" */
    else *slash = '\0';
    library_fsync_dir(dir);
}

bool peq_save_to_path(const char * path) {
    char tmp_path[520];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);

    FILE * f = fopen(tmp_path, "w");
    if (!f) return false;

    fprintf(f, "bypass=%d\n", bypass ? 1 : 0);
    fprintf(f, "preamp=%.2f\n", preamp_db);
    fprintf(f, "stereo_width=%.6f\n", peq_get_stereo_width());
    fprintf(f, "crossfeed=%.6f\n", peq_get_crossfeed());
    fprintf(f, "crossfeed_angle=%d\n", peq_get_crossfeed_angle());
    for (int i = 0; i < PEQ_NUM_BANDS; i++) {
        fprintf(f, "band%d_freq=%.2f\n", i, bands[i].freq_hz);
        fprintf(f, "band%d_gain=%.2f\n", i, bands[i].gain_db);
        fprintf(f, "band%d_q=%.3f\n", i, bands[i].q);
        fprintf(f, "band%d_type=%d\n", i, (int) bands[i].type);
        fprintf(f, "band%d_enabled=%d\n", i, bands[i].enabled ? 1 : 0);
    }

    /* Ensure stdio buffers and SD card writes have completed before reporting success. */
    bool write_ok = !ferror(f) && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) write_ok = false;
    if (!write_ok) {
        fprintf(stderr, "peq: failed writing '%s': %s\n", tmp_path, strerror(errno));
        unlink(tmp_path);
        return false;
    }

    /* Rename temp file to target. On filesystems where atomic overwrite via
     * rename() is not supported when target exists, fall back to staging a
     * backup copy and restoring it if installation fails. */
    if (rename(tmp_path, path) == 0) {
        peq_fsync_parent_dir(path);
        return true;
    }
    int direct_rename_errno = errno;
    if (access(path, F_OK) != 0) {
        fprintf(stderr, "peq: rename '%s' -> '%s' failed: %s\n", tmp_path, path, strerror(direct_rename_errno));
        unlink(tmp_path);
        return false;
    }

    char backup_path[520];
    snprintf(backup_path, sizeof(backup_path), "%s.bak", path);
    unlink(backup_path); /* stale backup from an interrupted older attempt */
    if (rename(path, backup_path) != 0) {
        fprintf(stderr, "peq: could not stage existing profile '%s': %s\n", path, strerror(errno));
        unlink(tmp_path);
        return false;
    }
    if (rename(tmp_path, path) != 0) {
        int install_errno = errno;
        if (rename(backup_path, path) != 0)
            fprintf(stderr, "peq: CRITICAL: rollback '%s' failed: %s\n", path, strerror(errno));
        fprintf(stderr, "peq: could not install replacement '%s': %s\n", path, strerror(install_errno));
        unlink(tmp_path);
        return false;
    }
    unlink(backup_path);
    peq_fsync_parent_dir(path);
    return true;
}

void peq_load(void) {
    peq_load_from_path(PEQ_FILE_PATH);
}

void peq_save(void) {
    peq_save_to_path(PEQ_FILE_PATH);
}

static bool is_peq_file(const char * name) {
    const char * ext = strrchr(name, '.');
    return ext && strcmp(ext, ".peq") == 0;
}

static int compare_paths(const void * a, const void * b) {
    const char * const * pa = (const char * const *) a;
    const char * const * pb = (const char * const *) b;
    return strcmp(*pa, *pb);
}

/* Flat (non-recursive) scan, unlike text_reader.c's recursive one -- named
 * profiles are meant to sit directly in one dedicated folder the user
 * manages, not scattered across the whole SD card. Caller owns *out_paths
 * (free each entry, then the array). Returns false if root can't be read
 * (including "doesn't exist yet" -- see peq_profiles_dir_ensure()) or has
 * no .peq files. */
bool peq_scan_profiles(const char * root, char *** out_paths, int * out_count) {
    DIR * dir = opendir(root);
    if (!dir) return false;

    char ** paths = NULL;
    int count = 0;
    int capacity = 0;

    struct dirent * de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (!is_peq_file(de->d_name)) continue;

        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s/%s", root, de->d_name);

        struct stat st;
        if (stat(full_path, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        if (count == capacity) {
            int new_capacity = capacity ? capacity * 2 : 16;
            char ** new_paths = realloc(paths, sizeof(char *) * (size_t) new_capacity);
            if (!new_paths) break;
            paths = new_paths;
            capacity = new_capacity;
        }
        char * path = strdup(full_path);
        if (!path) break;
        paths[count++] = path;
    }
    closedir(dir);

    if (count == 0) {
        free(paths);
        return false;
    }

    qsort(paths, (size_t) count, sizeof(char *), compare_paths);
    *out_paths = paths;
    *out_count = count;
    return true;
}
