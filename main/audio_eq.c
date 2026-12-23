#include "audio_eq.h"
#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include <string.h>

static const char *TAG = "AUDIO_EQ";
static nvs_handle_t s_nvs;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static int load_profiles(void *context, void *data, size_t capacity)
{
    (void)context;
    size_t size = capacity;
    esp_err_t err = nvs_get_blob(s_nvs, "profiles", data, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) return 0;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Profile load failed: %s", esp_err_to_name(err));
        return -1;
    }
    return (int)size;
}
static int save_profiles(void *context, const void *data, size_t size)
{
    (void)context;
    esp_err_t err = nvs_set_blob(s_nvs, "profiles", data, size);
    if (err == ESP_OK) err = nvs_commit(s_nvs);
    if (err != ESP_OK) ESP_LOGE(TAG, "Profile save failed: %s", esp_err_to_name(err));
    else ESP_LOGI(TAG, "Profiles saved");
    return err == ESP_OK ? 0 : -1;
}
static void lock_profiles(void *context) { (void)context; portENTER_CRITICAL(&s_mux); }
static void unlock_profiles(void *context) { (void)context; portEXIT_CRITICAL(&s_mux); }
static const audio_eq_storage_t platform = {
    .load = load_profiles, .save = save_profiles,
    .lock = lock_profiles, .unlock = unlock_profiles,
};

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
    [CONTROL] = VALUE(control_uuid, ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE, (20 + PEQ_MAX_BANDS * 20)),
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
    uint8_t status[20];
    audio_eq_status(status);
    const uint8_t *data;
    size_t len;
    esp_gatt_status_t result = ESP_GATT_OK;
    if (p->read.handle == s_handles[CONTROL]) { data = audio_eq_snapshot(&len); }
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
        audio_eq_cancel_update();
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
        else if (p->write.handle == s_handles[CONTROL]) status = audio_eq_control(p->write.value, p->write.len);
        else if (p->write.handle == s_handles[COEFF]) status = audio_eq_coefficients(p->write.value, p->write.len);
        else status = ESP_GATT_WRITE_NOT_PERMIT;
        if (p->write.need_rsp)
            respond(iface, p->write.conn_id, p->write.trans_id, status, NULL);
        break;
    }
    case ESP_GATTS_EXEC_WRITE_EVT:
        respond(iface, p->exec_write.conn_id, p->exec_write.trans_id, ESP_GATT_REQ_NOT_SUPPORTED, NULL);
        break;
    case ESP_GATTS_DISCONNECT_EVT:
        audio_eq_cancel_update();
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
    s_adv[23] = appearance;
    s_adv[24] = appearance >> 8;
    esp_err_t err = esp_ble_gap_config_local_icon(appearance);
    if (err != ESP_OK) return err;
    err = esp_ble_gap_config_adv_data_raw(s_adv, sizeof(s_adv));
    if (err != ESP_OK) return err;
    return esp_ble_gap_config_scan_rsp_data_raw(s_scan_response, s_scan_response[0] + 1);
}

esp_err_t audio_eq_ble_init(const char *name)
{
    esp_err_t err = nvs_open("peq", NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) return err;
    audio_eq_init(&platform, NULL);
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
