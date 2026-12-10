#pragma once
#include <stdbool.h>
#include <stdint.h>

#define PEQ_MAX_BANDS 20

/* a0 = 1; feedback coefficients are subtracted. All coefficients are Q2.30. */
typedef struct { int32_t b0, b1, b2, a1, a2; } peq_coeff_t;
typedef struct {
    uint16_t preamp;
    uint8_t bands;
    peq_coeff_t coeff[PEQ_MAX_BANDS];
} peq_config_t;
/* Samples and state inside the cascade are Q2.30; its input/output are Q1.31. */
typedef struct { int32_t x1, x2, y1, y2; } peq_state_t;
typedef struct {
    peq_config_t config;
    peq_state_t state[2][PEQ_MAX_BANDS];
    bool enabled;
} peq_t;

void peq_configure(peq_t *eq, const peq_config_t *config, bool enabled);
/* Combined gain promotes signed 16-bit PCM directly to signed 32-bit PCM. */
uint16_t peq_combined_gain(uint16_t preamp, uint16_t volume);
int32_t peq_process(peq_t *eq, unsigned channel, int16_t input, uint16_t gain);
