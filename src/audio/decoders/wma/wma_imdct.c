/* Computed as a DCT-IV through a half-size complex FFT (pre-twiddle, FFT,
 * post-twiddle), then unfolded to the overlapping output. */
#include "wma_imdct.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

void wma_imdct_free(imdct_tab_t * t) {
    free(t->tw);
    free(t->ftw);
    free(t->rev);
    free(t->buf);
    memset(t, 0, sizeof(*t));
}

bool wma_imdct_init(imdct_tab_t * t, int m) {
    int n2 = m / 2;
    int bits = 0;
    while ((1 << bits) < n2) bits++;
    t->m = m;
    t->tw = malloc((size_t) n2 * 2 * sizeof(float));
    t->ftw = malloc((size_t) n2 * sizeof(float)); /* n2/2 complex */
    t->rev = malloc((size_t) n2 * sizeof(uint16_t));
    t->buf = malloc((size_t) m * 2 * sizeof(float));
    if (!t->tw || !t->ftw || !t->rev || !t->buf) {
        wma_imdct_free(t);
        return false;
    }
    for (int n = 0; n < n2; n++) {
        double a = M_PI * (n + 0.125) / m; /* same angle pre and post */
        t->tw[2 * n] = (float) cos(a);
        t->tw[2 * n + 1] = (float) -sin(a);
        int r = 0;
        for (int b = 0; b < bits; b++) r |= ((n >> b) & 1) << (bits - 1 - b);
        t->rev[n] = (uint16_t) r;
    }
    for (int j = 0; j < n2 / 2; j++) {
        t->ftw[2 * j] = (float) cos(2.0 * M_PI * j / n2);
        t->ftw[2 * j + 1] = (float) -sin(2.0 * M_PI * j / n2);
    }
    return true;
}

/* In-place radix-2 FFT on interleaved complex data already in bit-reversed order. */
static void imdct_fft(const imdct_tab_t * t, float * z) {
    int n2 = t->m / 2;
    for (int len = 2; len <= n2; len <<= 1) {
        int half = len / 2, step = n2 / len;
        for (int i = 0; i < n2; i += len) {
            for (int j = 0; j < half; j++) {
                float wr = t->ftw[2 * j * step], wi = t->ftw[2 * j * step + 1];
                float * a = z + 2 * (i + j);
                float * b = a + 2 * half;
                float tr = b[0] * wr - b[1] * wi, ti = b[0] * wi + b[1] * wr;
                b[0] = a[0] - tr;
                b[1] = a[1] - ti;
                a[0] += tr;
                a[1] += ti;
            }
        }
    }
}

/* Unnormalised DCT-IV of x (m values) into c. */
static void imdct_dct4(const imdct_tab_t * t, const float * x, float * c, float * z) {
    int m = t->m, n2 = m / 2;
    for (int n = 0; n < n2; n++) {
        float re = x[2 * n], im = x[m - 1 - 2 * n];
        float wr = t->tw[2 * n], wi = t->tw[2 * n + 1];
        float * d = z + 2 * t->rev[n];
        d[0] = re * wr - im * wi;
        d[1] = re * wi + im * wr;
    }
    imdct_fft(t, z);
    for (int k = 0; k < n2; k++) {
        float wr = t->tw[2 * k], wi = t->tw[2 * k + 1];
        c[2 * k] = z[2 * k] * wr - z[2 * k + 1] * wi;
        c[m - 1 - 2 * k] = -(z[2 * k] * wi + z[2 * k + 1] * wr);
    }
}

void wma_imdct(const imdct_tab_t * t, const float * coefs, float * out) {
    int m = t->m, h = m / 2;
    float * c = t->buf + m;
    imdct_dct4(t, coefs, c, t->buf);
    for (int n = 0; n < h; n++) out[n] = -c[n + h];
    for (int n = h; n < 3 * h; n++) out[n] = c[3 * h - 1 - n];
    for (int n = 3 * h; n < 2 * m; n++) out[n] = c[n - 3 * h];
}
