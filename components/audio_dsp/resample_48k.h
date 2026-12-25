#pragma once

#include <stddef.h>
#include <stdint.h>

#define RESAMPLE_48K_OUTPUT_FRAMES 441

/* One stream, owned by the decoder. Channels must be 1 or 2. */
void resample_48k_reset(void);

/* Consumes up to one block of interleaved PCM and returns the frame count
 * consumed. When *output is set, it holds a block in the input channel layout
 * and must be used before the next call.
 */
size_t resample_48k_push(const int16_t *input, size_t frames, unsigned channels,
                        const int16_t **output);

/* Borrowed planar float input, on the same native scale as S16 (32768 = full
 * scale). Samples are copied into the stream's float staging/history before
 * returning; input planes need not outlive this call. No input quantization.
 * Output and consumption rules match resample_48k_push(). */
size_t resample_48k_push_planar(const float *const planes[], size_t frames,
                               unsigned channels, const int16_t **output);
