#ifdef AUDIO_EQ_HOST_TEST
#include "audio_eq_host.h"
#else
#include "audio_eq.h"
#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#endif
#include <stddef.h>
#include <stdatomic.h>
#include <string.h>

#define PROFILE_COUNT 8
#define NAME_BYTES 16
#define NO_PROFILE 255
#define RAM_PROFILE 254 /* Volatile preview; never stored in NVS. */
#define STORE_MAGIC UINT32_C(0x33514550)
#define PROFILE_WIRE_BYTES (5 + NAME_BYTES - 1 + PEQ_MAX_BANDS * 20)
static const char *TAG = "AUDIO_EQ";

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
static store_t s_store, s_candidate;
static profile_t s_ram, s_upload;
static bool s_uploading;
static uint8_t s_band_params[7];
static uint8_t s_active = NO_PROFILE;
static bool s_staging;
static uint8_t s_stage_slot;
static uint8_t s_view[PROFILE_WIRE_BYTES];
static size_t s_view_len = PROFILE_WIRE_BYTES;
static nvs_handle_t s_nvs;

/* Control-plane publication; coefficients and state belong to the writer. */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static peq_config_t s_pending;
static bool s_pending_profile, s_pending_filters;
static bool s_filters_enabled = true;
static bool s_writer_profile_active;
static _Atomic uint32_t s_generation;
static _Atomic uint32_t s_rate;
static _Atomic uint32_t s_applied_generation;
static peq_t s_dsp;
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
    portENTER_CRITICAL(&s_mux);
    s_pending = cfg;
    s_pending_profile = enabled;
    s_pending_filters = s_filters_enabled;
    atomic_fetch_add(&s_generation, 1);
    portEXIT_CRITICAL(&s_mux);
}

void audio_eq_reset(void)
{
    s_writer_generation = UINT32_MAX;
    s_writer_rate = 0;
    s_writer_profile_active = false;
    memset(&s_dsp, 0, sizeof(s_dsp));
    atomic_store(&s_rate, 0);
}

void audio_eq_prepare(uint32_t rate)
{
    uint32_t generation = atomic_load(&s_generation);
    if (generation != s_writer_generation || rate != s_writer_rate) {
        peq_config_t cfg;
        bool profile, filters;
        portENTER_CRITICAL(&s_mux);
        cfg = s_pending;
        profile = s_pending_profile;
        filters = s_pending_filters;
        generation = atomic_load(&s_generation);
        portEXIT_CRITICAL(&s_mux);
        s_writer_profile_active = profile;
        peq_configure(&s_dsp, &cfg, profile && filters && rate == 44100);
        s_writer_generation = generation;
        s_writer_rate = rate;
        atomic_store(&s_rate, rate);
        atomic_store(&s_applied_generation, generation);
    }
}

uint16_t audio_eq_gain(uint16_t volume)
{
    return s_writer_profile_active ? peq_combined_gain(s_dsp.config.preamp, volume) : volume;
}

int32_t audio_eq_process(unsigned channel, int16_t input, uint16_t gain)
{
    return peq_process(&s_dsp, channel, input, gain);
}

static esp_gatt_status_t save(void)
{
    esp_err_t err = nvs_set_blob(s_nvs, "profiles", &s_candidate, sizeof(s_candidate));
    if (err == ESP_OK) err = nvs_commit(s_nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Profile save failed: %s", esp_err_to_name(err));
        return ESP_GATT_ERR_UNLIKELY;
    }
    bool changed = s_active < PROFILE_COUNT &&
        memcmp(&s_store.profile[s_active], &s_candidate.profile[s_active], sizeof(profile_t)) != 0;
    s_store = s_candidate;
    if (changed) publish();
    ESP_LOGI(TAG, "Profiles saved; selected slot: %u", s_store.active);
    return ESP_GATT_OK;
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

static esp_gatt_status_t control(const uint8_t *data, size_t len)
{
    if (!len) return ESP_GATT_INVALID_ATTR_LEN;
    profile_t *ram = s_uploading ? &s_upload : &s_ram;
    switch (data[0]) {
    case 1: /* LOAD_RAM: copy a saved slot, or 255 for a flat working profile. */
        if (len != 2) return ESP_GATT_INVALID_ATTR_LEN;
        if (data[1] != NO_PROFILE && (data[1] >= PROFILE_COUNT || !s_store.profile[data[1]].enabled))
            return ESP_GATT_OUT_OF_RANGE;
        if (data[1] == NO_PROFILE) {
            memset(ram, 0, sizeof(*ram));
            ram->enabled = 1;
            ram->preamp = 65535;
            memcpy(ram->name, "Live EQ", 7);
        } else *ram = s_store.profile[data[1]];
        s_staging = false;
        if (!s_uploading && s_active == RAM_PROFILE) publish();
        view_profile(RAM_PROFILE);
        return ESP_GATT_OK;
    case 2: /* CONFIGURE_RAM: count, preamp LE16, UTF-8 name. Preserve existing bands. */
        if (len < 4 || len > 4 + NAME_BYTES - 1) return ESP_GATT_INVALID_ATTR_LEN;
        if (!ram->enabled || data[1] > PEQ_MAX_BANDS) return ESP_GATT_OUT_OF_RANGE;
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
        return ESP_GATT_OK;
    case 3: /* UPDATE_BAND: index, then seven parameter bytes; one coefficient write applies it. */
        if (len != 9) return ESP_GATT_INVALID_ATTR_LEN;
        if (!ram->enabled || data[1] >= ram->bands) return ESP_GATT_OUT_OF_RANGE;
        if (memcmp(data + 2, (uint8_t[7]){0}, 7) != 0 &&
            ((data[8] & 0x7f) < 1 || (data[8] & 0x7f) > 5 ||
             !get16(data + 2) || get16(data + 2) > 22049 || !get16(data + 4)))
            return ESP_GATT_OUT_OF_RANGE;
        memcpy(s_band_params, data + 2, 7);
        s_stage_slot = data[1]; /* Band index for a RAM update. */
        s_staging = true;
        return ESP_GATT_OK;
    case 4: /* COMMIT_RAM: persist the complete working profile to a saved slot. */
        if (len != 2) return ESP_GATT_INVALID_ATTR_LEN;
        if (!s_ram.enabled || s_staging || s_uploading) return ESP_GATT_ERR_UNLIKELY;
        if (data[1] >= PROFILE_COUNT) return ESP_GATT_OUT_OF_RANGE;
        s_candidate = s_store;
        s_candidate.profile[data[1]] = s_ram;
        s_candidate.active = data[1]; /* Last committed profile is the boot selection. */
        return save();
    case 5: /* SELECT: saved slot, RAM preview (254), or bypass (255). */
        if (len != 2) return ESP_GATT_INVALID_ATTR_LEN;
        if (data[1] == RAM_PROFILE) {
            if (!s_ram.enabled) return ESP_GATT_OUT_OF_RANGE;
            s_active = RAM_PROFILE;
            publish();
            return ESP_GATT_OK;
        }
        if (data[1] != NO_PROFILE && (data[1] >= PROFILE_COUNT || !s_store.profile[data[1]].enabled))
            return ESP_GATT_OUT_OF_RANGE;
        s_active = data[1];
        publish();
        return ESP_GATT_OK;
    case 6: /* EQ ON/OFF: keep selected profile and its preamp for comparison. */
        if (len != 2) return ESP_GATT_INVALID_ATTR_LEN;
        if (data[1] > 1) return ESP_GATT_OUT_OF_RANGE;
        if (s_filters_enabled != (bool)data[1]) {
            s_filters_enabled = data[1];
            publish();
            ESP_LOGI(TAG, "EQ filters %s (profile preamp retained)", s_filters_enabled ? "on" : "off");
        }
        return ESP_GATT_OK;
    case 7: /* READ_SLOT: choose the snapshot returned by reading control. */
        if (len != 2) return ESP_GATT_INVALID_ATTR_LEN;
        if (data[1] >= PROFILE_COUNT && data[1] != RAM_PROFILE) return ESP_GATT_OUT_OF_RANGE;
        view_profile(data[1]);
        return ESP_GATT_OK;
    case 8: /* READ_PARAMS: snapshot version, slot, count, then twenty seven-byte records. */
        if (len != 2) return ESP_GATT_INVALID_ATTR_LEN;
        if (data[1] >= PROFILE_COUNT && data[1] != RAM_PROFILE) return ESP_GATT_OUT_OF_RANGE;
        {
            const profile_t *p = data[1] == RAM_PROFILE ? &s_ram : &s_store.profile[data[1]];
            memset(s_view, 0, sizeof(s_view));
            s_view[0] = 4;
            s_view[1] = data[1];
            s_view[2] = p->bands;
            memcpy(s_view + 3, p->params, sizeof(p->params));
            s_view_len = 3 + sizeof(p->params);
        }
        return ESP_GATT_OK;
    case 9: /* CANCEL */
        if (len != 1) return ESP_GATT_INVALID_ATTR_LEN;
        cancel_update();
        return ESP_GATT_OK;
    case 10: /* DELETE: active deletion also selects bypass. */
        if (len != 2) return ESP_GATT_INVALID_ATTR_LEN;
        if (data[1] >= PROFILE_COUNT) return ESP_GATT_OUT_OF_RANGE;
        s_candidate = s_store;
        memset(&s_candidate.profile[data[1]], 0, sizeof(profile_t));
        if (s_candidate.active == data[1]) s_candidate.active = NO_PROFILE;
        {
            esp_gatt_status_t status = save();
            if (status == ESP_GATT_OK && s_active == data[1]) { s_active = NO_PROFILE; publish(); }
            return status;
        }
    case 11: /* BEGIN_UPDATE: edit a separate RAM copy until APPLY_UPDATE. */
        if (len != 1) return ESP_GATT_INVALID_ATTR_LEN;
        if (s_uploading || s_staging) return ESP_GATT_ERR_UNLIKELY;
        s_upload = s_ram;
        s_uploading = true;
        return ESP_GATT_OK;
    case 12: /* APPLY_UPDATE: publish the complete RAM replacement once. */
        if (len != 1) return ESP_GATT_INVALID_ATTR_LEN;
        if (!s_uploading || s_staging || !s_upload.enabled) return ESP_GATT_ERR_UNLIKELY;
        s_ram = s_upload;
        s_uploading = false;
        if (s_active == RAM_PROFILE) publish();
        view_profile(RAM_PROFILE);
        return ESP_GATT_OK;
    default:
        return ESP_GATT_REQ_NOT_SUPPORTED;
    }
}

static esp_gatt_status_t coefficients(const uint8_t *data, size_t len)
{
    if (len != 20) return ESP_GATT_INVALID_ATTR_LEN;
    if (!s_staging) return ESP_GATT_OUT_OF_RANGE;
    /* Preserve the two's-complement wire representation without aliasing. */
    int32_t value[5];
    for (unsigned i = 0; i < 5; ++i) {
        uint32_t raw = get32(data + i * 4);
        memcpy(&value[i], &raw, sizeof(raw));
    }
    profile_t *ram = s_uploading ? &s_upload : &s_ram;
    ram->coeff[s_stage_slot] = (peq_coeff_t){value[0], value[1], value[2], value[3], value[4]};
    memcpy(ram->params[s_stage_slot], s_band_params, 7);
    s_staging = false;
    if (!s_uploading && s_active == RAM_PROFILE) publish();
    view_profile(RAM_PROFILE);
    return ESP_GATT_OK;
}

#ifndef AUDIO_EQ_HOST_TEST
/* Same UUID family as the BTstack prototype; a2 is reserved for future FIR. */
#define EQ_UUID(id) {0x3d,0x43,0xa6,0x6e,0xec,0xbb,0x6c,0xa9,0x19,0x4d,0x46,0xb3,id,0x78,0x06,0x91}
static const uint8_t service_uuid[] = EQ_UUID(0xa0);
static const uint8_t control_uuid[] = EQ_UUID(0xa1);
static const uint8_t status_uuid[] = EQ_UUID(0xa3);
static const uint8_t coeff_uuid[] = EQ_UUID(0xa4);
static const uint16_t primary_uuid = ESP_GATT_UUID_PRI_SERVICE;
static const uint16_t declaration_uuid = ESP_GATT_UUID_CHAR_DECLARE;
static const uint8_t rw = ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_WRITE;
static const uint8_t rd = ESP_GATT_CHAR_PROP_BIT_READ;
static const uint8_t wr = ESP_GATT_CHAR_PROP_BIT_WRITE;
static const uint8_t initial_value;
enum { SERVICE, CONTROL_DECL, CONTROL, STATUS_DECL, STATUS, COEFF_DECL, COEFF, ATTR_COUNT };
static uint16_t s_handles[ATTR_COUNT];
#define DECL(prop) {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&declaration_uuid, ESP_GATT_PERM_READ, 1, 1, (uint8_t *)&prop}}
#define VALUE(uuid,perm,maxlen) {{ESP_GATT_RSP_BY_APP}, {ESP_UUID_LEN_128, (uint8_t *)uuid, perm, maxlen, 1, (uint8_t *)&initial_value}}
static const esp_gatts_attr_db_t attributes[ATTR_COUNT] = {
    [SERVICE] = {{ESP_GATT_AUTO_RSP}, {ESP_UUID_LEN_16, (uint8_t *)&primary_uuid, ESP_GATT_PERM_READ, 16, 16, (uint8_t *)service_uuid}},
    [CONTROL_DECL] = DECL(rw),
    [CONTROL] = VALUE(control_uuid, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE, PROFILE_WIRE_BYTES),
    [STATUS_DECL] = DECL(rd),
    [STATUS] = VALUE(status_uuid, ESP_GATT_PERM_READ, 20),
    [COEFF_DECL] = DECL(wr),
    [COEFF] = VALUE(coeff_uuid, ESP_GATT_PERM_WRITE, 20),
};
static esp_ble_adv_params_t adv_params = {
    .adv_int_min = 0x100, .adv_int_max = 0x180, .adv_type = ADV_TYPE_IND,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC, .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};
static uint8_t s_adv[25] = {2, ESP_BLE_AD_TYPE_FLAG, ESP_BLE_ADV_FLAG_GEN_DISC, 17, ESP_BLE_AD_TYPE_128SRV_CMPL};
static uint8_t s_scan_response[31];
static bool s_adv_ready, s_scan_ready, s_service_ready;
static uint16_t s_mtu = 23;
static void advertise(void)
{
    if (s_adv_ready && s_scan_ready && s_service_ready)
        ESP_ERROR_CHECK(esp_ble_gap_start_advertising(&adv_params));
}
static void gap_event(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *p)
{
    if (event == ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT) {
        if (p->adv_data_raw_cmpl.status != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGE(TAG, "BLE advertisement configuration failed");
            return;
        }
        s_adv_ready = true;
        advertise();
    } else if (event == ESP_GAP_BLE_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT) {
        if (p->scan_rsp_data_raw_cmpl.status != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGE(TAG, "BLE scan response configuration failed");
            return;
        }
        s_scan_ready = true;
        advertise();
    } else if (event == ESP_GAP_BLE_ADV_START_COMPLETE_EVT) {
        ESP_LOGI(TAG, "BLE EQ advertising: %s", p->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS ? "started" : "failed");
    }
}

/* A peer can disconnect while an ATT response is being queued. */
static void respond(esp_gatt_if_t iface, uint16_t conn, uint32_t transaction,
                    esp_gatt_status_t status, esp_gatt_rsp_t *response)
{
    esp_err_t err = esp_ble_gatts_send_response(iface, conn, transaction, status, response);
    if (err != ESP_OK) ESP_LOGW(TAG, "ATT response failed: %s", esp_err_to_name(err));
}

static void read_value(esp_gatt_if_t iface, esp_ble_gatts_cb_param_t *p)
{
    uint8_t status[20] = {4, PROFILE_COUNT, PEQ_MAX_BANDS, s_active};
    status[4] = s_staging || s_uploading;
    status[5] = 0; /* Reserved. */
    uint32_t rate = atomic_load(&s_rate);
    status[6] = (s_active != NO_PROFILE && rate == 44100 ? 1u : 0u) |
                (s_filters_enabled ? 2u : 0u) | (s_ram.enabled ? 4u : 0u) |
                (s_uploading ? 8u : 0u);
    for (unsigned i = 0; i < PROFILE_COUNT; ++i) if (s_store.profile[i].enabled) status[7] |= 1u << i;
    put32(status + 8, rate);
    put32(status + 12, atomic_load(&s_generation));
    put32(status + 16, atomic_load(&s_applied_generation));
    const uint8_t *data;
    size_t len;
    esp_gatt_status_t result = ESP_GATT_OK;
    if (p->read.handle == s_handles[CONTROL]) { data = s_view; len = s_view_len; }
    else if (p->read.handle == s_handles[STATUS]) { data = status; len = sizeof(status); }
    else { data = status; len = 0; result = ESP_GATT_READ_NOT_PERMIT; }
    /* The GATT callback is serialized; send_response deep-copies this buffer. */
    static esp_gatt_rsp_t response;
    memset(&response, 0, sizeof(response));
    response.attr_value.handle = p->read.handle;
    response.attr_value.offset = p->read.offset;
    if (p->read.offset > len) result = ESP_GATT_INVALID_OFFSET;
    else if (result == ESP_GATT_OK) {
        size_t count = len - p->read.offset;
        if (count > s_mtu - 1u) count = s_mtu - 1u;
        if (count > sizeof(response.attr_value.value)) count = sizeof(response.attr_value.value);
        response.attr_value.len = count;
        memcpy(response.attr_value.value, data + p->read.offset, count);
    }
    respond(iface, p->read.conn_id, p->read.trans_id, result, &response);
}

static void gatts_event(esp_gatts_cb_event_t event, esp_gatt_if_t iface, esp_ble_gatts_cb_param_t *p)
{
    switch (event) {
    case ESP_GATTS_REG_EVT:
        if (p->reg.status != ESP_GATT_OK) { ESP_LOGE(TAG, "GATT registration failed"); break; }
        ESP_ERROR_CHECK(esp_ble_gatts_create_attr_tab(attributes, iface, ATTR_COUNT, 0));
        break;
    case ESP_GATTS_CREAT_ATTR_TAB_EVT:
        if (p->add_attr_tab.status != ESP_GATT_OK || p->add_attr_tab.num_handle != ATTR_COUNT) {
            ESP_LOGE(TAG, "GATT attribute creation failed"); break;
        }
        memcpy(s_handles, p->add_attr_tab.handles, sizeof(s_handles));
        ESP_ERROR_CHECK(esp_ble_gatts_start_service(s_handles[SERVICE]));
        break;
    case ESP_GATTS_START_EVT:
        if (p->start.status == ESP_GATT_OK) { s_service_ready = true; advertise(); }
        else ESP_LOGE(TAG, "GATT service start failed");
        break;
    case ESP_GATTS_CONNECT_EVT:
        s_mtu = 23;
        cancel_update();
        break;
    case ESP_GATTS_MTU_EVT:
        s_mtu = p->mtu.mtu;
        break;
    case ESP_GATTS_READ_EVT:
        read_value(iface, p);
        break;
    case ESP_GATTS_WRITE_EVT: {
        esp_gatt_status_t status;
        if (p->write.is_prep) status = ESP_GATT_REQ_NOT_SUPPORTED;
        else if (p->write.offset) status = ESP_GATT_INVALID_OFFSET;
        else if (p->write.handle == s_handles[CONTROL]) status = control(p->write.value, p->write.len);
        else if (p->write.handle == s_handles[COEFF]) status = coefficients(p->write.value, p->write.len);
        else status = ESP_GATT_WRITE_NOT_PERMIT;
        if (p->write.need_rsp)
            respond(iface, p->write.conn_id, p->write.trans_id, status, NULL);
        break;
    }
    case ESP_GATTS_EXEC_WRITE_EVT:
        respond(iface, p->exec_write.conn_id, p->exec_write.trans_id, ESP_GATT_REQ_NOT_SUPPORTED, NULL);
        break;
    case ESP_GATTS_DISCONNECT_EVT:
        cancel_update();
        advertise();
        break;
    default:
        break;
    }
}

esp_err_t audio_eq_start_advertising(uint16_t appearance)
{
    /* Advertising and the readable GAP characteristic describe the same device. */
    s_adv[21] = 3;
    s_adv[22] = ESP_BLE_AD_TYPE_APPEARANCE;
    put16(s_adv + 23, appearance);
    esp_err_t err = esp_ble_gap_config_local_icon(appearance);
    if (err != ESP_OK) return err;
    err = esp_ble_gap_config_adv_data_raw(s_adv, sizeof(s_adv));
    if (err != ESP_OK) return err;
    return esp_ble_gap_config_scan_rsp_data_raw(s_scan_response, s_scan_response[0] + 1);
}

esp_err_t audio_eq_init(const char *name)
{
    esp_err_t err = nvs_open("peq", NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) return err;
    size_t len = sizeof(s_store);
    err = nvs_get_blob(s_nvs, "profiles", &s_store, &len);
    bool valid = err == ESP_OK && len == sizeof(s_store) && s_store.magic == STORE_MAGIC;
    for (unsigned i = 0; valid && i < PROFILE_COUNT; ++i)
        valid = s_store.profile[i].bands <= PEQ_MAX_BANDS && s_store.profile[i].name[NAME_BYTES - 1] == 0;
    if (!valid) {
        if (err != ESP_ERR_NVS_NOT_FOUND) ESP_LOGW(TAG, "Stored profiles unavailable or incompatible; using bypass");
        memset(&s_store, 0, sizeof(s_store));
        s_store.magic = STORE_MAGIC;
        s_store.active = NO_PROFILE;
    }
    if (s_store.active >= PROFILE_COUNT || !s_store.profile[s_store.active].enabled) s_store.active = NO_PROFILE;
    s_active = s_store.active;
    memset(&s_ram, 0, sizeof(s_ram));
    publish();
    audio_eq_reset();
    view_profile(s_store.active < PROFILE_COUNT ? s_store.active : 0);
    memcpy(s_adv + 5, service_uuid, 16);
    size_t name_len = strlen(name);
    if (name_len > 29) {
        name_len = 29;
        while (name_len && ((uint8_t)name[name_len] & 0xc0) == 0x80) --name_len;
    }
    s_scan_response[0] = name_len + 1;
    s_scan_response[1] = name_len < strlen(name) ? ESP_BLE_AD_TYPE_NAME_SHORT : ESP_BLE_AD_TYPE_NAME_CMPL;
    memcpy(s_scan_response + 2, name, name_len);
    ESP_ERROR_CHECK(esp_ble_gap_set_device_name(name));
    ESP_ERROR_CHECK(esp_ble_gap_register_callback(gap_event));
    ESP_ERROR_CHECK(esp_ble_gatts_register_callback(gatts_event));
    return esp_ble_gatts_app_register(0x5045);
}

#endif /* AUDIO_EQ_HOST_TEST */
