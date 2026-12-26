#include "../components/audio_dsp/fft.c"
#include "../components/audio_dsp/resample_48k.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

enum { FRAMES = 4800, OUTPUT_FRAMES = 4410 };

static void conversions(void)
{
    assert(pcm_float_to_s16(0.0f) == 0);
    assert(pcm_float_to_s16(2.5f) == 2);
    assert(pcm_float_to_s16(3.5f) == 4);
    assert(pcm_float_to_s16(-2.5f) == -2);
    assert(pcm_float_to_s16(-3.5f) == -4);
    assert(pcm_float_to_s16(50000.0f) == INT16_MAX);
    assert(pcm_float_to_s16(-50000.0f) == INT16_MIN);
}

static size_t run(const int16_t *packed, const float *left, const float *right,
                   unsigned channels, unsigned fragment, int16_t *result)
{
    resample_48k_reset();
    size_t offset = 0, written = 0;
    while (offset < FRAMES) {
        size_t count = FRAMES - offset;
        if (count > fragment) count = fragment;
        const int16_t *output;
        size_t consumed;
        if (packed) consumed = resample_48k_push(packed + offset * channels, count, channels, &output);
        else {
            const float *planes[] = {left + offset, channels == 2 ? right + offset : NULL};
            consumed = resample_48k_push_planar(planes, count, channels, &output);
        }
        assert(consumed && consumed <= count);
        /* The decoder may destroy the whole temporary workspace between any
         * two pushes, including while a partial input block is retained. */
        memset(s_workspace, 0xa5, resample_48k_workspace_size());
        offset += consumed;
        if (output) {
            assert(written + RESAMPLE_48K_OUTPUT_FRAMES <= OUTPUT_FRAMES);
            memcpy(result + written * channels, output,
                   RESAMPLE_48K_OUTPUT_FRAMES * channels * sizeof(*result));
            written += RESAMPLE_48K_OUTPUT_FRAMES;
        }
    }
    assert(written == OUTPUT_FRAMES);
    return written;
}

int main(void)
{
    conversions();
    const size_t bytes = resample_48k_workspace_size();
    assert(bytes == 4920);
    unsigned char *workspace = malloc(bytes + 16);
    assert(workspace && (uintptr_t)workspace % resample_48k_workspace_alignment() == 0);
    memset(workspace + bytes, 0xa5, 16);
    assert(resample_48k_set_workspace(workspace, bytes));
    assert(!resample_48k_set_workspace(workspace, bytes - 1));
    assert(!resample_48k_set_workspace(workspace + 1, bytes));
    assert(!resample_48k_set_workspace(NULL, bytes));
    int16_t *input = malloc(FRAMES * 2 * sizeof(*input));
    float *left = malloc(FRAMES * sizeof(*left)), *right = malloc(FRAMES * sizeof(*right));
    int16_t *reference = malloc(OUTPUT_FRAMES * 2 * sizeof(*reference));
    int16_t *actual = malloc(OUTPUT_FRAMES * 2 * sizeof(*actual));
    assert(input && left && right && reference && actual);
    for (unsigned channels = 1; channels <= 2; channels++) {
        for (unsigned i = 0; i < FRAMES; i++) {
            left[i] = (int)(i * 37 % 21001) - 10500;
            right[i] = (int)(i * 71 % 19001) - 9500;
            input[i * channels] = left[i];
            if (channels == 2) input[i * channels + 1] = right[i];
        }
        run(input, NULL, NULL, channels, 1024, reference);
        const unsigned fragments[] = {1, 37, 480, 511, 1024};
        for (unsigned n = 0; n < sizeof(fragments) / sizeof(*fragments); n++) {
            run(NULL, left, right, channels, fragments[n], actual);
            assert(!memcmp(reference, actual, OUTPUT_FRAMES * channels * sizeof(*actual)));
        }
        /* A fractional offset must survive staging and the FFT, instead of
         * being rounded away before resampling. */
        for (unsigned i = 0; i < FRAMES; i++) { left[i] += 0.25f; right[i] += 0.25f; }
        run(NULL, left, right, channels, 71, actual);
        unsigned changed = 0;
        for (unsigned i = 0; i < OUTPUT_FRAMES * channels; i++) {
            int difference = abs((int)actual[i] - reference[i]);
            assert(difference <= 1);
            changed += difference != 0;
        }
        assert(changed > 100);
    }
    for (unsigned i = 0; i < FRAMES; i++) { left[i] = 50000.0f; right[i] = -50000.0f; }
    run(NULL, left, right, 2, 113, actual);
    for (unsigned i = 1000; i < OUTPUT_FRAMES; i++) {
        assert(actual[2*i] == INT16_MAX && actual[2*i+1] == INT16_MIN);
    }
    for (unsigned i = 0; i < FRAMES; i++) { left[i] = (int)(i % 103) * 100 - 5000; right[i] = 0; }
    run(NULL, left, right, 2, 29, actual);
    unsigned active = 0;
    for (unsigned i = 0; i < OUTPUT_FRAMES; i++) {
        assert(actual[2*i+1] == 0);
        active += actual[2*i] != 0;
    }
    assert(active > 1000);
    for (size_t i = 0; i < 16; i++) assert(workspace[bytes + i] == 0xa5);
    assert(resample_48k_set_workspace(NULL, 0));
    free(workspace);
    free(actual); free(reference); free(right); free(left); free(input);
    puts("Planar/S16 resampling, fragmentation, history, precision, clipping and channel isolation passed");
}
