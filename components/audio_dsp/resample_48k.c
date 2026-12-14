#include "resample_48k.h"

#include <string.h>

#include "fft.h"
#include "resample_48k_tables.inc"

enum {
    INPUT_LENGTH = 640,
    INPUT_HOP = 480,
    INPUT_HISTORY = INPUT_LENGTH - INPUT_HOP,
    OUTPUT_LENGTH = 588,
    OUTPUT_DISCARD = OUTPUT_LENGTH - RESAMPLE_48K_OUTPUT_FRAMES,
};

static const struct fft_plan s_forward = {INPUT_LENGTH, twiddle_640};
static const struct fft_plan s_inverse = {OUTPUT_LENGTH, twiddle_588};

_Static_assert(RESAMPLE_48K_OUTPUT_FRAMES <= INPUT_HOP,
               "the output block must fit ahead of the saved input");

/* The decoder owns these buffers. Reuse both FFT buffers for each channel
 * and store the result in the front of the PCM block, ahead of its saved tail.
 */
static int16_t s_pcm[INPUT_LENGTH * 2];
static float s_time[INPUT_LENGTH];
static float_complex_t s_bins[INPUT_LENGTH / 2 + 1];
static size_t s_fill;

void resample_48k_reset(void)
{
    s_fill = 0;
}

static int16_t round_pcm(float sample)
{
    /* The resampler can overshoot 16-bit PCM, so round in a wider type. */
    int32_t pcm = (int32_t)(sample + (sample < 0.0f ? -0.5f : 0.5f));
    if (pcm > INT16_MAX) pcm = INT16_MAX;
    if (pcm < INT16_MIN) pcm = INT16_MIN;
    return (int16_t)pcm;
}

static void resample_channel(unsigned channel, unsigned channels)
{
    for (size_t i = 0; i < INPUT_LENGTH; ++i) {
        s_time[i] = s_pcm[i * channels + channel];
    }
    fft_forward_real(&s_forward, s_time, s_bins);

    for (size_t i = 0; i <= OUTPUT_LENGTH / 2; ++i) {
        const float_complex_t x = s_bins[i];
        const float_complex_t h = lowpass[i];
        s_bins[i] = (float_complex_t){
            x.real * h.real - x.imag * h.imag,
            x.real * h.imag + x.imag * h.real,
        };
    }
    /* The two bins at ±22.05 kHz share the output Nyquist bin. */
    s_bins[OUTPUT_LENGTH / 2] = (float_complex_t){.real = 2.0f * s_bins[OUTPUT_LENGTH / 2].real};
    fft_inverse_real(&s_inverse, s_bins, s_time);

    for (size_t i = 0; i < RESAMPLE_48K_OUTPUT_FRAMES; ++i) {
        s_pcm[i * channels + channel] = round_pcm(s_time[OUTPUT_DISCARD + i]);
    }
}

size_t resample_48k_push(const int16_t *input, size_t frames, unsigned channels,
                        const int16_t **output)
{
    *output = NULL;
    if (s_fill == 0) {
        memset(s_pcm, 0, INPUT_HISTORY * channels * sizeof(*s_pcm));
        s_fill = INPUT_HISTORY;
    } else if (s_fill == INPUT_LENGTH) {
        memmove(s_pcm, s_pcm + INPUT_HOP * channels, INPUT_HISTORY * channels * sizeof(*s_pcm));
        s_fill = INPUT_HISTORY;
    }

    const size_t space = INPUT_LENGTH - s_fill;
    const size_t consumed = frames < space ? frames : space;
    memcpy(s_pcm + s_fill * channels, input, consumed * channels * sizeof(*s_pcm));
    s_fill += consumed;
    if (s_fill == INPUT_LENGTH) {
        for (unsigned channel = 0; channel < channels; ++channel) {
            resample_channel(channel, channels);
        }
        *output = s_pcm;
    }
    return consumed;
}
