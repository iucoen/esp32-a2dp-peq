#include "../components/audio_dsp/audio_dsp.c"
#include "../components/audio_dsp/audio_dsp_profiles.c"
#include "audio_eq_host.h"
#include <assert.h>
#include <stdio.h>

static int32_t process_left(int16_t input) {
    int32_t output[2];
    audio_eq_process((const int16_t[2]){input,0}, output);
    return output[0];
}

static int cmd(const uint8_t *data, size_t len) { return control(data, len); }
#define CMD(...) cmd((const uint8_t[]){__VA_ARGS__}, sizeof((uint8_t[]){__VA_ARGS__}))
static void send_coefficient(int32_t b0) {
    uint8_t wire[20] = {0}; put32(wire, (uint32_t)b0);
    assert(coefficients(wire, sizeof(wire)) == ESP_GATT_OK);
}

static void atomic_upload(void) {
    assert(CMD(1,255) == ESP_GATT_OK);
    assert(CMD(2,1,0,128,'O','l','d') == ESP_GATT_OK);
    assert(CMD(3,0,0,0,0,0,0,0,0) == ESP_GATT_OK);
    send_coefficient(1 << 29);
    assert(CMD(5,254) == ESP_GATT_OK);
    audio_eq_profiles_prepare(44100);
    profile_t previous = s_ram;
    uint32_t generation = atomic_load(&s_generation);
    unsigned writes = flash_writes;

    assert(CMD(12) == ESP_GATT_ERR_UNLIKELY);
    assert(CMD(11) == ESP_GATT_OK);
    assert(CMD(11) == ESP_GATT_ERR_UNLIKELY);
    assert(CMD(1,255) == ESP_GATT_OK); /* Flat unity must not reach playback. */
    audio_eq_profiles_prepare(44100);
    assert(audio_eq_gain(65535) == 32768);
    assert(CMD(2,2,0,64,'N','e','w') == ESP_GATT_OK);
    assert(CMD(3,0,0,0,0,0,0,0,0) == ESP_GATT_OK);
    send_coefficient(1 << 29);
    assert(CMD(3,1,0,0,0,0,0,0,0) == ESP_GATT_OK);
    assert(CMD(12) == ESP_GATT_ERR_UNLIKELY); /* Incomplete coefficient pair. */
    assert(CMD(4,1) == ESP_GATT_ERR_UNLIKELY); /* Cannot persist staging. */
    assert(CMD(7,254) == ESP_GATT_OK && s_view[2] == 1);
    assert(!memcmp(&s_ram, &previous, sizeof(previous)));
    assert(atomic_load(&s_generation) == generation);
    assert(CMD(9) == ESP_GATT_OK); /* Cancel discards the whole replacement. */
    assert(!s_uploading && !s_staging);
    assert(!memcmp(&s_ram, &previous, sizeof(previous)));

    assert(CMD(11) == ESP_GATT_OK);
    assert(CMD(1,255) == ESP_GATT_OK);
    cancel_update(); /* Same cleanup used by the disconnect callback. */
    assert(!memcmp(&s_ram, &previous, sizeof(previous)));
    assert(CMD(12) == ESP_GATT_ERR_UNLIKELY);

    assert(CMD(11) == ESP_GATT_OK);
    assert(CMD(1,255) == ESP_GATT_OK);
    assert(CMD(2,1,0,64,'N','e','w') == ESP_GATT_OK);
    assert(CMD(3,0,0,0,0,0,0,0,0) == ESP_GATT_OK);
    send_coefficient(1 << 30);
    assert(atomic_load(&s_generation) == generation);
    assert(CMD(12) == ESP_GATT_OK);
    assert(atomic_load(&s_generation) == generation + 1);
    assert(!s_uploading && s_active == RAM_PROFILE);
    assert(s_ram.preamp == 16384 && !strcmp(s_ram.name, "New"));
    assert(audio_eq_gain(65535) == 32768); /* Writer applies at next boundary. */
    audio_eq_profiles_prepare(44100);
    assert(audio_eq_gain(65535) == 16384);
    assert(process_left(10000) == 163840000);
    assert(flash_writes == writes);

    /* Transactions also support a zero-band, preamp-only replacement. */
    assert(CMD(11) == ESP_GATT_OK);
    assert(CMD(2,0,0,128,'P') == ESP_GATT_OK);
    assert(CMD(12) == ESP_GATT_OK);
    audio_eq_profiles_prepare(48000);
    assert(!s_dsp.eq.enabled && audio_eq_gain(65535) == 32768);
}
static void feedback_copy_and_validation(void) {
    audio_eq_init(&mock_storage, NULL);
    assert(CMD(1,255) == EQ_OK);
    assert(CMD(2,1,255,255,'S') == EQ_OK);
    assert(CMD(3,0,0,0,0,0,0,0,0) == EQ_OK);
    uint8_t wire[20] = {0};
    put32(wire, 1u << 30);
    put32(wire + 12, (uint32_t)INT32_MIN);
    uint32_t generation = atomic_load(&s_generation);
    assert(audio_eq_coefficients(wire,20) == EQ_OUT_OF_RANGE);
    assert(s_staging && s_ram.coeff[0].a1 == 0);
    assert(atomic_load(&s_generation) == generation);
    put32(wire + 12, (uint32_t)(-(1 << 29)));
    put32(wire + 16, (uint32_t)INT32_MIN);
    assert(audio_eq_coefficients(wire,20) == EQ_OUT_OF_RANGE);
    put32(wire + 16, 1u << 28);
    put32(wire, (uint32_t)INT32_MIN);
    assert(audio_eq_coefficients(wire,20) == EQ_OK); /* b0 is not negated. */
    assert(s_ram.coeff[0].b0 == INT32_MIN);
    assert(CMD(3,0,0,0,0,0,0,0,0) == EQ_OK);
    put32(wire, 1u << 30);
    assert(audio_eq_coefficients(wire,20) == EQ_OK);
    assert(CMD(5,254) == EQ_OK);
    for (unsigned i = 0; i < 3; ++i) {
        audio_eq_profiles_prepare(i == 1 ? 48000 : 44100);
        assert(s_ram.coeff[0].a1 == -(1 << 29) && s_ram.coeff[0].a2 == 1 << 28);
        assert(s_dsp.eq.config.coeff[0].a1 == 1 << 29);
        assert(s_dsp.eq.config.coeff[0].a2 == -(1 << 28));
    }
    assert(CMD(7,254) == EQ_OK);
    assert(get32(s_view + 32) == (uint32_t)(-(1 << 29)));
    assert(get32(s_view + 36) == 1u << 28);
    assert(CMD(4,0) == EQ_OK);
    audio_eq_init(&mock_storage, NULL);
    audio_eq_profiles_prepare(44100);
    assert(s_store.profile[0].coeff[0].a1 == -(1 << 29));
    assert(s_dsp.eq.config.coeff[0].a1 == 1 << 29);
    /* Old raw blobs with unnegatable feedback also boot safely in bypass. */
    s_store.profile[0].coeff[0].a2 = INT32_MIN;
    memcpy(saved_profiles, &s_store, sizeof(s_store));
    audio_eq_init(&mock_storage, NULL);
    audio_eq_profiles_prepare(44100);
    assert(s_active == NO_PROFILE && !s_dsp.eq.enabled);
}

int main(void) {
    audio_eq_init(&mock_storage, NULL);
    memset(&s_store, 0, sizeof(s_store));
    s_store.magic = STORE_MAGIC; s_store.active = NO_PROFILE; s_active = NO_PROFILE;
    assert(CMD(5,254) == ESP_GATT_OUT_OF_RANGE);
    assert(CMD(4,0) == ESP_GATT_ERR_UNLIKELY);
    assert(CMD(1,255) == ESP_GATT_OK); /* Load flat into RAM. */
    assert(s_ram.enabled && s_ram.bands == 0 && s_ram.preamp == 65535);
    assert(CMD(2,2,0,128,'T','e','s','t') == ESP_GATT_OK);
    assert(s_ram.bands == 2 && s_ram.coeff[0].b0 == 1<<30);
    assert(s_ram.params[0][6] == 2); /* Disabled PK metadata retained. */
    assert(CMD(5,254) == ESP_GATT_OK);
    audio_eq_profiles_reset(); audio_eq_profiles_prepare(44100);
    assert(audio_eq_gain(65535) == 32768);
    /* Incomplete band update cannot alter the active profile or be committed. */
    assert(CMD(3,0,232,3,0,1,0,0,130) == ESP_GATT_OK);
    assert(CMD(4,0) == ESP_GATT_ERR_UNLIKELY);
    assert(s_ram.coeff[0].b0 == 1<<30);
    assert(CMD(9) == ESP_GATT_OK);
    uint8_t extra[20] = {0};
    assert(coefficients(extra,20) == ESP_GATT_OUT_OF_RANGE);
    assert(CMD(3,0,232,3,0,1,0,0,130) == ESP_GATT_OK);
    s_dsp.eq.state[0].y1[0] = 123; s_dsp.eq.state[1].x2[1] = 456;
    send_coefficient(1<<29);
    assert(s_dsp.eq.config.coeff[0].b0 == 1<<30); /* Writer has not reached boundary. */
    assert(s_ram.coeff[0].b0 == 1<<29 && s_ram.params[0][6] == 130);
    assert(s_ram.coeff[1].b0 == 1<<30); /* Other band preserved. */
    audio_eq_profiles_prepare(44100);
    assert(s_dsp.eq.config.coeff[0].b0 == 1<<29);
    peq_state_t zero[PEQ_MAX_BANDS] = {0};
    assert(!memcmp(s_dsp.eq.state, zero, sizeof(zero))); /* Both channels reset. */
    audio_eq_profiles_prepare(48000);
    assert(!s_dsp.eq.enabled && audio_eq_gain(65535) == 32768);
    audio_eq_profiles_prepare(44100);
    assert(s_dsp.eq.enabled && audio_eq_gain(65535) == 32768);
    assert(flash_writes == 0); /* Load, configure, band update, select, cancel: RAM only. */
    assert(CMD(4,2) == ESP_GATT_OK);
    assert(flash_writes == 1 && s_store.active == 2 && s_active == RAM_PROFILE);
    assert(!memcmp(&s_store.profile[2], &s_ram, sizeof(profile_t)));
    assert(CMD(7,2) == ESP_GATT_OK && s_view_len == 420 && s_view[2] == 2);
    assert(CMD(8,2) == ESP_GATT_OK && s_view_len == 143 && s_view[9] == 130);
    assert(CMD(5,2) == ESP_GATT_OK && s_active == 2 && flash_writes == 1);
    assert(CMD(5,255) == ESP_GATT_OK && s_active == 255 && flash_writes == 1);
    assert(CMD(1,2) == ESP_GATT_OK && !memcmp(&s_ram,&s_store.profile[2],sizeof(s_ram)));
    assert(CMD(5,254) == ESP_GATT_OK);
    flash_failure = true;
    assert(CMD(4,3) == ESP_GATT_ERR_UNLIKELY);
    assert(!s_store.profile[3].enabled && s_store.active == 2 && s_active == 254);
    flash_failure = false;
    assert(CMD(2,0,255,255,'P') == ESP_GATT_OK); /* Preamp-only. */
    assert(s_ram.bands == 0);
    assert(CMD(3,0,232,3,0,1,0,0,130) == ESP_GATT_OUT_OF_RANGE);
    assert(CMD(2,21,0,128) == ESP_GATT_OUT_OF_RANGE);
    assert(CMD(5,8) == ESP_GATT_OUT_OF_RANGE);
    assert(CMD(3) == ESP_GATT_INVALID_ATTR_LEN);
    assert(CMD(1,7) == ESP_GATT_OUT_OF_RANGE);
    assert(CMD(8,99) == ESP_GATT_OUT_OF_RANGE);
    assert(CMD(4,8) == ESP_GATT_OUT_OF_RANGE);
    assert(CMD(10,2) == ESP_GATT_OK && !s_store.profile[2].enabled);
    atomic_upload();
    /* A simulated reboot restores the committed profile, never a RAM preview. */
    assert(CMD(4,3) == EQ_OK);
    audio_eq_init(&mock_storage, NULL);
    assert(s_active == 3 && !s_ram.enabled && !s_staging && !s_uploading);
    audio_eq_profiles_prepare(48000);
    unsigned locks = lock_count;
    assert(process_left(-10000) == -327680000);
    assert(lock_count == locks && !lock_depth);
    uint8_t status[20]; audio_eq_status(status);
    assert(status[0] == 4 && status[1] == 8 && status[2] == 20 && status[3] == 3);
    assert(status[7] & (1u << 3));

    /* Save bypass after a reboot, with no working profile loaded. */
    profile_t startup_profile = s_store.profile[3];
    unsigned writes = flash_writes;
    assert(CMD(5,255) == EQ_OK && flash_writes == writes);
    flash_failure = true;
    assert(CMD(4,255) == EQ_UNLIKELY_ERROR && s_store.active == 3);
    flash_failure = false;
    assert(CMD(4,255) == EQ_OK && flash_writes == writes + 2);
    assert(CMD(4,255) == EQ_OK && flash_writes == writes + 2);
    audio_eq_init(&mock_storage, NULL);
    audio_eq_profiles_prepare(44100);
    assert(s_active == NO_PROFILE && process_left(-10000) == -655350000);
    assert(!memcmp(&s_store.profile[3], &startup_profile, sizeof(startup_profile)));
    assert(CMD(5,3) == EQ_OK && s_active == 3);

    saved_profiles[0] ^= 1; /* Incompatible storage safely boots in bypass. */
    audio_eq_init(&mock_storage, NULL);
    audio_eq_profiles_prepare(44100);
    assert(s_active == NO_PROFILE && !s_store.profile[3].enabled);
    assert(process_left(-10000) == -655350000);
    assert(!lock_depth);
    feedback_copy_and_validation();
    puts("RAM editing, per-band atomic apply, state reset, no-flash selection, commit/readback, and failure tests passed");
}
