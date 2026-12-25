#pragma once
#include <stdint.h>

/* Native-scale float PCM -> saturated S16, rounded to nearest (ties to even).
 * All supported targets use IEEE binary32 and the default rounding mode. */
static inline int16_t pcm_float_to_s16(float sample)
{
    sample = sample < 32767.0f ? sample : 32767.0f;
    sample = sample > -32768.0f ? sample : -32768.0f;
    union { float f; int32_t bits; } rounded;
    rounded.f = sample + 12582912.0f;
    return (int16_t)rounded.bits;
}
