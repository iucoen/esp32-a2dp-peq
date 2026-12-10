#pragma once
#include "peq.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
typedef int esp_err_t;
typedef int esp_gatt_status_t;
typedef int nvs_handle_t;
typedef int portMUX_TYPE;
#define ESP_OK 0
#define ESP_GATT_OK 0
#define ESP_GATT_INVALID_ATTR_LEN 1
#define ESP_GATT_OUT_OF_RANGE 2
#define ESP_GATT_ERR_UNLIKELY 3
#define ESP_GATT_REQ_NOT_SUPPORTED 4
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
static unsigned flash_writes;
static bool flash_failure;
static int nvs_set_blob(nvs_handle_t handle, const char *key, const void *value, size_t length) {
    (void)handle; (void)key; (void)value; (void)length;
    ++flash_writes;
    return flash_failure ? -1 : ESP_OK;
}
static int nvs_commit(nvs_handle_t handle) { (void)handle; return flash_failure ? -1 : ESP_OK; }
