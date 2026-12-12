#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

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

/* ATT-compatible errors; the core has no Bluetooth or ALSA dependency. */
enum { EQ_OK = 0, EQ_NOT_SUPPORTED = 6, EQ_INVALID_LENGTH = 13,
       EQ_UNLIKELY_ERROR = 14, EQ_OUT_OF_RANGE = 19 };
typedef struct {
    /* load: byte count, zero for missing, negative for error; save: zero on success. */
    int (*load)(void *context, void *data, size_t capacity);
    int (*save)(void *context, const void *data, size_t size);
    /* Optional paired callbacks protect config publication/copy only.
     * Required for concurrent control/audio owners; never used per sample
     * or around storage. Callback table/context must outlive the manager. */
    void (*lock)(void *context);
    void (*unlock)(void *context);
} audio_eq_storage_t;
/* One static DSP/profile manager; no allocation or handles. Serialize control,
 * snapshot and status calls together. Prepare/process/reset/set_volume have
 * one audio owner. Init precedes both owners. */
void audio_eq_init(const audio_eq_storage_t *storage, void *context);
uint8_t audio_eq_control(const uint8_t *data, size_t size);
uint8_t audio_eq_coefficients(const uint8_t *data, size_t size);
void audio_eq_cancel_update(void);
const uint8_t *audio_eq_snapshot(size_t *size);
void audio_eq_status(uint8_t status[20]);
void audio_eq_reset(void);
void audio_eq_prepare(uint32_t rate);
/* Audio owner: apply volume changes between blocks, alongside prepare. */
void audio_eq_set_volume(uint16_t volume);
/* One stereo frame: [left, right]. Signed 16-bit input -> signed Q1.31 output.
 * The stereo interface permits SIMD behind the same API. */
void audio_eq_process(const int16_t input[2], int32_t output[2]);
