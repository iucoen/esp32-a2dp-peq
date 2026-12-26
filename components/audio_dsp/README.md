# Shared audio DSP

The 48-to-44.1 kHz FFT resampler supports both interleaved S16 input through
`resample_48k_push()` and native-scale planar float input through
`resample_48k_push_planar()`. For floats, 32768.0f corresponds to full scale.
Both entry points copy accepted input before returning and preserve float
history between blocks. One stream owns the resampler; reset it when changing
rates or channel count.

The forward FFT reads each staged channel directly. Output is quantized once,
after the inverse FFT, with saturation and nearest rounding (ties to even).
S16 output is interleaved in the staging buffer's prefix and must be consumed
before the next push. The input-history tails are preserved during packing.
Input/history staging occupies 5120 static bytes. The FFT work buffers require
4920 bytes of caller-owned storage; allocate at least
`resample_48k_workspace_size()` bytes with the alignment returned by
`resample_48k_workspace_alignment()` (`malloc` suffices), then bind it with
`resample_48k_set_workspace()`. Binding resets the stream. Unbind with
`resample_48k_set_workspace(NULL, 0)` before freeing the allocation.

Only staging/history persists between pushes. Every workspace byte may be
overwritten between pushes, including when a partially filled input block is
pending. This lets AAC decoding and resampling share an arena when they run
sequentially. Neither push allocates, and the FFTs remain out of place.

The standalone regression test includes both implementation files, like the
other DSP tests:

```sh
cc -O2 -std=gnu11 -ffast-math -Wall -Wextra -Werror \
    tests/resample_48k_test.c -o /tmp/resample_48k_test
/tmp/resample_48k_test
```
