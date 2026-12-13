#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Compile audio_dsp.c with AUDIO_DSP_USE_SIMD=1 for integer vector processing.
 * Default 0 keeps scalar processing. The public API and storage are unchanged. */
#define PEQ_MAX_BANDS 20

/* a0 = 1; feedback coefficients are subtracted. All coefficients are Q2.30. */
typedef struct { int32_t b0, b1, b2, a1, a2; } peq_coeff_t;
typedef struct {
    uint16_t preamp;
    uint8_t bands;
    peq_coeff_t coeff[PEQ_MAX_BANDS];
} peq_config_t;
/* AVRCP level 0..127; 40 dB curve returns gain / 65536. */
uint16_t volume_gain(uint8_t level);

/* The audio owner calls these between processing blocks.
 * Reset selects bypass and restores the default volume. Applying a profile
 * resets filter history and preserves volume. NULL selects bypass. */
void audio_eq_reset(void);
void audio_eq_apply_config(const peq_config_t *profile, bool filters, uint32_t rate);
void audio_eq_set_volume(uint16_t volume);
/* One stereo frame: [left, right]. Signed 16-bit input -> signed Q1.31 output.
 * The stereo interface permits SIMD behind the same API. */
void audio_eq_process(const int16_t input[2], int32_t output[2]);
/* Stereo Q1.31 input/output. Apply only profile gain and filters. */
void audio_eq_process_s32(const int32_t input[2], int32_t output[2]);
