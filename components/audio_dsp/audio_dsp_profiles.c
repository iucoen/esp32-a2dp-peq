#include "audio_dsp_profiles.h"
#include <stdatomic.h>
#include <string.h>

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

uint32_t audio_eq_get_config(peq_config_t *config, bool *active, bool *filters)
{
    lock_config();
    *config = s_pending;
    *active = s_pending_profile;
    *filters = s_pending_filters;
    uint32_t generation = atomic_load(&s_generation);
    unlock_config();
    return generation;
}

void audio_eq_profiles_reset(void)
{
    s_writer_generation = UINT32_MAX;
    s_writer_rate = 0;
    atomic_store(&s_rate, 0);
    atomic_store(&s_applied_generation, 0);
    audio_eq_reset();
}

void audio_eq_profiles_prepare(uint32_t rate)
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
        audio_eq_apply_config(profile ? &cfg : NULL, filters, rate);
        s_writer_generation = generation;
        s_writer_rate = rate;
        atomic_store(&s_rate, rate);
        atomic_store(&s_applied_generation, generation);
    }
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
    case 4: /* COMMIT_RAM: save a profile or set startup bypass. */
        if (len != 2) return EQ_INVALID_LENGTH;
        if (s_staging || s_uploading) return EQ_UNLIKELY_ERROR;
        if (data[1] == NO_PROFILE) {
            if (s_store.active == NO_PROFILE) return EQ_OK;
            s_candidate = s_store;
            s_candidate.active = NO_PROFILE;
            return save();
        }
        if (!s_ram.enabled) return EQ_UNLIKELY_ERROR;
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
    audio_eq_profiles_reset();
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
