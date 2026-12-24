#ifndef WMA_IMDCT_H
#define WMA_IMDCT_H

#include <stdbool.h>
#include <stdint.h>

/* Tables and scratch for one block size. */
typedef struct {
    int m;          /* coefficients per block */
    float * tw;     /* pre/post twiddle, m/2 complex */
    float * ftw;    /* FFT twiddle, m/4 complex */
    uint16_t * rev; /* bit-reverse permutation, m/2 */
    float * buf;    /* scratch, 2*m floats */
} imdct_tab_t;

/* m must be a power of two. A failed init leaves nothing to free. */
bool wma_imdct_init(imdct_tab_t * t, int m);
void wma_imdct_free(imdct_tab_t * t);

/* m coefficients to 2*m samples, before windowing. */
void wma_imdct(const imdct_tab_t * t, const float * coefs, float * out);

#endif
