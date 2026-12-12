#include "audio_dsp.h"
#include <stdatomic.h>
#include <string.h>

/* Opt in with -DAUDIO_DSP_USE_SIMD=1 on targets with useful integer SIMD. */
#ifndef AUDIO_DSP_USE_SIMD
#define AUDIO_DSP_USE_SIMD 0
#endif
#if AUDIO_DSP_USE_SIMD != 0 && AUDIO_DSP_USE_SIMD != 1
#error "AUDIO_DSP_USE_SIMD must be 0 or 1"
#endif

/* Private Q2.30 histories; input/output remain Q1.31. */
/* Keep left/right adjacent for each history so SIMD can load/store a pair. */
typedef struct { int32_t x1[2], x2[2], y1[2], y2[2]; } peq_state_t;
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

#define PROFILE_COUNT 8
#define NAME_BYTES 16
#define NO_PROFILE 255
#define RAM_PROFILE 254 /* Volatile preview; never persisted. */
#define STORE_MAGIC UINT32_C(0x33514550)
#define PROFILE_WIRE_BYTES (5 + NAME_BYTES - 1 + PEQ_MAX_BANDS * 20)

typedef struct {
    uint8_t enabled; /* Nonzero marks an occupied slot. */
    uint8_t bands;
    char name[NAME_BYTES];
    uint16_t preamp;
    peq_coeff_t coeff[PEQ_MAX_BANDS];
    /* fc LE16, Q unsigned Q8.8, gain signed Q8.8, type | enabled<<7. */
    uint8_t params[PEQ_MAX_BANDS][7];
} profile_t;
typedef struct {
    uint32_t magic;
    uint8_t active;
    profile_t profile[PROFILE_COUNT];
} store_t;
_Static_assert(offsetof(profile_t, preamp) == 18, "profile metadata must have no padding");
_Static_assert(offsetof(profile_t, coeff) == 20, "profile coefficients must be aligned");
_Static_assert(offsetof(profile_t, params) == 420, "unexpected parameter offset");
_Static_assert(sizeof(profile_t) == 560, "unexpected profile layout");
_Static_assert(sizeof(store_t) == 4488, "unexpected store layout");
static store_t s_store, s_candidate;
static profile_t s_ram, s_upload;
static bool s_uploading;
static uint8_t s_band_params[7];
static uint8_t s_active = NO_PROFILE;
static bool s_staging;
static uint8_t s_stage_slot;
static uint8_t s_view[PROFILE_WIRE_BYTES];
static size_t s_view_len = PROFILE_WIRE_BYTES;
static const audio_eq_storage_t *s_storage;
static void *s_storage_context;

/* Only the pending snapshot crosses from the control owner to the audio owner. */
static peq_config_t s_pending;
static bool s_pending_profile, s_pending_filters;
static bool s_filters_enabled = true;
static _Atomic uint32_t s_generation;
static _Atomic uint32_t s_rate;
static _Atomic uint32_t s_applied_generation;
static uint32_t s_writer_generation, s_writer_rate;

static uint16_t get16(const uint8_t *p) { return p[0] | ((uint16_t)p[1] << 8); }
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void put16(uint8_t *p, uint16_t n) { p[0] = n; p[1] = n >> 8; }
static void put32(uint8_t *p, uint32_t n)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = n >> (8 * i);
}

static void lock_config(void)
{
    if (s_storage && s_storage->lock) s_storage->lock(s_storage_context);
}
static void unlock_config(void)
{
    if (s_storage && s_storage->unlock) s_storage->unlock(s_storage_context);
}

static void publish(void)
{
    const profile_t *selected = s_active == RAM_PROFILE ? &s_ram :
        (s_active < PROFILE_COUNT ? &s_store.profile[s_active] : NULL);
    bool enabled = selected && selected->enabled;
    peq_config_t cfg = { .preamp = 65535 };
    if (enabled) {
        const profile_t *p = selected;
        cfg.bands = p->bands;
        cfg.preamp = p->preamp;
        memcpy(cfg.coeff, p->coeff, sizeof(cfg.coeff));
    }
    lock_config();
    s_pending = cfg;
    s_pending_profile = enabled;
    s_pending_filters = s_filters_enabled;
    atomic_fetch_add(&s_generation, 1);
    unlock_config();
}

void audio_eq_reset(void)
{
    s_writer_generation = UINT32_MAX;
    s_writer_rate = 0;
    memset(&s_dsp, 0, sizeof(s_dsp));
    s_dsp.eq.config.preamp = 65535;
    s_dsp.volume = s_dsp.gain = 65535;
    atomic_store(&s_rate, 0);
}

void audio_eq_prepare(uint32_t rate)
{
    uint32_t generation = atomic_load(&s_generation);
    if (generation != s_writer_generation || rate != s_writer_rate) {
        peq_config_t cfg;
        bool profile, filters;
        lock_config();
        cfg = s_pending;
        profile = s_pending_profile;
        filters = s_pending_filters;
        generation = atomic_load(&s_generation);
        unlock_config();
        configure_dsp(profile ? &cfg : NULL, filters, rate);
        s_writer_generation = generation;
        s_writer_rate = rate;
        atomic_store(&s_rate, rate);
        atomic_store(&s_applied_generation, generation);
    }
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

static uint8_t save(void)
{
    if (!s_storage || !s_storage->save ||
        s_storage->save(s_storage_context, &s_candidate, sizeof(s_candidate)) != 0) {
        return EQ_UNLIKELY_ERROR;
    }
    bool changed = s_active < PROFILE_COUNT &&
        memcmp(&s_store.profile[s_active], &s_candidate.profile[s_active], sizeof(profile_t)) != 0;
    s_store = s_candidate;
    if (changed) publish();
    return EQ_OK;
}

/* Fixed-size snapshot for ATT long reads; refreshed by READ_SLOT command. */
static void view_profile(uint8_t slot)
{
    memset(s_view, 0, sizeof(s_view));
    s_view_len = PROFILE_WIRE_BYTES;
    s_view[0] = 4;
    s_view[1] = slot;
    const profile_t *p = slot == RAM_PROFILE ? &s_ram : &s_store.profile[slot];
    if (!p->enabled) return;
    s_view[2] = p->bands;
    put16(s_view + 3, p->preamp);
    memcpy(s_view + 5, p->name, NAME_BYTES - 1);
    for (unsigned i = 0; i < PEQ_MAX_BANDS; ++i) {
        const int32_t c[] = {p->coeff[i].b0, p->coeff[i].b1, p->coeff[i].b2,
                             p->coeff[i].a1, p->coeff[i].a2};
        for (unsigned j = 0; j < 5; ++j) put32(s_view + 5 + NAME_BYTES - 1 + i * 20 + j * 4, (uint32_t)c[j]);
    }
}

static void cancel_update(void)
{
    s_staging = false;
    s_uploading = false;
}

static uint8_t control(const uint8_t *data, size_t len)
{
    if (!len) return EQ_INVALID_LENGTH;
    profile_t *ram = s_uploading ? &s_upload : &s_ram;
    switch (data[0]) {
    case 1: /* LOAD_RAM: copy a saved slot, or 255 for a flat working profile. */
        if (len != 2) return EQ_INVALID_LENGTH;
        if (data[1] != NO_PROFILE && (data[1] >= PROFILE_COUNT || !s_store.profile[data[1]].enabled))
            return EQ_OUT_OF_RANGE;
        if (data[1] == NO_PROFILE) {
            memset(ram, 0, sizeof(*ram));
            ram->enabled = 1;
            ram->preamp = 65535;
            memcpy(ram->name, "Live EQ", 7);
        } else *ram = s_store.profile[data[1]];
        s_staging = false;
        if (!s_uploading && s_active == RAM_PROFILE) publish();
        view_profile(RAM_PROFILE);
        return EQ_OK;
    case 2: /* CONFIGURE_RAM: count, preamp LE16, UTF-8 name. Preserve existing bands. */
        if (len < 4 || len > 4 + NAME_BYTES - 1) return EQ_INVALID_LENGTH;
        if (!ram->enabled || data[1] > PEQ_MAX_BANDS) return EQ_OUT_OF_RANGE;
        for (unsigned i = ram->bands; i < data[1]; ++i) {
            ram->coeff[i] = (peq_coeff_t){.b0 = 1 << 30};
            const uint8_t flat[] = {0xe8, 0x03, 0, 1, 0, 0, 2}; /* OFF PK, 1 kHz, Q 1. */
            memcpy(ram->params[i], flat, 7);
        }
        ram->bands = data[1];
        ram->preamp = get16(data + 2);
        memset(ram->name, 0, NAME_BYTES);
        memcpy(ram->name, data + 4, len - 4);
        s_staging = false;
        if (!s_uploading && s_active == RAM_PROFILE) publish();
        view_profile(RAM_PROFILE);
        return EQ_OK;
    case 3: /* UPDATE_BAND: index, then seven parameter bytes; one coefficient write applies it. */
        if (len != 9) return EQ_INVALID_LENGTH;
        if (!ram->enabled || data[1] >= ram->bands) return EQ_OUT_OF_RANGE;
        if (memcmp(data + 2, (uint8_t[7]){0}, 7) != 0 &&
            ((data[8] & 0x7f) < 1 || (data[8] & 0x7f) > 5 ||
             !get16(data + 2) || get16(data + 2) > 22049 || !get16(data + 4)))
            return EQ_OUT_OF_RANGE;
        memcpy(s_band_params, data + 2, 7);
        s_stage_slot = data[1]; /* Band index for a RAM update. */
        s_staging = true;
        return EQ_OK;
    case 4: /* COMMIT_RAM: persist the complete working profile to a saved slot. */
        if (len != 2) return EQ_INVALID_LENGTH;
        if (!s_ram.enabled || s_staging || s_uploading) return EQ_UNLIKELY_ERROR;
        if (data[1] >= PROFILE_COUNT) return EQ_OUT_OF_RANGE;
        s_candidate = s_store;
        s_candidate.profile[data[1]] = s_ram;
        s_candidate.active = data[1]; /* Last committed profile is the boot selection. */
        return save();
    case 5: /* SELECT: saved slot, RAM preview (254), or bypass (255). */
        if (len != 2) return EQ_INVALID_LENGTH;
        if (data[1] == RAM_PROFILE) {
            if (!s_ram.enabled) return EQ_OUT_OF_RANGE;
            s_active = RAM_PROFILE;
            publish();
            return EQ_OK;
        }
        if (data[1] != NO_PROFILE && (data[1] >= PROFILE_COUNT || !s_store.profile[data[1]].enabled))
            return EQ_OUT_OF_RANGE;
        s_active = data[1];
        publish();
        return EQ_OK;
    case 6: /* EQ ON/OFF: keep selected profile and its preamp for comparison. */
        if (len != 2) return EQ_INVALID_LENGTH;
        if (data[1] > 1) return EQ_OUT_OF_RANGE;
        if (s_filters_enabled != (bool)data[1]) {
            s_filters_enabled = data[1];
            publish();
        }
        return EQ_OK;
    case 7: /* READ_SLOT: choose the snapshot returned by reading control. */
        if (len != 2) return EQ_INVALID_LENGTH;
        if (data[1] >= PROFILE_COUNT && data[1] != RAM_PROFILE) return EQ_OUT_OF_RANGE;
        view_profile(data[1]);
        return EQ_OK;
    case 8: /* READ_PARAMS: snapshot version, slot, count, then twenty seven-byte records. */
        if (len != 2) return EQ_INVALID_LENGTH;
        if (data[1] >= PROFILE_COUNT && data[1] != RAM_PROFILE) return EQ_OUT_OF_RANGE;
        {
            const profile_t *p = data[1] == RAM_PROFILE ? &s_ram : &s_store.profile[data[1]];
            memset(s_view, 0, sizeof(s_view));
            s_view[0] = 4;
            s_view[1] = data[1];
            s_view[2] = p->bands;
            memcpy(s_view + 3, p->params, sizeof(p->params));
            s_view_len = 3 + sizeof(p->params);
        }
        return EQ_OK;
    case 9: /* CANCEL */
        if (len != 1) return EQ_INVALID_LENGTH;
        cancel_update();
        return EQ_OK;
    case 10: /* DELETE: active deletion also selects bypass. */
        if (len != 2) return EQ_INVALID_LENGTH;
        if (data[1] >= PROFILE_COUNT) return EQ_OUT_OF_RANGE;
        s_candidate = s_store;
        memset(&s_candidate.profile[data[1]], 0, sizeof(profile_t));
        if (s_candidate.active == data[1]) s_candidate.active = NO_PROFILE;
        {
            uint8_t status = save();
            if (status == EQ_OK && s_active == data[1]) { s_active = NO_PROFILE; publish(); }
            return status;
        }
    case 11: /* BEGIN_UPDATE: edit a separate RAM copy until APPLY_UPDATE. */
        if (len != 1) return EQ_INVALID_LENGTH;
        if (s_uploading || s_staging) return EQ_UNLIKELY_ERROR;
        s_upload = s_ram;
        s_uploading = true;
        return EQ_OK;
    case 12: /* APPLY_UPDATE: publish the complete RAM replacement once. */
        if (len != 1) return EQ_INVALID_LENGTH;
        if (!s_uploading || s_staging || !s_upload.enabled) return EQ_UNLIKELY_ERROR;
        s_ram = s_upload;
        s_uploading = false;
        if (s_active == RAM_PROFILE) publish();
        view_profile(RAM_PROFILE);
        return EQ_OK;
    default:
        return EQ_NOT_SUPPORTED;
    }
}

static uint8_t coefficients(const uint8_t *data, size_t len)
{
    if (len != 20) return EQ_INVALID_LENGTH;
    if (!s_staging) return EQ_OUT_OF_RANGE;
    /* Preserve the two's-complement wire representation without aliasing. */
    int32_t value[5];
    for (unsigned i = 0; i < 5; ++i) {
        uint32_t raw = get32(data + i * 4);
        memcpy(&value[i], &raw, sizeof(raw));
    }
    if (value[3] == INT32_MIN || value[4] == INT32_MIN) return EQ_OUT_OF_RANGE;
    profile_t *ram = s_uploading ? &s_upload : &s_ram;
    ram->coeff[s_stage_slot] = (peq_coeff_t){value[0], value[1], value[2], value[3], value[4]};
    memcpy(ram->params[s_stage_slot], s_band_params, 7);
    s_staging = false;
    if (!s_uploading && s_active == RAM_PROFILE) publish();
    view_profile(RAM_PROFILE);
    return EQ_OK;
}

void audio_eq_init(const audio_eq_storage_t *storage, void *context)
{
    s_storage = storage;
    s_storage_context = context;
    memset(&s_store, 0, sizeof(s_store));
    int size = storage && storage->load ? storage->load(context, &s_store, sizeof(s_store)) : 0;
    bool valid = size == (int)sizeof(s_store) && s_store.magic == STORE_MAGIC;
    for (unsigned i = 0; valid && i < PROFILE_COUNT; ++i)
        valid = s_store.profile[i].bands <= PEQ_MAX_BANDS && s_store.profile[i].name[NAME_BYTES - 1] == 0;
    for (unsigned i = 0; valid && i < PROFILE_COUNT; ++i)
        for (unsigned j = 0; valid && j < s_store.profile[i].bands; ++j)
            valid = s_store.profile[i].coeff[j].a1 != INT32_MIN &&
                    s_store.profile[i].coeff[j].a2 != INT32_MIN;
    if (!valid) {
        memset(&s_store, 0, sizeof(s_store));
        s_store.magic = STORE_MAGIC;
        s_store.active = NO_PROFILE;
    }
    if (s_store.active >= PROFILE_COUNT || !s_store.profile[s_store.active].enabled) s_store.active = NO_PROFILE;
    s_active = s_store.active;
    memset(&s_ram, 0, sizeof(s_ram));
    s_filters_enabled = true;
    cancel_update();
    atomic_store(&s_generation, 0);
    publish();
    audio_eq_reset();
    view_profile(s_active < PROFILE_COUNT ? s_active : 0);
}

uint8_t audio_eq_control(const uint8_t *data, size_t size) { return control(data, size); }
uint8_t audio_eq_coefficients(const uint8_t *data, size_t size) { return coefficients(data, size); }
void audio_eq_cancel_update(void) { cancel_update(); }
const uint8_t *audio_eq_snapshot(size_t *size) { *size = s_view_len; return s_view; }

void audio_eq_status(uint8_t status[20])
{
    memset(status, 0, 20);
    status[0] = 4; status[1] = PROFILE_COUNT; status[2] = PEQ_MAX_BANDS; status[3] = s_active;
    status[4] = s_staging || s_uploading;
    uint32_t rate = atomic_load(&s_rate);
    status[6] = (s_active != NO_PROFILE && rate == 44100 ? 1u : 0u) |
                (s_filters_enabled ? 2u : 0u) | (s_ram.enabled ? 4u : 0u) |
                (s_uploading ? 8u : 0u);
    for (unsigned i = 0; i < PROFILE_COUNT; ++i) if (s_store.profile[i].enabled) status[7] |= 1u << i;
    put32(status + 8, rate);
    put32(status + 12, atomic_load(&s_generation));
    put32(status + 16, atomic_load(&s_applied_generation));
}
