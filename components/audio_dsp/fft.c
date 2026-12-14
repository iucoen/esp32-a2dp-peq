#include "fft.h"

#include <assert.h>
#include <stddef.h>
#include <stdbool.h>

typedef float R;
typedef float S;
typedef float_complex_t T;
typedef float_complex_t C;

/* The real transform views pairs of floats as complex samples. */
_Static_assert(sizeof(C) == 2 * sizeof(R) && _Alignof(C) == _Alignof(R),
               "complex samples must match adjacent real samples");

#define INLINE inline __attribute__((__always_inline__))

static INLINE C C_add(C x, C y)
{
  return (C){ x.real + y.real, x.imag + y.imag };
}

static INLINE C C_sub(C x, C y)
{
  return (C){ x.real - y.real, x.imag - y.imag };
}

#define C_mul(x, y) ({                                                  \
      const typeof(x) _x = (x);                                         \
      const typeof(y) _y = (y);                                         \
      const typeof(x) _r = { _x.real * _y.real - _x.imag * _y.imag,     \
                             _x.real * _y.imag + _x.imag * _y.real };   \
      _r;                                                               \
    })

static INLINE C C_scale(C x, S s)
{
  return (C){ x.real * s, x.imag * s };
}

static INLINE C C_conj(C x)
{
  return (C){ x.real, -x.imag };
}

#define C_mul_i(x) ({                                   \
      const typeof(x) _x = (x);                         \
      const typeof(x) _r = { -_x.imag, _x.real };       \
      _r;                                               \
    })

static INLINE void
C_butterfly_odd(C *p, C *q, C *s, C x1, C x2, T w)
{
  const C t1 = C_add(x1, x2), t2 = C_mul_i(C_sub(x1, x2));

  *p = C_add(*p, C_scale(t1, w.real));
  *q = C_add(*q, C_scale(t2, w.imag));

  if (s != NULL) *s = C_add(*s, t1);
}

static INLINE void
C_butterfly_4(C x0, C x1, C x2, C x3, C *out, size_t o_step)
{
  const C
    t0 = C_add(x0, x2), t1 = C_add(x1, x3),
    t2 = C_sub(x0, x2), t3 = C_mul_i(C_sub(x1, x3));

  out[0         ] = C_add(t0, t1);
  out[o_step    ] = C_sub(t2, t3);
  out[o_step * 2] = C_sub(t0, t1);
  out[o_step * 3] = C_add(t2, t3);
}

static INLINE void
C_butterfly_2(C x0, C x1, C *out, size_t o_step)
{
  out[0]      = C_add(x0, x1);
  out[o_step] = C_sub(x0, x1);
}

static INLINE void
C_butterfly_3(C x0, C x1, C x2, C *out, size_t o_step)
{
  const T w1 = { -0.5L,
                 -0.86602540378443864676372317075293618346972L };
  C p = x0, q = {};

  C_butterfly_odd(&p, &q, &x0, x1, x2, w1);

  out[0]          = x0;
  out[o_step]     = C_add(p, q);
  out[o_step * 2] = C_sub(p, q);
}

static INLINE void
C_butterfly_5(C x0, C x1, C x2, C x3, C x4, C *out, size_t o_step)
{
  const T w1 = { 0.30901699437494742410229341718281905885859L,
                 -0.9510565162951535721164393333793821434062L };
  const T w2 = { -0.80901699437494742410229341718281905886006L,
                 -0.58778525229247312916870595463907276859477L };
  C p1 = x0, q1 = {}, p2 = x0, q2 = {};

  C_butterfly_odd(&p1, &q1, &x0, x1, x4, w1);
  C_butterfly_odd(&p1, &q1, &x0, x2, x3, w2);

  C_butterfly_odd(&p2, &q2, NULL, x1, x4, w2);
  C_butterfly_odd(&p2, &q2, NULL, x3, x2, w1);

  out[0]          = x0;
  out[o_step]     = C_add(p1, q1);
  out[o_step * 2] = C_add(p2, q2);
  out[o_step * 3] = C_sub(p2, q2);
  out[o_step * 4] = C_sub(p1, q1);
}

static INLINE void
C_butterfly_7(C x0, C x1, C x2, C x3, C x4, C x5, C x6, C *out, size_t o_step)
{
  const T w1 = { 0.62348980185873353052500488400423981063213L,
                 -0.78183148246802980870844452667405775023104L };
  const T w2 = { -0.22252093395631440428890256449679475946358L,
                 -0.9749279121818236070181316829939312172331L };
  const T w3 = { -0.90096886790241912623610231950744505116488L,
                 -0.43388373911755812047576833284835875461384L };
  C p1 = x0, q1 = {}, p2 = x0, q2 = {}, p3 = x0, q3 = {};

  C_butterfly_odd(&p1, &q1, &x0, x1, x6, w1);
  C_butterfly_odd(&p1, &q1, &x0, x2, x5, w2);
  C_butterfly_odd(&p1, &q1, &x0, x3, x4, w3);

  C_butterfly_odd(&p2, &q2, NULL, x1, x6, w2);
  C_butterfly_odd(&p2, &q2, NULL, x5, x2, w3);
  C_butterfly_odd(&p2, &q2, NULL, x4, x3, w1);

  C_butterfly_odd(&p3, &q3, NULL, x1, x6, w3);
  C_butterfly_odd(&p3, &q3, NULL, x5, x2, w1);
  C_butterfly_odd(&p3, &q3, NULL, x3, x4, w2);

  out[0]          = x0;
  out[o_step]     = C_add(p1, q1);
  out[o_step * 2] = C_add(p2, q2);
  out[o_step * 3] = C_add(p3, q3);
  out[o_step * 4] = C_sub(p3, q3);
  out[o_step * 5] = C_sub(p2, q2);
  out[o_step * 6] = C_sub(p1, q1);
}

static void
fft_recursive(const C *in, C *out, size_t n,
              const T *twiddle, size_t i_step, size_t t_step)
{
  C x0, x1, x2, x3, x4, x5, x6;

  if (n == 1) {
    assert(i_step == 1);  /* we should not reach this path via recursion */
    *out = *in;
    return;
  }

  if (n % 4 == 0) {
    const size_t n_4 = n / 4;

    if (n == 4) {
      x0 = in[0];
      x1 = in[i_step];
      x2 = in[i_step * 2];
      x3 = in[i_step * 3];
    } else {
      for (size_t i = 0; i < 4; i++) {
        fft_recursive(in + i_step * i, out + n_4 * i, n_4, twiddle,
                      i_step * 4, t_step * 4);
      }
      x0 = out[0];
      x1 = out[n_4];
      x2 = out[n_4 * 2];
      x3 = out[n_4 * 3];
    }

    // i = 0, j = 0 case, twiddles are all 1's.
    C_butterfly_4(x0, x1, x2, x3, out++, n_4);

    for (size_t i = 1; i < n_4; i++) {
      const T t1 = twiddle[i * t_step], t2 = C_mul(t1, t1), t3 = C_mul(t1, t2);

      x0 = out[0];
      x1 = C_mul(out[n_4],     t1);
      x2 = C_mul(out[n_4 * 2], t2);
      x3 = C_mul(out[n_4 * 3], t3);

      C_butterfly_4(x0, x1, x2, x3, out++, n_4);
    }

    return;
  }

  if (n % 2 == 0) {
    const size_t n_2 = n / 2;

    if (n == 2) {
      x0 = in[0];
      x1 = in[i_step];
    } else {
      for (size_t i = 0; i < 2; i++) {
        fft_recursive(in + i_step * i, out + n_2 * i, n_2, twiddle,
                      i_step * 2, t_step * 2);
      }
      x0 = out[0];
      x1 = out[n_2];
    }

    // i = 0, j = 0 case, twiddles are all 1's.
    C_butterfly_2(x0, x1, out++, n_2);

    for (size_t i = 1; i < n_2; i++) {
      const T t1 = twiddle[i * t_step];

      x0 = out[0];
      x1 = C_mul(out[n_2], t1);

      C_butterfly_2(x0, x1, out++, n_2);
    }

    return;
  }

  if (n % 3 == 0) {
    const size_t n_3 = n / 3;

    if (n == 3) {
      x0 = in[0];
      x1 = in[i_step];
      x2 = in[i_step * 2];
    } else {
      for (size_t i = 0; i < 3; i++) {
        fft_recursive(in + i_step * i, out + n_3 * i, n_3, twiddle,
                      i_step * 3, t_step * 3);
      }
      x0 = out[0];
      x1 = out[n_3];
      x2 = out[n_3 * 2];
    }

    // i = 0, j = 0 case, twiddles are all 1's.
    C_butterfly_3(x0, x1, x2, out++, n_3);

    for (size_t i = 1; i < n_3; i++) {
      const T t1 = twiddle[i * t_step], t2 = C_mul(t1, t1);

      x0 = out[0];
      x1 = C_mul(out[n_3],     t1);
      x2 = C_mul(out[n_3 * 2], t2);

      C_butterfly_3(x0, x1, x2, out++, n_3);
    }

    return;
  }

  if (n % 5 == 0) {
    const size_t n_5 = n / 5;

    if (n == 5) {
      x0 = in[0];
      x1 = in[i_step];
      x2 = in[i_step * 2];
      x3 = in[i_step * 3];
      x4 = in[i_step * 4];
    } else {
      for (size_t i = 0; i < 5; i++) {
        fft_recursive(in + i_step * i, out + n_5 * i, n_5, twiddle,
                      i_step * 5, t_step * 5);
      }
      x0 = out[0];
      x1 = out[n_5];
      x2 = out[n_5 * 2];
      x3 = out[n_5 * 3];
      x4 = out[n_5 * 4];
    }

    // i = 0, j = 0 case, twiddles are all 1's.
    C_butterfly_5(x0, x1, x2, x3, x4, out++, n_5);

    for (size_t i = 1; i < n_5; i++) {
      const T t1 = twiddle[i * t_step], t2 = C_mul(t1, t1), t3 = C_mul(t2, t1), t4 = C_mul(t2, t2);

      x0 = out[0];
      x1 = C_mul(out[n_5], t1);
      x2 = C_mul(out[n_5 * 2], t2);
      x3 = C_mul(out[n_5 * 3], t3);
      x4 = C_mul(out[n_5 * 4], t4);

      C_butterfly_5(x0, x1, x2, x3, x4, out++, n_5);
    }

    return;
  }

  if (n % 7 == 0) {
    const size_t n_7 = n / 7;

    if (n == 7) {
      x0 = in[0];
      x1 = in[i_step];
      x2 = in[i_step * 2];
      x3 = in[i_step * 3];
      x4 = in[i_step * 4];
      x5 = in[i_step * 5];
      x6 = in[i_step * 6];
    } else {
      for (size_t i = 0; i < 7; i++) {
        fft_recursive(in + i_step * i, out + n_7 * i, n_7, twiddle,
                      i_step * 7, t_step * 7);
      }
      x0 = out[0];
      x1 = out[n_7];
      x2 = out[n_7 * 2];
      x3 = out[n_7 * 3];
      x4 = out[n_7 * 4];
      x5 = out[n_7 * 5];
      x6 = out[n_7 * 6];
    }

    // i = 0, j = 0 case, twiddles are all 1's.
    C_butterfly_7(x0, x1, x2, x3, x4, x5, x6, out++, n_7);

    for (size_t i = 1; i < n_7; i++) {
      const T t1 = twiddle[i * t_step], t2 = C_mul(t1, t1), t3 = C_mul(t1, t2), t4 = C_mul(t2, t2), t5 = C_mul(t2, t3), t6 = C_mul(t3, t3);

      x0 = out[0];
      x1 = C_mul(out[n_7],     t1);
      x2 = C_mul(out[n_7 * 2], t2);
      x3 = C_mul(out[n_7 * 3], t3);
      x4 = C_mul(out[n_7 * 4], t4);
      x5 = C_mul(out[n_7 * 5], t5);
      x6 = C_mul(out[n_7 * 6], t6);

      C_butterfly_7(x0, x1, x2, x3, x4, x5, x6, out++, n_7);
    }

    return;
  }
}

static void
fft_real_split(bool inverse, C *x, size_t n,
               const T *twiddle)
{
  const S kOne = 1.0f;
  size_t i;

  if (!inverse) {
    x[n] = (C){ .real = x[0].real - x[0].imag };
    x[0] = (C){ .real = x[0].real + x[0].imag };
  } else {
    x[0] = (C){ x[0].real + x[n].real, x[0].real - x[n].real };
    /* The inverse uses unnormalized FFT scaling. */
  }

  for (i = 1; i <= n/2; i++) {
    const T i_t_i = C_mul_i(twiddle[i]);
    const T a_i = { -i_t_i.real + kOne, -i_t_i.imag };
    const T b_i = {  i_t_i.real + kOne,  i_t_i.imag };
    const size_t j = n - i;
    // Unsplit: conj a_i, b_i, and then flip output x[i] and x[n - i],
    // which is equivalent to swapping x_i and x_j inputs.
    C x_i = x[inverse ? j : i], x_j = C_conj(x[inverse ? i : j]);

    x[i] = C_add(C_mul(x_i, a_i), C_mul(x_j, b_i));
    x[j] = C_conj(C_add(C_mul(x_j, a_i), C_mul(x_i, b_i)));

    if (!inverse) {
      x_i = x[i];
      x_j = x[j];
      x[i] = C_scale(x_i, 0.5f);
      x[j] = C_scale(x_j, 0.5f);
    }
  }
}

void fft_forward_real(const struct fft_plan *plan, const R *samples, C *bins) {
    const uint32_t half = plan->length / 2;
    fft_recursive((const C *)samples, bins, half, plan->twiddle, 1, 2);
    fft_real_split(false, bins, half, plan->twiddle);
}

void fft_inverse_real(const struct fft_plan *plan, C *bins, R *samples) {
    const uint32_t half = plan->length / 2;
    fft_real_split(true, bins, half, plan->twiddle);
    fft_recursive(bins, (C *)samples, half, plan->twiddle, 1, 2);
}
