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
The staging and FFT work arrays total 10040 bytes and never allocate per block.

The standalone regression test includes both implementation files, like the
other DSP tests:

```sh
cc -O2 -std=gnu11 -ffast-math -Wall -Wextra -Werror \
    tests/resample_48k_test.c -o /tmp/resample_48k_test
/tmp/resample_48k_test
```
