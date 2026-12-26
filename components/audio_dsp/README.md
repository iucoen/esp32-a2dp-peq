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
Input/history staging occupies 5120 static bytes. Each channel transform uses
4920 bytes of stack arrays (FFT bins and inverse output), plus ordinary FFT call
frames. This scratch is released before push returns, and channels are processed
sequentially. Only input/history and returned S16 output persist between calls.
No workspace setup or heap allocation is required. Size the calling task's stack
for the deepest transform call chain; sequential AAC decoding can reuse the same
stack space after the decode call returns.

The standalone regression test includes both implementation files, like the
other DSP tests:

```sh
cc -O2 -std=gnu11 -ffast-math -Wall -Wextra -Werror \
    tests/resample_48k_test.c -o /tmp/resample_48k_test
/tmp/resample_48k_test
```
