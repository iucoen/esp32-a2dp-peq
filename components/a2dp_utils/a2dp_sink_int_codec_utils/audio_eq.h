#pragma once
#include "esp_err.h"
#include "peq.h"

/* Initialize after Bluetooth and NVS. Saved profiles survive reboot. */
esp_err_t audio_eq_init(const char *device_name);
/* Call after the Classic identity is configured; appearance is a BLE GAP value. */
esp_err_t audio_eq_start_advertising(uint16_t appearance);
/* Sole audio-writer owner. Refresh configuration only between output blocks. */
void audio_eq_reset(void);
void audio_eq_prepare(uint32_t sample_rate);
uint16_t audio_eq_gain(uint16_t volume);
int32_t audio_eq_process(unsigned channel, int16_t input, uint16_t gain);
