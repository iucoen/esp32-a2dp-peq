#pragma once
/* In-memory persistence adapter for the portable protocol tests. */
#include "audio_dsp.h"
#include <assert.h>
#include <string.h>
#define ESP_GATT_OK EQ_OK
#define ESP_GATT_INVALID_ATTR_LEN EQ_INVALID_LENGTH
#define ESP_GATT_OUT_OF_RANGE EQ_OUT_OF_RANGE
#define ESP_GATT_ERR_UNLIKELY EQ_UNLIKELY_ERROR
static unsigned flash_writes, lock_depth, lock_count;
static bool flash_failure;
static uint8_t saved_profiles[4488];
static size_t saved_size;
static int mock_load(void *context, void *data, size_t capacity) {
    (void)context;
    assert(!lock_depth);
    if (!saved_size) return 0;
    if (capacity < saved_size) return -1;
    memcpy(data, saved_profiles, saved_size);
    return (int)saved_size;
}
static int mock_save(void *context, const void *data, size_t size) {
    (void)context;
    assert(!lock_depth && size == sizeof(saved_profiles));
    ++flash_writes;
    if (flash_failure) return -1;
    memcpy(saved_profiles, data, size); saved_size = size;
    return 0;
}
static void mock_lock(void *context) { (void)context; assert(!lock_depth++); ++lock_count; }
static void mock_unlock(void *context) { (void)context; assert(lock_depth-- == 1); }
static const audio_eq_storage_t mock_storage = {
    .load = mock_load, .save = mock_save, .lock = mock_lock, .unlock = mock_unlock,
};
/* Inspect prepared gain without modifying the filter history. */
static uint16_t audio_eq_gain(uint16_t volume) {
    return s_dsp.profile_active ? peq_combined_gain(s_dsp.eq.config.preamp, volume) : volume;
}
