#include "resample_48k.h"

#include <assert.h>
#include <string.h>

#include "fft.h"
#include "pcm_convert.h"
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

/* Planar float staging preserves fractional AAC samples and lets the forward
 * FFT read each channel directly. After both channels finish, compact S16
 * output into the front of this union; the saved input tails remain intact.
 * Access through the union keeps this deliberate in-place packing alias-safe.
 */
static union {
    float samples[2][INPUT_LENGTH];
    int16_t output[RESAMPLE_48K_OUTPUT_FRAMES * 2];
} s_pcm;
struct resample_workspace {
    float time[OUTPUT_LENGTH];
    float_complex_t bins[INPUT_LENGTH / 2 + 1];
};
static struct resample_workspace *s_workspace;
static size_t s_fill;

size_t resample_48k_workspace_size(void) { return sizeof(struct resample_workspace); }
size_t resample_48k_workspace_alignment(void) { return _Alignof(struct resample_workspace); }

bool resample_48k_set_workspace(void *workspace, size_t bytes)
{
    if (workspace ? ((uintptr_t)workspace % _Alignof(struct resample_workspace) ||
                     bytes < sizeof(struct resample_workspace)) : bytes != 0)
        return false;
    s_workspace = workspace;
    resample_48k_reset();
    return true;
}

void resample_48k_reset(void)
{
    s_fill = 0;
}

static void resample_channel(unsigned channel)
{
    assert(s_workspace);
    float *s_time = s_workspace->time;
    float_complex_t *s_bins = s_workspace->bins;
    fft_forward_real(&s_forward, s_pcm.samples[channel], s_bins);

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
        s_pcm.samples[channel][i] = s_time[OUTPUT_DISCARD + i];
    }
}

static size_t prepare_input(size_t frames, unsigned channels)
{
    if (s_fill == 0) {
        for (unsigned c = 0; c < channels; c++)
            memset(s_pcm.samples[c], 0, INPUT_HISTORY * sizeof(float));
        s_fill = INPUT_HISTORY;
    } else if (s_fill == INPUT_LENGTH) {
        for (unsigned c = 0; c < channels; c++)
            memmove(s_pcm.samples[c], s_pcm.samples[c] + INPUT_HOP, INPUT_HISTORY * sizeof(float));
        s_fill = INPUT_HISTORY;
    }
    const size_t space = INPUT_LENGTH - s_fill;
    return frames < space ? frames : space;
}

static void finish_input(size_t consumed, unsigned channels, const int16_t **output)
{
    *output = NULL;
    s_fill += consumed;
    if (s_fill == INPUT_LENGTH) {
        for (unsigned channel = 0; channel < channels; ++channel) {
            resample_channel(channel);
        }
        /* Stereo packing overwrites only the float results of channel zero,
         * after each sample is read. Mono packing advances behind its source.
         * Both stop before the input-history tail at INPUT_HOP. */
        for (size_t i = 0; i < RESAMPLE_48K_OUTPUT_FRAMES; i++)
            for (unsigned c = 0; c < channels; c++)
                s_pcm.output[i * channels + c] = pcm_float_to_s16(s_pcm.samples[c][i]);
        *output = s_pcm.output;
    }
}

size_t resample_48k_push(const int16_t *input, size_t frames, unsigned channels,
                        const int16_t **output)
{
    const size_t consumed = prepare_input(frames, channels);
    for (unsigned c = 0; c < channels; c++)
        for (size_t i = 0; i < consumed; i++)
            s_pcm.samples[c][s_fill + i] = input[i * channels + c];
    finish_input(consumed, channels, output);
    return consumed;
}

size_t resample_48k_push_planar(const float *const planes[], size_t frames,
                               unsigned channels, const int16_t **output)
{
    const size_t consumed = prepare_input(frames, channels);
    for (unsigned c = 0; c < channels; c++)
        memcpy(s_pcm.samples[c] + s_fill, planes[c], consumed * sizeof(float));
    finish_input(consumed, channels, output);
    return consumed;
}
