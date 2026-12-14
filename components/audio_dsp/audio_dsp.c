#include "audio_dsp.h"
#include <stddef.h>
#include <string.h>

/* Opt in with -DAUDIO_DSP_USE_SIMD=1 on targets with useful integer SIMD. */
#ifndef AUDIO_DSP_USE_SIMD
#define AUDIO_DSP_USE_SIMD 0
#endif
#if AUDIO_DSP_USE_SIMD != 0 && AUDIO_DSP_USE_SIMD != 1
#error "AUDIO_DSP_USE_SIMD must be 0 or 1"
#endif

#if AUDIO_DSP_USE_SIMD
typedef int16_t dsp_pcm_t __attribute__((vector_size(4)));
typedef int32_t dsp_sample_t __attribute__((vector_size(8)));
typedef uint32_t dsp_unsigned_t __attribute__((vector_size(8)));
typedef int64_t dsp_wide_t __attribute__((vector_size(16)));
typedef uint64_t dsp_acc_t __attribute__((vector_size(16)));
#define DSP_CONVERT(value) __builtin_convertvector((value), dsp_sample_t)
#else
typedef int16_t dsp_pcm_t;
typedef int32_t dsp_sample_t;
typedef uint32_t dsp_unsigned_t;
typedef uint64_t dsp_acc_t;
#define DSP_CONVERT(value) ((dsp_sample_t)(value))
#endif

/* Private Q2.30 histories; input/output remain Q1.31. */
/* Keep left/right adjacent for each history so SIMD can load/store a pair. */
typedef struct {
    _Alignas(dsp_sample_t) int32_t x1[2];
    int32_t x2[2], y1[2], y2[2];
} peq_state_t;

_Static_assert(_Alignof(peq_state_t) >= _Alignof(dsp_sample_t) &&
               offsetof(peq_state_t, x2) % _Alignof(dsp_sample_t) == 0 &&
               offsetof(peq_state_t, y1) % _Alignof(dsp_sample_t) == 0 &&
               offsetof(peq_state_t, y2) % _Alignof(dsp_sample_t) == 0,
               "stereo histories must be aligned for SIMD");

typedef struct {
    peq_config_t config;
    peq_state_t state[PEQ_MAX_BANDS];
    bool enabled;
} peq_t;

static void peq_configure(peq_t *eq, const peq_config_t *config, bool enabled)
{
    memset(eq->state, 0, sizeof(eq->state));
    eq->config = *config;
    /* Wire/storage use subtraction; only the writer's private copy is negated. */
    for (unsigned i = 0; i < config->bands; ++i) {
        eq->config.coeff[i].a1 = -config->coeff[i].a1;
        eq->config.coeff[i].a2 = -config->coeff[i].a2;
    }
    eq->enabled = enabled;
}

static uint16_t peq_combined_gain(uint16_t preamp, uint16_t volume)
{
    return ((uint32_t)preamp * volume + 32768u) >> 16;
}

static inline dsp_sample_t load_history(const int32_t *values)
{
    dsp_sample_t sample;
    __builtin_memcpy(&sample, values, sizeof(sample));
    return sample;
}

static inline dsp_acc_t multiply(int32_t coefficient, dsp_sample_t sample)
{
#if AUDIO_DSP_USE_SIMD
    /* Broadcast before widening so Clang selects a widening vector multiply. */
    dsp_sample_t coefficients = {coefficient, coefficient};
    return (dsp_acc_t)(__builtin_convertvector(coefficients, dsp_wide_t) *
                       __builtin_convertvector(sample, dsp_wide_t));
#else
    return (uint64_t)((int64_t)coefficient * sample);
#endif
}

static inline __attribute__((always_inline))
dsp_sample_t peq_cascade(peq_t *eq, dsp_sample_t sample, unsigned channel)
{
    const unsigned bands = eq->config.bands;
    if (eq->enabled && bands) {
        /* Q1.31 -> Q2.30 leaves 6 dB of intermediate headroom. */
        sample >>= 1;
        for (unsigned i = 0; i < bands; ++i) {
            const peq_coeff_t *c = &eq->config.coeff[i];
            peq_state_t *s = &eq->state[i];
            dsp_sample_t x1 = load_history(s->x1 + channel);
            dsp_sample_t y1 = load_history(s->y1 + channel);
            /* Unsigned accumulation wraps safely; retain bits [61:30]. */
            dsp_acc_t acc = multiply(c->b0, sample)
                          + multiply(c->b1, x1)
                          + multiply(c->b2, load_history(s->x2 + channel))
                          + multiply(c->a1, y1)
                          + multiply(c->a2, load_history(s->y2 + channel));
            dsp_sample_t result = DSP_CONVERT(acc >> 30);
            __builtin_memcpy(s->x2 + channel, &x1, sizeof(x1));
            __builtin_memcpy(s->x1 + channel, &sample, sizeof(sample));
            __builtin_memcpy(s->y2 + channel, &y1, sizeof(y1));
            __builtin_memcpy(s->y1 + channel, &result, sizeof(result));
            sample = result;
        }
        /* Restore Q1.31 without saturation. */
        sample = (dsp_sample_t)((dsp_unsigned_t)sample << 1);
    }
    return sample;
}

static void peq_process_stereo(peq_t *eq, const int16_t input[2], uint16_t gain,
                               int32_t output[2])
{
    const unsigned lanes = sizeof(dsp_pcm_t) / sizeof(int16_t);
    for (unsigned channel = 0; channel < 2; channel += lanes) {
#if AUDIO_DSP_USE_SIMD
        dsp_pcm_t pcm;
        __builtin_memcpy(&pcm, input + channel, sizeof(pcm));
#else
        dsp_pcm_t pcm = input[channel];
#endif
        dsp_sample_t sample = DSP_CONVERT(pcm) * (int32_t)gain;
        sample = peq_cascade(eq, sample, channel);
#if AUDIO_DSP_USE_SIMD
        __builtin_memcpy(output + channel, &sample, sizeof(sample));
#else
        output[channel] = sample;
#endif
    }
}

/* 40 dB curve, gain / 65536; near-unity maximum fits in uint16_t. */
static const uint16_t s_volume_gain[128] = {
    0, 1165, 1326, 1479, 1628, 1776, 1924, 2072,
    2222, 2374, 2528, 2684, 2844, 3006, 3171, 3339,
    3510, 3685, 3864, 4046, 4232, 4422, 4616, 4814,
    5016, 5222, 5433, 5648, 5867, 6092, 6320, 6554,
    6792, 7035, 7283, 7536, 7794, 8058, 8326, 8600,
    8880, 9165, 9455, 9752, 10054, 10362, 10676, 10996,
    11322, 11654, 11993, 12338, 12689, 13047, 13412, 13783,
    14162, 14547, 14939, 15339, 15745, 16159, 16581, 17010,
    17446, 17890, 18343, 18803, 19271, 19747, 20231, 20724,
    21226, 21736, 22254, 22782, 23318, 23863, 24418, 24982,
    25555, 26137, 26730, 27332, 27943, 28565, 29197, 29840,
    30492, 31155, 31829, 32513, 33209, 33915, 34633, 35362,
    36102, 36854, 37617, 38393, 39180, 39979, 40791, 41616,
    42452, 43302, 44164, 45040, 45929, 46831, 47746, 48675,
    49618, 50575, 51546, 52532, 53532, 54546, 55576, 56620,
    57680, 58755, 59845, 60951, 62073, 63211, 64365, 65535,
};

uint16_t volume_gain(uint8_t level) { return s_volume_gain[level & 0x7f]; }

static struct {
    peq_t eq;
    bool profile_active;
    uint16_t volume, gain;
} s_dsp;

static void update_gain(void)
{
    s_dsp.gain = s_dsp.profile_active ?
        peq_combined_gain(s_dsp.eq.config.preamp, s_dsp.volume) : s_dsp.volume;
}

static void configure_dsp(const peq_config_t *profile, bool filters, uint32_t rate)
{
    const peq_config_t flat = { .preamp = 65535 };
    s_dsp.profile_active = profile != NULL;
    peq_configure(&s_dsp.eq, profile ? profile : &flat,
                  profile && filters && rate == 44100);
    update_gain();
}

void audio_eq_apply_config(const peq_config_t *profile, bool filters, uint32_t rate)
{
    configure_dsp(profile, filters, rate);
}

void audio_eq_reset(void)
{
    memset(&s_dsp, 0, sizeof(s_dsp));
    s_dsp.volume = s_dsp.gain = 65535;
}

void audio_eq_set_volume(uint16_t volume)
{
    if (s_dsp.volume != volume) {
        s_dsp.volume = volume;
        update_gain();
    }
}

void audio_eq_process(const int16_t input[2], int32_t output[2])
{
    peq_process_stereo(&s_dsp.eq, input, s_dsp.gain, output);
}

void audio_eq_process_s32(const int32_t input[2], int32_t output[2])
{
    if (!s_dsp.profile_active) {
        output[0] = input[0];
        output[1] = input[1];
        return;
    }

    const uint16_t preamp = s_dsp.eq.config.preamp;
    const unsigned lanes = sizeof(dsp_sample_t) / sizeof(int32_t);
    int32_t scaled[2] = {
        (int32_t)(((int64_t)input[0] * preamp) >> 16),
        (int32_t)(((int64_t)input[1] * preamp) >> 16),
    };
    for (unsigned channel = 0; channel < 2; channel += lanes) {
        dsp_sample_t sample = peq_cascade(&s_dsp.eq, load_history(scaled + channel), channel);
        __builtin_memcpy(output + channel, &sample, sizeof(sample));
    }
}
