#pragma once

#include <stdint.h>

typedef struct __attribute__((may_alias)) {
    float real;
    float imag;
} float_complex_t;

struct fft_plan {
    uint32_t length;
    /* exp(-2*pi*i*k/length), for k from 0 through length/2 - 1. */
    const float_complex_t *twiddle;
};

// Distinct buffers: N mono frames and N/2+1 mono complex bins.
// Neither transform allocates. The inverse consumes its spectrum.
// A forward/inverse round trip scales the samples by N.
void fft_forward_real(const struct fft_plan *plan, const float *samples, float_complex_t *bins);
void fft_inverse_real(const struct fft_plan *plan, float_complex_t *bins, float *samples);
