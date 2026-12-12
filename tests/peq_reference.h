#pragma once
/* Independent reference: the original scalar engine, checked against wide
 * arithmetic in peq_test.c and against the selectable engine in audio_dsp_test.c.
 * Include after audio_dsp.c so its private config/history types are available. */
static void peq_reference_configure(peq_t *eq, const peq_config_t *config, bool enabled)
{
    memset(eq->state, 0, sizeof(eq->state));
    eq->config = *config;
    eq->enabled = enabled;
}

static int32_t section(int32_t x, const peq_coeff_t *c, peq_state_t *s, unsigned channel)
{
    /* Unsigned accumulation wraps safely; overflow cannot affect bits [61:30]. */
    uint64_t acc = (uint64_t)((int64_t)c->b0 * x)
                 + (uint64_t)((int64_t)c->b1 * s->x1[channel])
                 + (uint64_t)((int64_t)c->b2 * s->x2[channel])
                 - (uint64_t)((int64_t)c->a1 * s->y1[channel])
                 - (uint64_t)((int64_t)c->a2 * s->y2[channel]);
    /* Client-provided preamp must leave headroom; narrowing does not saturate. */
    int32_t result = (int32_t)(acc >> 30);
    s->x2[channel] = s->x1[channel];
    s->x1[channel] = x;
    s->y2[channel] = s->y1[channel];
    s->y1[channel] = result;
    return result;
}

static int32_t peq_process(peq_t *eq, unsigned channel, int16_t input, uint16_t gain)
{
    int32_t sample = (int32_t)input * gain;
    if (eq->enabled && eq->config.bands) {
        /* Q1.31 -> Q2.30 gives the cascade 6 dB of intermediate headroom. */
        sample >>= 1;
        for (unsigned i = 0; i < eq->config.bands; ++i) {
            sample = section(sample, &eq->config.coeff[i], &eq->state[i], channel);
        }
        /* Restore Q1.31. Unsigned shift preserves our non-saturating narrowing. */
        sample = (int32_t)((uint32_t)sample << 1);
    }
    return sample;
}
