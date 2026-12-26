#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RESAMPLE_48K_OUTPUT_FRAMES 441

/* Temporary FFT storage. Bind malloc-aligned caller-owned memory before push.
 * Its contents may be destroyed between pushes: staging/history is separate.
 * Finish each push before reusing the workspace (e.g. for AAC decoding).
 * Binding resets history; (NULL, 0) unbinds. Invalid bindings leave it intact.
 * Keep the allocation alive until unbound. No allocation is made internally. */
size_t resample_48k_workspace_size(void);
size_t resample_48k_workspace_alignment(void);
bool resample_48k_set_workspace(void *workspace, size_t bytes);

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
