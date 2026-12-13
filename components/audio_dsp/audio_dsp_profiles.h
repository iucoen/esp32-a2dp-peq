#pragma once

#include "audio_dsp.h"
#include <stddef.h>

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
/* One profile manager. Initialize before either owner starts. Serialize control,
 * snapshot and status calls on the control owner. */
void audio_eq_init(const audio_eq_storage_t *storage, void *context);
uint8_t audio_eq_control(const uint8_t *data, size_t size);
uint8_t audio_eq_coefficients(const uint8_t *data, size_t size);
void audio_eq_cancel_update(void);
const uint8_t *audio_eq_snapshot(size_t *size);
void audio_eq_status(uint8_t status[20]);
/* Audio owner. Reset the DSP and publication tracking at a stream boundary.
 * Prepare applies the latest profile via audio_eq_apply_config(). */
void audio_eq_profiles_reset(void);
void audio_eq_profiles_prepare(uint32_t rate);
/* Copy the published profile for a transport such as the ALSA live mapping. */
uint32_t audio_eq_get_config(peq_config_t *config, bool *active, bool *filters);
