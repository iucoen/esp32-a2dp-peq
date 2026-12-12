#include "../components/audio_dsp/audio_dsp.c"
#include "peq_reference.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void identity(void)
{
    peq_t eq;
    peq_config_t cfg = {.preamp = 65535, .bands = PEQ_MAX_BANDS};
    for (unsigned b = 0; b < cfg.bands; ++b) cfg.coeff[b].b0 = 1 << 30;
    peq_reference_configure(&eq, &cfg, true);
    assert(peq_combined_gain(65535, 65535) == 65534);
    assert(peq_combined_gain(32768, 32768) == 16384);
    assert(peq_combined_gain(0, 65535) == 0);
    for (int x = INT16_MIN; x <= INT16_MAX; ++x) {
        for (unsigned ch = 0; ch < 2; ++ch)
            assert(peq_process(&eq, ch, x, 65535) ==
                   (int32_t)((uint32_t)(x * 65535) & ~UINT32_C(1)));
    }
    peq_reference_configure(&eq, &cfg, false);
    for (int x = INT16_MIN; x <= INT16_MAX; ++x)
        assert(peq_process(&eq, 0, x, 65535) == x * 65535);
    cfg.bands = 0;
    peq_reference_configure(&eq, &cfg, true);
    for (int x = INT16_MIN; x <= INT16_MAX; ++x)
        assert(peq_process(&eq, 0, x, 65535) == x * 65535);
}

static void intermediate_headroom(void)
{
    /* First stage reaches ~1.5 full scale, second brings it back below 1. */
    peq_t eq;
    peq_config_t cfg = {.bands = 2,
        .coeff = {{.b0 = 1610612736}, {.b0 = 715827883}}};
    peq_reference_configure(&eq, &cfg, true);
    const int16_t inputs[] = {INT16_MAX, INT16_MIN};
    for (unsigned i = 0; i < 2; ++i) {
        int32_t input = (int32_t)inputs[i] * 65535;
        int32_t result = peq_process(&eq, 0, inputs[i], 65535);
        assert(llabs(eq.state[0].y1[0]) > (1LL << 30));
        assert(llabs((long long)result - input) <= 3);
        assert(peq_process(&eq, 1, 0, 65535) == 0);
    }
}

struct int128 {
  uint64_t lo;
  int64_t hi;
};

static void int128_accumulate(struct int128 *acc, int64_t x)
{
  acc->hi += (x >> 63) + __builtin_add_overflow((uint64_t)x, acc->lo, &acc->lo);
}

static int32_t wide_reference(int16_t input, uint16_t gain,
                              const peq_coeff_t *c, const peq_state_t *s)
{
    int32_t x = ((int32_t)input * gain) >> 1;
    struct int128 acc = { 0, 0 };

    int128_accumulate(&acc, (int64_t)c->b0 * x);
    int128_accumulate(&acc, (int64_t)c->b1 * s->x1[0]);
    int128_accumulate(&acc, (int64_t)c->b2 * s->x2[0]);
    int128_accumulate(&acc, -((int64_t)c->a1 * s->y1[0]));
    int128_accumulate(&acc, -((int64_t)c->a2 * s->y2[0]));

    return (int32_t)((uint32_t)(acc.lo >> 30) << 1);
}

static void impulse_and_channels(void)
{
    peq_t eq;
    peq_config_t cfg = {.preamp = 65535, .bands = 1,
        .coeff = {{.b0 = 1 << 28, .b1 = 1 << 29, .b2 = 1 << 28}}};
    peq_reference_configure(&eq, &cfg, true);
    assert(peq_process(&eq, 0, 10000, 32768) == 81920000);
    assert(peq_process(&eq, 1, 0, 32768) == 0);
    assert(peq_process(&eq, 0, 0, 32768) == 163840000);
    assert(peq_process(&eq, 0, 0, 32768) == 81920000);
    assert(peq_process(&eq, 0, 0, 32768) == 0);
    cfg.coeff[0] = (peq_coeff_t){.b0 = 1 << 29, .a1 = -(1 << 29)};
    peq_reference_configure(&eq, &cfg, true);
    assert(peq_process(&eq, 0, -10000, 32768) == -163840000);
    assert(peq_process(&eq, 0, 0, 32768) == -81920000);
    peq_reference_configure(&eq, &cfg, true);
    assert(peq_process(&eq, 0, 0, 32768) == 0);
}

static void level_matched_toggle(void)
{
    peq_t eq;
    peq_config_t cfg = {.preamp = 32768, .bands = 1,
        .coeff = {{.b0 = 1 << 29}}};
    uint16_t gain = peq_combined_gain(cfg.preamp, 65535);
    peq_reference_configure(&eq, &cfg, true);
    int32_t wet = peq_process(&eq, 0, 10000, gain);
    peq_reference_configure(&eq, &cfg, false);
    int32_t dry = peq_process(&eq, 0, 10000, gain);
    assert(dry == 10000 * (int32_t)gain);
    assert(dry == wet * 2);
    assert(dry < 10000 * 65535); /* The dry path retains the preamp. */
}

static void overflow_and_narrowing(void)
{
    peq_t eq;
    peq_config_t cfg = {.preamp = 65535, .bands = 1,
        .coeff = {{INT32_MAX, INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN}}};
    peq_reference_configure(&eq, &cfg, true);
    eq.state[0] = (peq_state_t){{INT32_MAX,0},{INT32_MAX,0},{INT32_MAX,0},{INT32_MAX,0}};
    int32_t expected = wide_reference(32767, 65535, cfg.coeff, &eq.state[0]);
    assert(peq_process(&eq, 0, 32767, 65535) == expected);
    eq.state[0] = (peq_state_t){{INT32_MIN,0},{INT32_MIN,0},{INT32_MIN,0},{INT32_MIN,0}};
    expected = wide_reference(-32768, 65535, cfg.coeff, &eq.state[0]);
    assert(peq_process(&eq, 0, -32768, 65535) == expected);
    cfg.coeff[0] = (peq_coeff_t){INT32_MIN, INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX};
    peq_reference_configure(&eq, &cfg, true);
    eq.state[0] = (peq_state_t){{INT32_MIN,0},{INT32_MIN,0},{INT32_MIN,0},{INT32_MIN,0}};
    expected = wide_reference(-32768, 65535, cfg.coeff, &eq.state[0]);
    assert(peq_process(&eq, 0, -32768, 65535) == expected);
}

static void negative_fractional_rounding(void)
{
    peq_t eq;
    peq_config_t cfg = {.bands = 1, .coeff = {{.b0 = 1 << 28}}};
    peq_reference_configure(&eq, &cfg, true);
    assert(peq_process(&eq, 0, -1, 1) == -2); /* -1 Q2.30 restored to Q1.31 */
    assert(peq_process(&eq, 0, 1, 1) == 0);
    cfg.coeff[0].b0 = -1;
    peq_reference_configure(&eq, &cfg, true);
    assert(peq_process(&eq, 0, 1, 2) == -2); /* final shift floors -1/2^30 */
    cfg.coeff[0] = (peq_coeff_t){.b0 = -1, .b1 = 1};
    peq_reference_configure(&eq, &cfg, true);
    eq.state[0].x1[0] = 1;
    assert(peq_process(&eq, 0, 1, 2) == 0); /* fractional products cancel exactly */
}

static void reference_response(void)
{
    /* Stable resonant section: compare fixed-point output against the same
     * coefficients evaluated in double precision over a changing input. */
    peq_t eq;
    peq_config_t cfg = {.preamp = 65535, .bands = 1,
        .coeff = {{268435456, 134217728, 67108864, -1073741824, 268435456}}};
    peq_reference_configure(&eq, &cfg, true);
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    for (unsigned i = 0; i < 20000; ++i) {
        int16_t x = (int16_t)((i * 17u) % 20000u - 10000);
        double input = (int32_t)x * 20000;
        double y = input / 4 + x1 / 8 + x2 / 16 + y1 - y2 / 4;
        int32_t result = peq_process(&eq, 0, x, 20000);
        assert(llabs((long long)result - (long long)y) <= 8);
        x2 = x1; x1 = input; y2 = y1; y1 = y;
    }
}

int main(void)
{
    identity();
    intermediate_headroom();
    impulse_and_channels();
    level_matched_toggle();
    overflow_and_narrowing();
    negative_fractional_rounding();
    reference_response();
    puts("PEQ arithmetic, response, state reset, narrowing, and channel isolation passed");
}
