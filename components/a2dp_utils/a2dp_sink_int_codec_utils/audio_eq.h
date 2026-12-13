#pragma once
#include "esp_err.h"
#include "audio_dsp_profiles.h"

/* Initialize the ESP32 NVS/BLE adapter after Bluetooth and NVS. */
esp_err_t audio_eq_ble_init(const char *device_name);
/* Call after Classic identity is configured; appearance is a BLE GAP value. */
esp_err_t audio_eq_start_advertising(uint16_t appearance);
