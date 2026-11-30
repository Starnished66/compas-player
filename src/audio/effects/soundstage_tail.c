#include "soundstage_internal.h"
#include "biquad_cookbook.h"

#include <math.h>
#include <string.h>

/* Late tail of the room: an eight-line feedback delay network (Hadamard
 * mixing, a one-pole low-pass in every line) fed from the same low-passed
 * bus as the early reflections. The room size sets the decay time, the
 * damping makes high frequencies decay faster, and the output taps are
 * orthogonal sign patterns so left and right are decorrelated. It runs at
 * a fraction of the rate of the reflection ring: one network step per few
 * blocks, with the output interpolated in between. */

static const double line_ms[SS_TAIL_LINES] = { 23.3, 31.1, 38.9, 47.3, 55.9, 64.7, 73.9, 83.7 };
#define TAIL_DC_HZ 25.0
#define TAIL_RT60_MIN 0.55 /* seconds at room size 0; four times that at 1 */
#define TAIL_HF_HZ 4000.0 /* where the damping ratio is defined */
#define TAIL_PRIME_SLACK 40u /* largest gap between primes below 4000 is 34 */

/* Smallest prime at or above n: unrelated line lengths keep echoes from stacking. */
static unsigned int ss_prime_from(unsigned int n) {
    for (;; n++) {
        bool prime = n > 1;
        for (unsigned int d = 2; prime && d * d <= n; d++) prime = n % d != 0;
        if (prime) return n;
    }
}

void ss_tail_clear(ss_t * s) {
    ss_tail_t * t = &s->tail;
    if (!t->live) return;
    memset(t->pool, 0, t->used * sizeof(float));
    memset(t->lp, 0, sizeof(t->lp));
    memset(t->aa_hist, 0, sizeof(t->aa_hist));
    t->in = 0.0f;
    memset(t->prev, 0, sizeof(t->prev));
    memset(t->next, 0, sizeof(t->next));
    t->phase = 0;
    for (int k = 0; k < SS_TAIL_LINES; k++) t->cur[k] = t->start[k];
    t->dc = 0.0f;
    t->live = false;
}

/* Network rate, line lengths (scaled down if they would not fit the pool) and
 * the DC blocker; coefficients follow in the next ss_tail_update. */
void ss_tail_init(ss_t * s) {
    ss_tail_t * t = &s->tail;
    ss_tail_clear(s);
    double ring_rate = (double)s->rate / (double)s->decim;
    t->tdec = 1;
    while (ring_rate / (double)t->tdec > SS_TAIL_MAX_HZ) t->tdec++;
    t->inv_tdec = 1.0f / (float)t->tdec;
    t->rate = ring_rate / (double)t->tdec;
    double total = 0.0, fit;
    for (int k = 0; k < SS_TAIL_LINES; k++) total += line_ms[k] * 0.001 * t->rate;
    fit = (double)(SS_TAIL_POOL - SS_TAIL_LINES * TAIL_PRIME_SLACK) / total;
    if (fit > 1.0) fit = 1.0;
    t->used = 0;
    for (int k = 0; k < SS_TAIL_LINES; k++) {
        double n = floor(line_ms[k] * 0.001 * t->rate * fit + 0.5);
        unsigned int len = ss_prime_from(n < 2.0 ? 2u : (unsigned int)n);
        t->start[k] = t->cur[k] = t->pool + t->used;
        t->end[k] = t->start[k] + len;
        t->used += len;
    }
    t->dc_k = (float)(1.0 - exp(-2.0 * M_PI * TAIL_DC_HZ / t->rate));
    /* Fourth-order Butterworth at 0.3 of the step rate, run at the ring rate:
     * without it, bus content above the step rate's Nyquist folds down into
     * the tail as tones that were never in the music. */
    static const double aa_q[2] = { 0.5412, 1.3066 };
    for (int i = 0; i < 2; i++) {
        biquad_cookbook_t k = biquad_cookbook(BIQUAD_COOKBOOK_LOW_PASS,
                                              2.0 * M_PI * 0.3 * t->rate / ring_rate, 0.0, aa_q[i]);
        t->aa[i] = (ss_biquad_t){ (float)k.b0, (float)k.b1, (float)k.b2, (float)k.a1, (float)k.a2 };
    }
    t->built_room = t->built_damping = -1.0;
}

/* One-pole low-pass with gain q (<= 1) at angle w: the smaller root of
 * (1 - q^2) p^2 - 2 (1 - q^2 cos w) p + (1 - q^2) = 0. */
static double ss_pole_for_gain(double q, double w) {
    double q2 = q * q;
    if (q2 > 1.0 - 1e-9) return 0.0;
    double b = 1.0 - q2 * cos(w);
    double disc = b * b - (1.0 - q2) * (1.0 - q2);
    return (b - sqrt(disc > 0.0 ? disc : 0.0)) / (1.0 - q2);
}

/* Room size to decay time (0.55 s to 2.2 s) and damping to the decay of the
 * high band against the low one (1 down to 0.5): each line gets the loop
 * gain g = 10^(-3 D / RT60) at DC and the pole that makes its gain at
 * TAIL_HF_HZ equal g^(1/ratio). The output scale keeps the tail energy at
 * SS_TAIL_ENERGY whatever the decay time: the impulse response energy of
 * the network is RT60 * rate / (13.8 * sum of line lengths) for unit input
 * and output vectors, and the vectors here have N entries of size 1. */
void ss_tail_update(ss_t * s) {
    ss_tail_t * t = &s->tail;
    double room = s->sm[SS_SM_ROOM], damping = s->sm[SS_SM_DAMPING];
    if (room == t->built_room && damping == t->built_damping) return;
    t->built_room = room;
    t->built_damping = damping;
    double rt60 = TAIL_RT60_MIN * pow(4.0, room);
    double ratio = 1.0 - 0.5 * damping;
    double w = 2.0 * M_PI * fmin(TAIL_HF_HZ, 0.4 * t->rate) / t->rate;
    for (int k = 0; k < SS_TAIL_LINES; k++) {
        double g = exp(-3.0 * M_LN10 * (double)(t->end[k] - t->start[k]) / (rt60 * t->rate));
        double p = ss_pole_for_gain(pow(g, 1.0 / ratio - 1.0), w);
        t->pole[k] = (float)p;
        t->pass[k] = (float)(1.0 - p);
        t->loop[k] = (float)(g / sqrt((double)SS_TAIL_LINES));
    }
    t->out = (float)(2.0 / SS_TAIL_LINES *
                     sqrt(SS_TAIL_ENERGY * 6.0 * M_LN10 * (double)t->used / (t->rate * rt60)));
}

/* Added to the network input so no line value can decay into the denormal
 * range (about -360 dB): the flush tests on the FPU's integer path cost more
 * than the whole mixing matrix. Far below any sample step. */
#define TAIL_FLOOR 1e-18f

/* One network step: the mono bus (left plus right, filtered and averaged over
 * the step) in, tail sums out on the scale of the reflection sums, with the
 * input's DC removed. Each line's oldest sample is low-passed and scaled, the scaled values go
 * through the Hadamard matrix, and the result plus the input replaces that
 * sample. Left and right take two orthogonal sign patterns of the low-passed
 * values. */
static void ss_tail_step(ss_tail_t * t, float in, float * tl, float * tr) {
    float x = 0.25f * in, u[SS_TAIL_LINES], v[SS_TAIL_LINES];
    t->dc += t->dc_k * (x - t->dc);
    x = (x - t->dc) + TAIL_FLOOR;
#pragma GCC unroll 8
    for (int k = 0; k < SS_TAIL_LINES; k++) {
        u[k] = t->pole[k] * t->lp[k] + t->pass[k] * *t->cur[k];
        t->lp[k] = u[k];
        v[k] = t->loop[k] * u[k];
    }
    float s01 = v[0] + v[1], d01 = v[0] - v[1], s23 = v[2] + v[3], d23 = v[2] - v[3];
    float s45 = v[4] + v[5], d45 = v[4] - v[5], s67 = v[6] + v[7], d67 = v[6] - v[7];
    float a0 = s01 + s23, a1 = d01 + d23, a2 = s01 - s23, a3 = d01 - d23;
    float b0 = s45 + s67, b1 = d45 + d67, b2 = s45 - s67, b3 = d45 - d67;
    float f[SS_TAIL_LINES] = { a0 + b0, a1 + b1, a2 + b2, a3 + b3, a0 - b0, a1 - b1, a2 - b2, a3 - b3 };
#pragma GCC unroll 8
    for (int k = 0; k < SS_TAIL_LINES; k++) {
        float * p = t->cur[k];
        *p++ = f[k] + x;
        t->cur[k] = p == t->end[k] ? t->start[k] : p;
    }
    float lo = (u[0] + u[1]) + (u[2] + u[3]), hi = (u[4] + u[5]) + (u[6] + u[7]);
    float ev = (u[0] + u[1]) - (u[2] + u[3]), od = (u[4] + u[5]) - (u[6] + u[7]);
    *tl = t->out * (lo - hi);
    *tr = t->out * (ev + od);
}

/* One ring block: the bus is summed over tdec blocks, the network steps once
 * per tdec, and the sums for this block are interpolated between its last two
 * outputs (a delay of one step). */
__attribute__((noinline))
void ss_tail_block(ss_t * s, float in0, float in1, float * tl, float * tr) {
    ss_tail_t * t = &s->tail;
    t->live = true;
    float m = (in0 + in1) + TAIL_FLOOR;
    for (int i = 0; i < 2; i++) {
        const ss_biquad_t * c = &t->aa[i];
        ss_hist_t * h = &t->aa_hist[i];
        float y = (((c->b0 * m + c->b1 * h->x1) + c->b2 * h->x2) - c->a1 * h->y1) - c->a2 * h->y2;
        h->x2 = h->x1; h->x1 = m; h->y2 = h->y1; h->y1 = y;
        m = y;
    }
    t->in += m;
    if (++t->phase == t->tdec) {
        t->phase = 0;
        t->prev[0] = t->next[0];
        t->prev[1] = t->next[1];
        ss_tail_step(t, t->in * t->inv_tdec, &t->next[0], &t->next[1]);
        t->in = 0.0f;
    }
    float frac = (float)t->phase * t->inv_tdec;
    *tl = t->prev[0] + frac * (t->next[0] - t->prev[0]);
    *tr = t->prev[1] + frac * (t->next[1] - t->prev[1]);
}
