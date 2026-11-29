#ifndef DSP_FLOAT_H
#define DSP_FLOAT_H

#include <math.h>
#include <stdint.h>
#include <string.h>

/* Float to nearest integer in the current rounding mode, same result as
 * lrintf. On the MIPS player build it is inlined (cvt.w.s, then the integer
 * moved out) instead of a call per sample; NaN and out-of-range values give
 * the same 0x7fffffff. Elsewhere it is lrintf. */
static inline long float_round(float x) {
#if defined(__mips__) && defined(__mips_hard_float)
    float r;
    long i;
    /* volatile: the result also depends on the FPU rounding mode, which the
     * compiler cannot see, so it must not merge or drop a conversion. */
    __asm__ volatile("cvt.w.s %0, %2\n\tmfc1 %1, %0" : "=&f"(r), "=r"(i) : "f"(x));
    return i;
#else
    return lrintf(x);
#endif
}

/* Eight at once, so the conversions overlap: a lone cvt.w.s makes its mfc1
 * wait, and the compiler does not interleave separate asm blocks. Same results
 * as float_round. */
static inline void float_round8(const float * src, long out[8]) {
#if defined(__mips__) && defined(__mips_hard_float)
    float a = src[0], b = src[1], c = src[2], d = src[3], e = src[4], f = src[5], g = src[6], h = src[7];
    long i0, i1, i2, i3, i4, i5, i6, i7;
    __asm__ volatile("cvt.w.s %0, %0\n\tcvt.w.s %1, %1\n\tcvt.w.s %2, %2\n\tcvt.w.s %3, %3\n\t"
            "cvt.w.s %4, %4\n\tcvt.w.s %5, %5\n\tcvt.w.s %6, %6\n\tcvt.w.s %7, %7\n\t"
            "mfc1 %8, %0\n\tmfc1 %9, %1\n\tmfc1 %10, %2\n\tmfc1 %11, %3\n\t"
            "mfc1 %12, %4\n\tmfc1 %13, %5\n\tmfc1 %14, %6\n\tmfc1 %15, %7"
            : "+f"(a), "+f"(b), "+f"(c), "+f"(d), "+f"(e), "+f"(f), "+f"(g), "+f"(h),
              "=r"(i0), "=r"(i1), "=r"(i2), "=r"(i3), "=r"(i4), "=r"(i5), "=r"(i6), "=r"(i7));
    out[0] = i0; out[1] = i1; out[2] = i2; out[3] = i3;
    out[4] = i4; out[5] = i5; out[6] = i6; out[7] = i7;
#else
    for (int k = 0; k < 8; k++) out[k] = lrintf(src[k]);
#endif
}

/* Magnitude bits of a float: orders like |x|, and NaN or Inf sort above every
 * finite value. Integer compares avoid stalling on the FPU condition flag. */
static inline uint32_t float_abs_bits(float x) {
    uint32_t u;
    memcpy(&u, &x, sizeof u);
    return u & 0x7fffffffu;
}

typedef uint32_t __attribute__((may_alias)) float_word_t;

/* Largest magnitude among count floats, as bits, read back as integers:
 * cheaper than moving each float into an integer register. */
static inline uint32_t float_top_bits(const float * v, size_t count) {
    const float_word_t * w = (const float_word_t *)v;
    uint32_t top = 0;
#pragma GCC unroll 8
    for (size_t i = 0; i < count; i++) {
        uint32_t b = w[i] & 0x7fffffffu;
        top = b > top ? b : top;
    }
    return top;
}

#endif
