#include "peq.h"
#include <string.h>

void peq_configure(peq_t *eq, const peq_config_t *config, bool enabled)
{
    memset(eq->state, 0, sizeof(eq->state));
    eq->config = *config;
    eq->enabled = enabled;
}

uint16_t peq_combined_gain(uint16_t preamp, uint16_t volume)
{
    return ((uint32_t)preamp * volume + 32768u) >> 16;
}

static int32_t section(int32_t x, const peq_coeff_t *c, peq_state_t *s)
{
    /* Unsigned accumulation wraps safely; overflow cannot affect bits [61:30]. */
    uint64_t acc = (uint64_t)((int64_t)c->b0 * x)
                 + (uint64_t)((int64_t)c->b1 * s->x1)
                 + (uint64_t)((int64_t)c->b2 * s->x2)
                 - (uint64_t)((int64_t)c->a1 * s->y1)
                 - (uint64_t)((int64_t)c->a2 * s->y2);
    /* Client-provided preamp must leave headroom; narrowing does not saturate. */
    int32_t result = (int32_t)(acc >> 30);
    s->x2 = s->x1;
    s->x1 = x;
    s->y2 = s->y1;
    s->y1 = result;
    return result;
}

int32_t peq_process(peq_t *eq, unsigned channel, int16_t input, uint16_t gain)
{
    int32_t sample = (int32_t)input * gain;
    if (eq->enabled && eq->config.bands) {
        /* Q1.31 -> Q2.30 gives the cascade 6 dB of intermediate headroom. */
        sample >>= 1;
        for (unsigned i = 0; i < eq->config.bands; ++i) {
            sample = section(sample, &eq->config.coeff[i], &eq->state[channel][i]);
        }
        /* Restore Q1.31. Unsigned shift preserves our non-saturating narrowing. */
        sample = (int32_t)((uint32_t)sample << 1);
    }
    return sample;
}
