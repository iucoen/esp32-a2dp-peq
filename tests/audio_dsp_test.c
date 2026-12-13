#include "../components/audio_dsp/audio_dsp.c"
#include "../components/audio_dsp/audio_dsp_profiles.c"
#include "peq_reference.h"
#include <assert.h>
#include <stdio.h>

static uint8_t command(const uint8_t *data, size_t size)
{
    return audio_eq_control(data, size);
}
#define CMD(...) command((const uint8_t[]){__VA_ARGS__}, sizeof((uint8_t[]){__VA_ARGS__}))

static void setup(const peq_config_t *cfg, bool filters, unsigned rate)
{
    audio_eq_init(NULL, NULL);
    if (cfg) {
        assert(CMD(1,255) == EQ_OK);
        assert(CMD(2,cfg->bands,cfg->preamp & 255,cfg->preamp >> 8) == EQ_OK);
        for (unsigned i = 0; i < cfg->bands; ++i) {
            assert(CMD(3,i,0,0,0,0,0,0,0) == EQ_OK);
            uint8_t wire[20];
            const int32_t c[] = {cfg->coeff[i].b0,cfg->coeff[i].b1,cfg->coeff[i].b2,
                                 cfg->coeff[i].a1,cfg->coeff[i].a2};
            for (unsigned j = 0; j < 5; ++j) put32(wire + j*4, (uint32_t)c[j]);
            assert(audio_eq_coefficients(wire, sizeof(wire)) == EQ_OK);
        }
        assert(CMD(5,254) == EQ_OK);
    }
    assert(CMD(6,filters) == EQ_OK);
    audio_eq_profiles_prepare(rate);
}

static void compare(bool active, bool filters, unsigned rate)
{
    peq_config_t cfg = { .preamp = 34394, .bands = 2,
        .coeff = { {1073741824,10000000,-5000000,-30000000,10000000},
                   {1000000000,-5000000,2000000,10000000,-5000000} } };
    setup(active ? &cfg : NULL, filters, rate);
    peq_t reference;
    peq_reference_configure(&reference, &cfg, active && filters && rate == 44100);
    uint32_t random = 1234;
    for (unsigned i = 0; i < 20000; ++i) {
        uint16_t volume = volume_gain((i / 137) % 128);
        uint16_t gain = active ? peq_combined_gain(cfg.preamp, volume) : volume;
        audio_eq_set_volume(volume);
        random = random * 1664525u + 1013904223u;
        int16_t left = (int16_t)(random >> 16);
        random = random * 1664525u + 1013904223u;
        int16_t right = (int16_t)(random >> 16);
        int32_t output[2];
        audio_eq_process((const int16_t[2]){left,right}, output);
        assert(output[0] == peq_process(&reference,0,left,gain));
        assert(output[1] == peq_process(&reference,1,right,gain));
    }
}

/* Stress exact wrapping/narrowing, including deliberately overflowing and
 * unstable sections. Both channels must match scalar outputs AND histories. */
static uint32_t random_word(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

static void wrapping_stereo_parity(void)
{
    uint32_t random = 0x12345678;
    for (unsigned bands = 1; bands <= PEQ_MAX_BANDS; ++bands) {
        peq_config_t cfg = {.preamp = 65535, .bands = bands};
        for (unsigned i = 0; i < bands; ++i) {
            int32_t c[5];
            for (unsigned j = 0; j < 5; ++j) c[j] = (int32_t)random_word(&random);
            if (c[3] == INT32_MIN) ++c[3];
            if (c[4] == INT32_MIN) ++c[4];
            cfg.coeff[i] = (peq_coeff_t){c[0],c[1],c[2],c[3],c[4]};
        }
        peq_configure(&s_dsp.eq, &cfg, true);
        s_dsp.profile_active = true;
        for (unsigned i = 0; i < bands; ++i)
            for (unsigned channel = 0; channel < 2; ++channel) {
                peq_state_t *state = &s_dsp.eq.state[i];
                state->x1[channel] = (int32_t)random_word(&random);
                state->x2[channel] = (int32_t)random_word(&random);
                state->y1[channel] = (int32_t)random_word(&random);
                state->y2[channel] = (int32_t)random_word(&random);
            }
        peq_t reference = s_dsp.eq;
        reference.config = cfg; /* Reference retains subtractive feedback signs. */
        for (unsigned frame = 0; frame < 512; ++frame) {
            uint16_t volume = frame % 3 == 0 ? 0 : frame % 3 == 1 ? 65535 : random_word(&random);
            audio_eq_set_volume(volume);
            uint16_t gain = peq_combined_gain(cfg.preamp, volume);
            /* Offset arrays exercise natural PCM alignment without requiring
             * the alignment of a compiler vector. Sentinels guard bounds. */
            int16_t input[4] = {123, (int16_t)random_word(&random),
                               (int16_t)random_word(&random), 456};
            int32_t output[4] = {123, 0, 0, 456};
            audio_eq_process(input + 1, output + 1);
            assert(output[1] == peq_process(&reference,0,input[1],gain));
            assert(output[2] == peq_process(&reference,1,input[2],gain));
            assert(output[0] == 123 && output[3] == 456);
            assert(!memcmp(s_dsp.eq.state, reference.state, sizeof(reference.state)));
        }
    }
}

int main(void)
{
    for (unsigned active = 0; active < 2; ++active)
        for (unsigned filters = 0; filters < 2; ++filters) {
            compare(active, filters, 44100);
            compare(active, filters, 48000);
        }
    setup(NULL, true, 44100);
    for (int x = -32768; x <= 32767; ++x) {
        int32_t output[2];
        audio_eq_process((const int16_t[2]){x,-1-x}, output);
        assert(output[0] == x * 65535 && output[1] == (-1-x) * 65535);
    }
    audio_eq_set_volume(0);
    int32_t output[2];
    audio_eq_process((const int16_t[2]){32767,-32768}, output);
    assert(output[0] == 0 && output[1] == 0);

    /* Volume survives profile/rate changes; filters alone bypass at 48 kHz. */
    peq_config_t cfg = {.preamp = 30000, .bands = 1,
        .coeff = {{.b0 = 1 << 29, .a1 = -(1 << 29)}}};
    setup(&cfg, true, 44100);
    audio_eq_set_volume(40000);
    assert(CMD(2,1,20000 & 255,20000 >> 8) == EQ_OK);
    audio_eq_profiles_prepare(48000);
    audio_eq_process((const int16_t[2]){12345,0}, output);
    assert(output[0] == 12345 * peq_combined_gain(20000,40000));
    assert(CMD(5,255) == EQ_OK);
    audio_eq_profiles_prepare(48000);
    audio_eq_process((const int16_t[2]){12345,0}, output);
    assert(output[0] == 12345 * 40000);

    /* Explicit volume updates preserve independent stereo IIR tails. */
    setup(&cfg, true, 44100);
    peq_t reference;
    peq_reference_configure(&reference, &cfg, true);
    uint16_t gain = peq_combined_gain(cfg.preamp,65535);
    int32_t impulse[2];
    audio_eq_process((const int16_t[2]){10000,-5000}, impulse);
    assert(impulse[0] == peq_process(&reference,0,10000,gain));
    assert(impulse[1] == peq_process(&reference,1,-5000,gain));
    audio_eq_set_volume(0);
    int32_t tail[2];
    audio_eq_process((const int16_t[2]){0,0}, tail);
    int32_t left = tail[0], right = tail[1];
    assert(left == peq_process(&reference,0,0,0) && left > 0);
    assert(right == peq_process(&reference,1,0,0) && right < 0);
    wrapping_stereo_parity();
    puts("Singleton DSP arithmetic parity, volume, bypass, 48 kHz and stereo histories passed");
}
